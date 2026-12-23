#include "../include/OrderBook.h"

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <limits>
#include <map>
#include <optional>
#include <random>
#include <sstream>
#include <string>
#include <vector>

namespace {

struct SimpleTrade {
    OrderId  buyOrderId  { 0 };
    OrderId  sellOrderId { 0 };
    Price    price       { 0 };
    Quantity qty         { 0 };
};

bool tradesEqual(const SimpleTrade& a, const SimpleTrade& b) {
    return a.buyOrderId  == b.buyOrderId  &&
           a.sellOrderId == b.sellOrderId &&
           a.price       == b.price       &&
           a.qty         == b.qty;
}

struct LevelSnap {
    Price    price  { 0 };
    Quantity qty    { 0 };
    int      orders { 0 };
};

// Deliberately simple, vector-backed oracle independent of OrderBook internals.
class ReferenceBook {
public:
    OrderResult addOrder(OrderId id, Side side, Price price, Quantity qty,
                         OrderType type, std::vector<SimpleTrade>& outTrades) {
        outTrades.clear();
        if (id == kInvalidOrderId) return { kInvalidOrderId, OrderStatus::REJECTED };
        if (qty == 0)              return { kInvalidOrderId, OrderStatus::REJECTED };
        for (const auto& o : resting_) {
            if (o.id == id) return { kInvalidOrderId, OrderStatus::REJECTED };
        }

        RefOrder ord;
        ord.id        = id;
        ord.side      = side;
        ord.price     = price;
        ord.qty       = qty;
        ord.filledQty = 0;
        ord.seq       = nextSeq_++;

        if (type == OrderType::MARKET) {
            ord.price = (side == Side::BUY)
                ? std::numeric_limits<Price>::max()
                : std::numeric_limits<Price>::min();
        }

        if (type == OrderType::FOK && !canFillFully(ord)) {
            totalOrders_++;
            return { ord.id, OrderStatus::CANCELLED };
        }

        match(ord, outTrades);

        OrderStatus status = OrderStatus::FILLED;
        if (ord.remainingQty() > 0) {
            if (type == OrderType::MARKET || type == OrderType::IOC ||
                type == OrderType::FOK) {
                status = OrderStatus::CANCELLED;
            } else {
                status = (ord.filledQty > 0) ? OrderStatus::PARTIAL : OrderStatus::NEW;
                resting_.push_back(ord);
            }
        }
        totalOrders_++;
        return { ord.id, status };
    }

    bool cancelOrder(OrderId id) {
        for (size_t i = 0; i < resting_.size(); ++i) {
            if (resting_[i].id == id) {
                resting_.erase(resting_.begin() + static_cast<std::ptrdiff_t>(i));
                return true;
            }
        }
        return false;
    }

    OrderResult modifyOrder(OrderId id, Price newPrice, Quantity newQty,
                            std::vector<SimpleTrade>& outTrades) {
        outTrades.clear();
        size_t idx = resting_.size();
        for (size_t i = 0; i < resting_.size(); ++i) {
            if (resting_[i].id == id) {
                idx = i;
                break;
            }
        }
        if (idx == resting_.size()) return { 0, OrderStatus::REJECTED };

        if (newQty == 0) {
            resting_.erase(resting_.begin() + static_cast<std::ptrdiff_t>(idx));
            return { id, OrderStatus::CANCELLED };
        }

        RefOrder ord = resting_[idx];
        Quantity oldRemaining = ord.remainingQty();
        if (newPrice == ord.price && newQty <= oldRemaining) {
            Quantity delta = oldRemaining - newQty;
            resting_[idx].qty -= delta;
            OrderStatus st = (resting_[idx].filledQty > 0)
                ? OrderStatus::PARTIAL : OrderStatus::NEW;
            return { id, st };
        }

        // Price change or qty increase: lose FIFO priority, keep same OrderId.
        resting_.erase(resting_.begin() + static_cast<std::ptrdiff_t>(idx));
        ord.price     = newPrice;
        ord.qty       = newQty;
        ord.filledQty = 0;
        ord.seq       = nextSeq_++;

        match(ord, outTrades);
        OrderStatus status = OrderStatus::FILLED;
        if (ord.remainingQty() > 0) {
            status = (ord.filledQty > 0) ? OrderStatus::PARTIAL : OrderStatus::NEW;
            resting_.push_back(ord);
        }
        return { id, status };
    }

    Price bestBid() const {
        bool found = false;
        Price best = 0;
        for (const auto& o : resting_) {
            if (o.side == Side::BUY && (!found || o.price > best)) {
                best  = o.price;
                found = true;
            }
        }
        return found ? best : 0;
    }

    Price bestAsk() const {
        bool found = false;
        Price best = 0;
        for (const auto& o : resting_) {
            if (o.side == Side::SELL && (!found || o.price < best)) {
                best  = o.price;
                found = true;
            }
        }
        return found ? best : 0;
    }

    std::optional<Price> spread() const {
        bool hasBid = false, hasAsk = false;
        Price bb = 0, ba = 0;
        for (const auto& o : resting_) {
            if (o.side == Side::BUY && (!hasBid || o.price > bb)) {
                bb = o.price; hasBid = true;
            }
            if (o.side == Side::SELL && (!hasAsk || o.price < ba)) {
                ba = o.price; hasAsk = true;
            }
        }
        if (!hasBid || !hasAsk) return std::nullopt;
        return ba - bb;
    }

    std::vector<LevelSnap> bids() const {
        std::map<Price, LevelSnap, std::greater<Price>> agg;
        for (const auto& o : resting_) {
            if (o.side != Side::BUY) continue;
            auto& lv = agg[o.price];
            lv.price = o.price;
            lv.qty  += o.remainingQty();
            lv.orders++;
        }
        std::vector<LevelSnap> out;
        out.reserve(agg.size());
        for (const auto& kv : agg) out.push_back(kv.second);
        return out;
    }

    std::vector<LevelSnap> asks() const {
        std::map<Price, LevelSnap, std::less<Price>> agg;
        for (const auto& o : resting_) {
            if (o.side != Side::SELL) continue;
            auto& lv = agg[o.price];
            lv.price = o.price;
            lv.qty  += o.remainingQty();
            lv.orders++;
        }
        std::vector<LevelSnap> out;
        out.reserve(agg.size());
        for (const auto& kv : agg) out.push_back(kv.second);
        return out;
    }

    uint64_t totalOrders() const { return totalOrders_; }
    uint64_t totalTrades() const { return totalTrades_; }
    uint64_t totalVolume() const { return totalVolume_; }

private:
    struct RefOrder {
        OrderId  id        { 0 };
        Side     side      { Side::BUY };
        Price    price     { 0 };
        Quantity qty       { 0 };
        Quantity filledQty { 0 };
        uint64_t seq       { 0 };

        Quantity remainingQty() const { return qty - filledQty; }
    };

    std::vector<RefOrder> resting_;
    uint64_t nextSeq_     { 1 };
    uint64_t totalOrders_ { 0 };
    uint64_t totalTrades_ { 0 };
    uint64_t totalVolume_ { 0 };

    static bool crosses(const RefOrder& agg, const RefOrder& pas) {
        return (agg.side == Side::BUY) ? (agg.price >= pas.price)
                                       : (agg.price <= pas.price);
    }

    bool canFillFully(const RefOrder& agg) const {
        Quantity avail  = 0;
        Quantity needed = agg.remainingQty();
        for (const auto& o : resting_) {
            if (o.side == agg.side) continue;
            if (!crosses(agg, o)) continue;
            if (o.remainingQty() >= needed - avail) return true;
            avail += o.remainingQty();
        }
        return false;
    }

    size_t findBestPassive(const RefOrder& agg) const {
        size_t bestIdx = resting_.size();
        for (size_t i = 0; i < resting_.size(); ++i) {
            const RefOrder& o = resting_[i];
            if (o.side == agg.side || !crosses(agg, o)) continue;
            if (bestIdx == resting_.size()) {
                bestIdx = i;
                continue;
            }
            const RefOrder& b = resting_[bestIdx];
            bool betterPrice = (agg.side == Side::BUY) ? (o.price < b.price)
                                                       : (o.price > b.price);
            bool samePriceOlder = (o.price == b.price) && (o.seq < b.seq);
            if (betterPrice || samePriceOlder) bestIdx = i;
        }
        return bestIdx;
    }

    void match(RefOrder& agg, std::vector<SimpleTrade>& outTrades) {
        while (agg.remainingQty() > 0) {
            size_t idx = findBestPassive(agg);
            if (idx == resting_.size()) break;

            RefOrder& pas = resting_[idx];
            Quantity fill = std::min(agg.remainingQty(), pas.remainingQty());
            agg.filledQty += fill;
            pas.filledQty += fill;
            totalVolume_  += fill;
            totalTrades_++;

            SimpleTrade t;
            t.buyOrderId  = (agg.side == Side::BUY)  ? agg.id : pas.id;
            t.sellOrderId = (agg.side == Side::SELL) ? agg.id : pas.id;
            t.price       = pas.price;
            t.qty         = fill;
            outTrades.push_back(t);

            if (pas.remainingQty() == 0) {
                resting_.erase(resting_.begin() + static_cast<std::ptrdiff_t>(idx));
            }
        }
    }
};

const char* statusName(OrderStatus s) {
    switch (s) {
    case OrderStatus::NEW:       return "NEW";
    case OrderStatus::PARTIAL:   return "PARTIAL";
    case OrderStatus::FILLED:    return "FILLED";
    case OrderStatus::CANCELLED: return "CANCELLED";
    case OrderStatus::REJECTED:  return "REJECTED";
    }
    return "UNKNOWN";
}

const char* typeName(OrderType t) {
    switch (t) {
    case OrderType::LIMIT:  return "LIMIT";
    case OrderType::MARKET: return "MARKET";
    case OrderType::IOC:    return "IOC";
    case OrderType::FOK:    return "FOK";
    }
    return "UNKNOWN";
}

void fail(uint64_t seed, uint64_t opIndex, const std::string& opDesc,
          const std::string& reason) {
    std::cerr << "\n[DIFF FAIL] seed=" << seed << " op=" << opIndex
              << "\n  Operation : " << opDesc
              << "\n  Mismatch  : " << reason << "\n";
    std::exit(1);
}

void checkState(uint64_t seed, uint64_t opIndex, const std::string& opDesc,
                const OrderBook& book, const ReferenceBook& ref,
                const std::vector<SimpleTrade>& actualTrades,
                const std::vector<SimpleTrade>& refTrades) {
    if (actualTrades.size() != refTrades.size()) {
        std::ostringstream os;
        os << "trade count expected=" << refTrades.size()
           << " actual=" << actualTrades.size();
        fail(seed, opIndex, opDesc, os.str());
    }
    for (size_t i = 0; i < refTrades.size(); ++i) {
        if (!tradesEqual(actualTrades[i], refTrades[i])) {
            std::ostringstream os;
            os << "trade[" << i << "] expected=("
               << refTrades[i].buyOrderId << "," << refTrades[i].sellOrderId
               << ",px=" << refTrades[i].price << ",qty=" << refTrades[i].qty
               << ") actual=("
               << actualTrades[i].buyOrderId << "," << actualTrades[i].sellOrderId
               << ",px=" << actualTrades[i].price << ",qty=" << actualTrades[i].qty
               << ")";
            fail(seed, opIndex, opDesc, os.str());
        }
    }

    if (book.bestBid() != ref.bestBid()) {
        std::ostringstream os;
        os << "bestBid expected=" << ref.bestBid() << " actual=" << book.bestBid();
        fail(seed, opIndex, opDesc, os.str());
    }
    if (book.bestAsk() != ref.bestAsk()) {
        std::ostringstream os;
        os << "bestAsk expected=" << ref.bestAsk() << " actual=" << book.bestAsk();
        fail(seed, opIndex, opDesc, os.str());
    }
    if (book.spread() != ref.spread()) {
        std::ostringstream os;
        os << "spread mismatch (has_value expected=" << ref.spread().has_value()
           << " actual=" << book.spread().has_value() << ")";
        fail(seed, opIndex, opDesc, os.str());
    }
    if (book.totalOrders() != ref.totalOrders() ||
        book.totalTrades() != ref.totalTrades() ||
        book.totalVolume() != ref.totalVolume()) {
        std::ostringstream os;
        os << "counters expected=(" << ref.totalOrders() << "," << ref.totalTrades()
           << "," << ref.totalVolume() << ") actual=(" << book.totalOrders()
           << "," << book.totalTrades() << "," << book.totalVolume() << ")";
        fail(seed, opIndex, opDesc, os.str());
    }

    auto bBids = book.topBids(10000);
    auto rBids = ref.bids();
    auto bAsks = book.topAsks(10000);
    auto rAsks = ref.asks();

    // Core invariants on actual OrderBook snapshots
    if (!bBids.empty() && !bAsks.empty() && bBids[0].price >= bAsks[0].price) {
        std::ostringstream os;
        os << "crossed book: bestBid=" << bBids[0].price
           << " >= bestAsk=" << bAsks[0].price;
        fail(seed, opIndex, opDesc, os.str());
    }
    for (size_t i = 0; i < bBids.size(); ++i) {
        if (bBids[i].orders <= 0 || bBids[i].qty == 0)
            fail(seed, opIndex, opDesc, "empty or zero-qty bid level");
        if (i > 0 && bBids[i].price >= bBids[i - 1].price)
            fail(seed, opIndex, opDesc, "bid levels not strictly descending");
    }
    for (size_t i = 0; i < bAsks.size(); ++i) {
        if (bAsks[i].orders <= 0 || bAsks[i].qty == 0)
            fail(seed, opIndex, opDesc, "empty or zero-qty ask level");
        if (i > 0 && bAsks[i].price <= bAsks[i - 1].price)
            fail(seed, opIndex, opDesc, "ask levels not strictly ascending");
    }

    if (bBids.size() != rBids.size()) {
        std::ostringstream os;
        os << "bid level count expected=" << rBids.size()
           << " actual=" << bBids.size();
        fail(seed, opIndex, opDesc, os.str());
    }
    for (size_t i = 0; i < rBids.size(); ++i) {
        if (bBids[i].price != rBids[i].price ||
            bBids[i].qty != rBids[i].qty ||
            bBids[i].orders != rBids[i].orders) {
            std::ostringstream os;
            os << "bid level[" << i << "] expected=(px=" << rBids[i].price
               << ",qty=" << rBids[i].qty << ",n=" << rBids[i].orders
               << ") actual=(px=" << bBids[i].price
               << ",qty=" << bBids[i].qty << ",n=" << bBids[i].orders << ")";
            fail(seed, opIndex, opDesc, os.str());
        }
    }

    if (bAsks.size() != rAsks.size()) {
        std::ostringstream os;
        os << "ask level count expected=" << rAsks.size()
           << " actual=" << bAsks.size();
        fail(seed, opIndex, opDesc, os.str());
    }
    for (size_t i = 0; i < rAsks.size(); ++i) {
        if (bAsks[i].price != rAsks[i].price ||
            bAsks[i].qty != rAsks[i].qty ||
            bAsks[i].orders != rAsks[i].orders) {
            std::ostringstream os;
            os << "ask level[" << i << "] expected=(px=" << rAsks[i].price
               << ",qty=" << rAsks[i].qty << ",n=" << rAsks[i].orders
               << ") actual=(px=" << bAsks[i].price
               << ",qty=" << bAsks[i].qty << ",n=" << bAsks[i].orders << ")";
            fail(seed, opIndex, opDesc, os.str());
        }
    }
}

void runSeed(uint64_t seed, uint64_t numOps) {
    OrderBook     book("DIFF");
    ReferenceBook ref;

    std::vector<SimpleTrade> actualTrades;
    std::vector<SimpleTrade> refTrades;
    book.onTrade([&](const Trade& t) {
        actualTrades.push_back({ t.buyOrderId, t.sellOrderId, t.price, t.qty });
    });

    std::mt19937_64 rng(seed);
    std::uniform_int_distribution<int>      opDist(0, 99);
    std::uniform_int_distribution<int>      sideDist(0, 1);
    std::uniform_int_distribution<Price>    tightPxDist(9995, 10005);
    std::uniform_int_distribution<Price>    widePxDist(9980, 10020);
    std::uniform_int_distribution<Quantity> qtyDist(1, 50);

    std::vector<OrderId> seenIds;
    seenIds.reserve(static_cast<size_t>(numOps));
    OrderId nextCallerId = 1;

    for (uint64_t op = 0; op < numOps; ++op) {
        actualTrades.clear();
        refTrades.clear();

        int roll = opDist(rng);
        std::string desc;

        if (roll < 42) {
            // LIMIT (tight cluster 70% of the time for deep FIFO queues)
            Side side = sideDist(rng) == 0 ? Side::BUY : Side::SELL;
            Price px  = (opDist(rng) < 70) ? tightPxDist(rng) : widePxDist(rng);
            Quantity qty = qtyDist(rng);
            OrderId id = nextCallerId++;
            std::ostringstream os;
            os << "ADD id=" << id << " " << sideStr(side) << " "
               << typeName(OrderType::LIMIT) << " px=" << px << " qty=" << qty;
            desc = os.str();

            OrderResult ar = book.addOrder(id, side, px, qty, OrderType::LIMIT);
            OrderResult rr = ref.addOrder(id, side, px, qty, OrderType::LIMIT, refTrades);
            if (ar.id != rr.id || ar.status != rr.status) {
                std::ostringstream es;
                es << "result expected=(" << rr.id << "," << statusName(rr.status)
                   << ") actual=(" << ar.id << "," << statusName(ar.status) << ")";
                fail(seed, op, desc, es.str());
            }
            if (ar.id != kInvalidOrderId) seenIds.push_back(ar.id);
        } else if (roll < 50) {
            // MARKET
            Side side = sideDist(rng) == 0 ? Side::BUY : Side::SELL;
            Quantity qty = qtyDist(rng) * (opDist(rng) < 30 ? 4 : 1);
            OrderId id = nextCallerId++;
            std::ostringstream os;
            os << "ADD id=" << id << " " << sideStr(side) << " "
               << typeName(OrderType::MARKET) << " qty=" << qty;
            desc = os.str();

            OrderResult ar = book.addOrder(id, side, 0, qty, OrderType::MARKET);
            OrderResult rr = ref.addOrder(id, side, 0, qty, OrderType::MARKET, refTrades);
            if (ar.id != rr.id || ar.status != rr.status) {
                std::ostringstream es;
                es << "result expected=(" << rr.id << "," << statusName(rr.status)
                   << ") actual=(" << ar.id << "," << statusName(ar.status) << ")";
                fail(seed, op, desc, es.str());
            }
            if (ar.id != kInvalidOrderId) seenIds.push_back(ar.id);
        } else if (roll < 58) {
            // IOC
            Side side = sideDist(rng) == 0 ? Side::BUY : Side::SELL;
            Price px  = widePxDist(rng);
            Quantity qty = qtyDist(rng);
            OrderId id = nextCallerId++;
            std::ostringstream os;
            os << "ADD id=" << id << " " << sideStr(side) << " "
               << typeName(OrderType::IOC) << " px=" << px << " qty=" << qty;
            desc = os.str();

            OrderResult ar = book.addOrder(id, side, px, qty, OrderType::IOC);
            OrderResult rr = ref.addOrder(id, side, px, qty, OrderType::IOC, refTrades);
            if (ar.id != rr.id || ar.status != rr.status) {
                std::ostringstream es;
                es << "result expected=(" << rr.id << "," << statusName(rr.status)
                   << ") actual=(" << ar.id << "," << statusName(ar.status) << ")";
                fail(seed, op, desc, es.str());
            }
            if (ar.id != kInvalidOrderId) seenIds.push_back(ar.id);
        } else if (roll < 66) {
            // FOK
            Side side = sideDist(rng) == 0 ? Side::BUY : Side::SELL;
            Price px  = tightPxDist(rng);
            Quantity qty = qtyDist(rng) * (opDist(rng) < 40 ? 3 : 1);
            OrderId id = nextCallerId++;
            std::ostringstream os;
            os << "ADD id=" << id << " " << sideStr(side) << " "
               << typeName(OrderType::FOK) << " px=" << px << " qty=" << qty;
            desc = os.str();

            OrderResult ar = book.addOrder(id, side, px, qty, OrderType::FOK);
            OrderResult rr = ref.addOrder(id, side, px, qty, OrderType::FOK, refTrades);
            if (ar.id != rr.id || ar.status != rr.status) {
                std::ostringstream es;
                es << "result expected=(" << rr.id << "," << statusName(rr.status)
                   << ") actual=(" << ar.id << "," << statusName(ar.status) << ")";
                fail(seed, op, desc, es.str());
            }
            if (ar.id != kInvalidOrderId) seenIds.push_back(ar.id);
        } else if (roll < 68) {
            // qty == 0 rejection
            Side side = sideDist(rng) == 0 ? Side::BUY : Side::SELL;
            Price px  = tightPxDist(rng);
            OrderId id = nextCallerId++;
            desc = std::string("ADD id=") + std::to_string(id) + " " +
                   sideStr(side) + " LIMIT qty=0";

            OrderResult ar = book.addOrder(id, side, px, 0, OrderType::LIMIT);
            OrderResult rr = ref.addOrder(id, side, px, 0, OrderType::LIMIT, refTrades);
            if (ar.id != rr.id || ar.status != rr.status) {
                std::ostringstream es;
                es << "result expected=(" << rr.id << "," << statusName(rr.status)
                   << ") actual=(" << ar.id << "," << statusName(ar.status) << ")";
                fail(seed, op, desc, es.str());
            }
        } else if (roll < 70) {
            // kInvalidOrderId == 0 or duplicate/reused seen ID
            Side side = sideDist(rng) == 0 ? Side::BUY : Side::SELL;
            Price px  = tightPxDist(rng);
            Quantity qty = qtyDist(rng);
            OrderId id = kInvalidOrderId;
            if (!seenIds.empty() && opDist(rng) < 70) {
                std::uniform_int_distribution<size_t> idDist(0, seenIds.size() - 1);
                id = seenIds[idDist(rng)];
            }
            std::ostringstream os;
            os << "ADD(BAD/DUP) id=" << id << " " << sideStr(side)
               << " LIMIT px=" << px << " qty=" << qty;
            desc = os.str();

            OrderResult ar = book.addOrder(id, side, px, qty, OrderType::LIMIT);
            OrderResult rr = ref.addOrder(id, side, px, qty, OrderType::LIMIT, refTrades);
            if (ar.id != rr.id || ar.status != rr.status) {
                std::ostringstream es;
                es << "result expected=(" << rr.id << "," << statusName(rr.status)
                   << ") actual=(" << ar.id << "," << statusName(ar.status) << ")";
                fail(seed, op, desc, es.str());
            }
        } else if (roll < 85) {
            // CANCEL (seen ID or nonexistent ID)
            OrderId id = 999999999ULL;
            if (!seenIds.empty() && opDist(rng) < 85) {
                std::uniform_int_distribution<size_t> idDist(0, seenIds.size() - 1);
                id = seenIds[idDist(rng)];
            }
            std::ostringstream os;
            os << "CANCEL id=" << id;
            desc = os.str();

            bool ab = book.cancelOrder(id);
            bool rb = ref.cancelOrder(id);
            if (ab != rb) {
                std::ostringstream es;
                es << "cancel bool expected=" << rb << " actual=" << ab;
                fail(seed, op, desc, es.str());
            }
        } else {
            // MODIFY (newQty == 0, qty decrease/increase, price change/crossing, unknown ID)
            OrderId id = 999999999ULL;
            if (!seenIds.empty() && opDist(rng) < 85) {
                std::uniform_int_distribution<size_t> idDist(0, seenIds.size() - 1);
                id = seenIds[idDist(rng)];
            }
            Price newPx = tightPxDist(rng);
            Quantity newQty = (opDist(rng) < 15) ? 0 : qtyDist(rng);
            std::ostringstream os;
            os << "MODIFY id=" << id << " px=" << newPx << " qty=" << newQty;
            desc = os.str();

            OrderResult ar = book.modifyOrder(id, newPx, newQty);
            OrderResult rr = ref.modifyOrder(id, newPx, newQty, refTrades);
            if (ar.id != rr.id || ar.status != rr.status) {
                std::ostringstream es;
                es << "result expected=(" << rr.id << "," << statusName(rr.status)
                   << ") actual=(" << ar.id << "," << statusName(ar.status) << ")";
                fail(seed, op, desc, es.str());
            }
        }

        checkState(seed, op, desc, book, ref, actualTrades, refTrades);
    }

    std::cout << "[DIFF PASS] seed=" << seed << " ops=" << numOps
              << " trades=" << book.totalTrades()
              << " volume=" << book.totalVolume() << "\n";
}

} // namespace

int main(int argc, char* argv[]) {
    if (argc >= 2) {
        uint64_t seed = std::strtoull(argv[1], nullptr, 10);
        uint64_t ops  = (argc >= 3) ? std::strtoull(argv[2], nullptr, 10) : 100000ULL;
        runSeed(seed, ops);
        return 0;
    }

    const uint64_t seeds[] = { 1ULL, 42ULL, 20261223ULL };
    const uint64_t opsPerSeed = 50000ULL;
    for (uint64_t seed : seeds) {
        runSeed(seed, opsPerSeed);
    }
    return 0;
}
