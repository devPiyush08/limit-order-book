#pragma once
#include "Types.h"
#include "OrderPool.h"
#include "PriceLevel.h"

#include <algorithm>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <iomanip>
#include <limits>
#include <optional>
#include <sstream>
#include <string>
#include <unordered_map>
#include <vector>

class OrderBook {
public:
    static constexpr size_t kDefaultNumTicks = 65536;
    static constexpr Price  kDefaultMinPrice = 0;
    static constexpr size_t kInvalidTick     = std::numeric_limits<size_t>::max();

    using TradeCallback = std::function<void(const Trade&)>;
    using OrderCallback = std::function<void(const Order&)>;

    explicit OrderBook(std::string symbol,
                       size_t maxOrders = kDefaultMaxOrders,
                       Price  minPrice  = kDefaultMinPrice,
                       size_t numTicks  = kDefaultNumTicks)
        : symbol_(std::move(symbol)),
          pool_(maxOrders),
          minPrice_(minPrice),
          numTicks_(numTicks > 0 ? numTicks : kDefaultNumTicks),
          maxPrice_(minPrice_ + static_cast<Price>(numTicks_ - 1)),
          bids_(numTicks_, minPrice_),
          asks_(numTicks_, minPrice_)
    {
        orderIndex_.reserve(maxOrders);
    }

    void onTrade(TradeCallback cb)       { tradeCallback_ = std::move(cb); }
    void onOrderUpdate(OrderCallback cb) { orderCallback_ = std::move(cb); }

    // Caller-supplied OrderId overload (valid IDs >= 1).
    // Previously cancelled/filled IDs are removed from orderIndex_ and may be reused.
    OrderResult addOrder(OrderId id, Side side, Price price, Quantity qty,
                         OrderType type = OrderType::LIMIT) {
        if (inCallback_)           return { kInvalidOrderId, OrderStatus::REJECTED };
        if (id == kInvalidOrderId) return { kInvalidOrderId, OrderStatus::REJECTED };
        if (qty == 0)              return { kInvalidOrderId, OrderStatus::REJECTED };
        if (type != OrderType::MARKET && !inPriceRange(price))
            return { kInvalidOrderId, OrderStatus::REJECTED };
        if (orderIndex_.find(id) != orderIndex_.end())
            return { kInvalidOrderId, OrderStatus::REJECTED };

        // Ensure a resting slot exists before mutating book state for LIMIT orders.
        if (type == OrderType::LIMIT && pool_.freeCount() == 0)
            return { kInvalidOrderId, OrderStatus::REJECTED };

        Order order;
        order.id        = id;
        order.side      = side;
        order.price     = price;
        order.qty       = qty;
        order.filledQty = 0;
        order.type      = type;
        order.status    = OrderStatus::NEW;
        order.timestamp = nowNs();
        order.symbol    = symbol_;

        if (type == OrderType::MARKET) {
            order.price = (side == Side::BUY)
                ? std::numeric_limits<Price>::max()
                : std::numeric_limits<Price>::min();
        }

        if (type == OrderType::FOK) {
            const bool canFill = (side == Side::BUY)
                ? hasLiquidityAsks(order.price, order.qty)
                : hasLiquidityBids(order.price, order.qty);
            if (!canFill) {
                order.status = OrderStatus::CANCELLED;
                notify(order);
                totalOrders_++;
                return { order.id, OrderStatus::CANCELLED };
            }
        }

        match(order);

        if (!order.isFilled()) {
            if (type == OrderType::MARKET || type == OrderType::IOC ||
                type == OrderType::FOK) {
                order.status = OrderStatus::CANCELLED;
                notify(order);
            } else {
                order.status = (order.filledQty > 0)
                    ? OrderStatus::PARTIAL : OrderStatus::NEW;
                insertResting(order);
            }
        }
        totalOrders_++;
        return { order.id, order.status };
    }

    // Convenience auto-ID overload (keeps existing tests concise).
    OrderResult addOrder(Side side, Price price, Quantity qty,
                         OrderType type = OrderType::LIMIT) {
        if (inCallback_) return { kInvalidOrderId, OrderStatus::REJECTED };
        if (qty == 0)    return { kInvalidOrderId, OrderStatus::REJECTED };
        if (type != OrderType::MARKET && !inPriceRange(price))
            return { kInvalidOrderId, OrderStatus::REJECTED };
        return addOrder(nextId_++, side, price, qty, type);
    }

    bool cancelOrder(OrderId id) {
        if (inCallback_) return false;

        auto it = orderIndex_.find(id);
        if (it == orderIndex_.end()) return false;

        const Entry e = it->second;
        Order cancelled = pool_.get(e.poolIdx).order;

        if (e.side == Side::BUY) {
            PriceLevel& level = bids_.levels[e.tickIdx];
            level.erase(pool_, e.poolIdx);
            if (level.empty()) {
                bids_.clearBit(e.tickIdx);
                if (e.tickIdx == bids_.bestIdx) {
                    bids_.bestIdx = bids_.findPrevSet(e.tickIdx);
                }
            }
        } else {
            PriceLevel& level = asks_.levels[e.tickIdx];
            level.erase(pool_, e.poolIdx);
            if (level.empty()) {
                asks_.clearBit(e.tickIdx);
                if (e.tickIdx == asks_.bestIdx) {
                    asks_.bestIdx = asks_.findNextSet(e.tickIdx);
                }
            }
        }

        cancelled.status = OrderStatus::CANCELLED;
        orderIndex_.erase(it);
        pool_.deallocate(e.poolIdx);
        notify(cancelled);
        return true;
    }

    // newQty is interpreted as the new remaining quantity (our chosen convention).
    OrderResult modifyOrder(OrderId id, Price newPrice, Quantity newQty) {
        if (inCallback_) return { kInvalidOrderId, OrderStatus::REJECTED };

        auto it = orderIndex_.find(id);
        if (it == orderIndex_.end()) return { kInvalidOrderId, OrderStatus::REJECTED };

        if (newQty == 0) {
            cancelOrder(id);
            return { id, OrderStatus::CANCELLED };
        }

        // Validate newPrice bounds BEFORE mutating any existing live order.
        if (!inPriceRange(newPrice)) return { kInvalidOrderId, OrderStatus::REJECTED };

        const Entry e = it->second;
        Order& live = pool_.get(e.poolIdx).order;
        const Quantity oldRemaining = live.remainingQty();

        if (newPrice == live.price && newQty <= oldRemaining) {
            const Quantity delta = oldRemaining - newQty;
            if (delta > 0) {
                live.qty -= delta;
                if (e.side == Side::BUY)
                    bids_.levels[e.tickIdx].reduceQty(delta);
                else
                    asks_.levels[e.tickIdx].reduceQty(delta);
                notify(live);
            }
            return { id, live.status };
        }

        // Price change or qty increase: lose FIFO priority, keep same OrderId.
        Order order = live;
        if (e.side == Side::BUY) {
            PriceLevel& level = bids_.levels[e.tickIdx];
            level.erase(pool_, e.poolIdx);
            if (level.empty()) {
                bids_.clearBit(e.tickIdx);
                if (e.tickIdx == bids_.bestIdx) {
                    bids_.bestIdx = bids_.findPrevSet(e.tickIdx);
                }
            }
        } else {
            PriceLevel& level = asks_.levels[e.tickIdx];
            level.erase(pool_, e.poolIdx);
            if (level.empty()) {
                asks_.clearBit(e.tickIdx);
                if (e.tickIdx == asks_.bestIdx) {
                    asks_.bestIdx = asks_.findNextSet(e.tickIdx);
                }
            }
        }
        orderIndex_.erase(it);
        pool_.deallocate(e.poolIdx);

        order.price     = newPrice;
        order.qty       = newQty;
        order.filledQty = 0;
        order.status    = OrderStatus::NEW;
        order.timestamp = nowNs();

        match(order);
        if (!order.isFilled()) {
            order.status = (order.filledQty > 0)
                ? OrderStatus::PARTIAL : OrderStatus::NEW;
            insertResting(order);
        }
        return { id, order.status };
    }

    Price bestBid() const {
        return (bids_.bestIdx == kInvalidTick) ? 0 : tickToPrice(bids_.bestIdx);
    }
    Price bestAsk() const {
        return (asks_.bestIdx == kInvalidTick) ? 0 : tickToPrice(asks_.bestIdx);
    }
    std::optional<Price> spread() const {
        if (bids_.bestIdx == kInvalidTick || asks_.bestIdx == kInvalidTick)
            return std::nullopt;
        return tickToPrice(asks_.bestIdx) - tickToPrice(bids_.bestIdx);
    }

    uint64_t totalOrders()  const { return totalOrders_; }
    uint64_t totalTrades()  const { return totalTrades_; }
    uint64_t totalVolume()  const { return totalVolume_; }
    size_t   poolInUse()    const { return pool_.inUse(); }
    size_t   poolFree()     const { return pool_.freeCount(); }
    size_t   poolCapacity() const { return pool_.capacity(); }
    Price    minPrice()     const { return minPrice_; }
    Price    maxPrice()     const { return maxPrice_; }
    size_t   numTicks()     const { return numTicks_; }
    const std::string& symbol() const { return symbol_; }

    struct Level { Price price; Quantity qty; int orders; };

    std::vector<Level> topBids(int n = 5) const {
        std::vector<Level> out;
        if (n <= 0 || bids_.bestIdx == kInvalidTick) return out;
        out.reserve(static_cast<size_t>(n));
        size_t idx = bids_.bestIdx;
        while (idx != kInvalidTick && static_cast<int>(out.size()) < n) {
            const PriceLevel& lv = bids_.levels[idx];
            out.push_back({ tickToPrice(idx), lv.totalQty, static_cast<int>(lv.size()) });
            idx = bids_.findPrevSet(idx);
        }
        return out;
    }

    std::vector<Level> topAsks(int n = 5) const {
        std::vector<Level> out;
        if (n <= 0 || asks_.bestIdx == kInvalidTick) return out;
        out.reserve(static_cast<size_t>(n));
        size_t idx = asks_.bestIdx;
        while (idx != kInvalidTick && static_cast<int>(out.size()) < n) {
            const PriceLevel& lv = asks_.levels[idx];
            out.push_back({ tickToPrice(idx), lv.totalQty, static_cast<int>(lv.size()) });
            idx = asks_.findNextSet(idx);
        }
        return out;
    }

    std::string toString(int depth = 5) const {
        std::ostringstream oss;
        std::vector<Level> askLevels = topAsks(depth);
        std::vector<Level> bidLevels = topBids(depth);

        oss << "\n+======================================+\n";
        oss << "|  ORDER BOOK  [" << std::left << std::setw(20) << symbol_ << "]|\n";
        oss << "+======================================+\n";
        oss << "|  Side   Price       Qty      Orders  |\n";
        oss << "+======================================+\n";

        for (int i = static_cast<int>(askLevels.size()) - 1; i >= 0; --i) {
            Level& a = askLevels[static_cast<size_t>(i)];
            oss << "|  ASK  " << std::right
                << std::setw(9)  << priceToStr(a.price)
                << std::setw(11) << a.qty
                << std::setw(8)  << a.orders << "    |\n";
        }
        std::optional<Price> sp = spread();
        oss << "|  -- SPREAD: " << std::setw(6) << (sp ? priceToStr(*sp) : "N/A")
            << " ------------------  |\n";
        for (size_t i = 0; i < bidLevels.size(); ++i) {
            Level& b = bidLevels[i];
            oss << "|  BID  " << std::right
                << std::setw(9)  << priceToStr(b.price)
                << std::setw(11) << b.qty
                << std::setw(8)  << b.orders << "    |\n";
        }
        oss << "+======================================+\n";
        oss << "  Orders: " << totalOrders_ << "  Trades: " << totalTrades_
            << "  Volume: " << totalVolume_ << "\n";
        return oss.str();
    }

private:
    struct BookSide {
        std::vector<PriceLevel> levels;
        std::vector<uint64_t>   bitmap;
        size_t                  bestIdx { kInvalidTick };

        BookSide(size_t numTicks, Price minPx)
            : levels(numTicks),
              bitmap((numTicks + 63) / 64, 0ULL)
        {
            for (size_t i = 0; i < numTicks; ++i) {
                levels[i].price = minPx + static_cast<Price>(i);
            }
        }

        void setBit(size_t idx)   { bitmap[idx >> 6] |= (1ULL << (idx & 63)); }
        void clearBit(size_t idx) { bitmap[idx >> 6] &= ~(1ULL << (idx & 63)); }

        // Highest set bit strictly below `idx` (assumes `idx` bit was cleared if searching next best).
        size_t findPrevSet(size_t idx) const {
            size_t w = idx >> 6;
            const uint32_t bit = static_cast<uint32_t>(idx & 63);
            if (bit > 0) {
                const uint64_t mask = (~0ULL) >> (64 - bit);
                const uint64_t word = bitmap[w] & mask;
                if (word != 0) {
                    return (w << 6) + static_cast<size_t>(63 - __builtin_clzll(word));
                }
            }
            while (w > 0) {
                --w;
                const uint64_t word = bitmap[w];
                if (word != 0) {
                    return (w << 6) + static_cast<size_t>(63 - __builtin_clzll(word));
                }
            }
            return kInvalidTick;
        }

        // Lowest set bit strictly above `idx` (assumes `idx` bit was cleared if searching next best).
        size_t findNextSet(size_t idx) const {
            size_t w = idx >> 6;
            const uint32_t bit = static_cast<uint32_t>(idx & 63);
            if (bit < 63) {
                const uint64_t mask = (~0ULL) << (bit + 1);
                const uint64_t word = bitmap[w] & mask;
                if (word != 0) {
                    return (w << 6) + static_cast<size_t>(__builtin_ctzll(word));
                }
            }
            for (++w; w < bitmap.size(); ++w) {
                const uint64_t word = bitmap[w];
                if (word != 0) {
                    return (w << 6) + static_cast<size_t>(__builtin_ctzll(word));
                }
            }
            return kInvalidTick;
        }
    };

    struct Entry {
        size_t   tickIdx { kInvalidTick };
        uint32_t poolIdx { kNullIdx };
        Side     side    { Side::BUY };
    };

    std::string symbol_;
    OrderPool   pool_;
    Price       minPrice_;
    size_t      numTicks_;
    Price       maxPrice_;
    BookSide    bids_;
    BookSide    asks_;
    // Note: std::unordered_map::reserve() only pre-allocates buckets; inserts
    // still allocate nodes. Zero-allocation here applies only to OrderPool & PriceLevel.
    std::unordered_map<OrderId, Entry> orderIndex_;

    uint64_t nextId_      { 1 };
    uint64_t totalOrders_ { 0 };
    uint64_t totalTrades_ { 0 };
    uint64_t totalVolume_ { 0 };

    TradeCallback tradeCallback_;
    OrderCallback orderCallback_;
    bool          inCallback_ { false };

    struct CallbackGuard {
        bool& flag;
        bool  prev;
        explicit CallbackGuard(bool& f) : flag(f), prev(f) { flag = true; }
        ~CallbackGuard() { flag = prev; }
    };

    bool inPriceRange(Price p) const {
        return p >= minPrice_ && p <= maxPrice_;
    }

    size_t priceToTick(Price p) const {
        assert(inPriceRange(p));
        return static_cast<size_t>(p - minPrice_);
    }

    Price tickToPrice(size_t idx) const {
        return minPrice_ + static_cast<Price>(idx);
    }

    bool hasLiquidityAsks(Price limitPrice, Quantity needed) const {
        Quantity avail = 0;
        size_t idx = asks_.bestIdx;
        while (idx != kInvalidTick) {
            const Price levelPx = tickToPrice(idx);
            if (limitPrice < levelPx) break;
            const Quantity lvQty = asks_.levels[idx].totalQty;
            if (lvQty >= needed - avail) return true;
            avail += lvQty;
            idx = asks_.findNextSet(idx);
        }
        return false;
    }

    bool hasLiquidityBids(Price limitPrice, Quantity needed) const {
        Quantity avail = 0;
        size_t idx = bids_.bestIdx;
        while (idx != kInvalidTick) {
            const Price levelPx = tickToPrice(idx);
            if (limitPrice > levelPx) break;
            const Quantity lvQty = bids_.levels[idx].totalQty;
            if (lvQty >= needed - avail) return true;
            avail += lvQty;
            idx = bids_.findPrevSet(idx);
        }
        return false;
    }

    void match(Order& aggressor) {
        if (aggressor.side == Side::BUY)
            matchAgainst(aggressor, asks_, true);
        else
            matchAgainst(aggressor, bids_, false);
    }

    void matchAgainst(Order& aggressor, BookSide& book, bool isAskSide) {
        while (!aggressor.isFilled() && book.bestIdx != kInvalidTick) {
            const size_t idx = book.bestIdx;
            const Price levelPx = tickToPrice(idx);

            const bool crosses = (aggressor.side == Side::BUY)
                ? (aggressor.price >= levelPx)
                : (aggressor.price <= levelPx);
            if (!crosses) break;

            PriceLevel& level = book.levels[idx];

            while (!aggressor.isFilled() && !level.empty()) {
                const uint32_t pasIdx = level.front();
                Order& passive = pool_.get(pasIdx).order;
                const Quantity fillQty = std::min(aggressor.remainingQty(),
                                                  passive.remainingQty());

                aggressor.filledQty += fillQty;
                passive.filledQty   += fillQty;
                level.reduceQty(fillQty);
                totalVolume_ += fillQty;
                totalTrades_++;

                Trade trade;
                trade.buyOrderId  = (aggressor.side == Side::BUY)  ? aggressor.id : passive.id;
                trade.sellOrderId = (aggressor.side == Side::SELL) ? aggressor.id : passive.id;
                trade.price       = levelPx;
                trade.qty         = fillQty;
                trade.timestamp   = nowNs();
                trade.symbol      = symbol_;
                if (tradeCallback_) {
                    CallbackGuard guard(inCallback_);
                    tradeCallback_(trade);
                }

                if (passive.isFilled()) {
                    Order filledPas = passive;
                    filledPas.status = OrderStatus::FILLED;
                    level.erase(pool_, pasIdx);
                    orderIndex_.erase(filledPas.id);
                    pool_.deallocate(pasIdx);
                    notify(filledPas);
                } else {
                    passive.status = OrderStatus::PARTIAL;
                    notify(passive);
                }

                aggressor.status = aggressor.isFilled()
                    ? OrderStatus::FILLED : OrderStatus::PARTIAL;
                notify(aggressor);
            }

            if (level.empty()) {
                book.clearBit(idx);
                book.bestIdx = isAskSide ? book.findNextSet(idx)
                                         : book.findPrevSet(idx);
            }
        }
    }

    void insertResting(const Order& order) {
        const uint32_t slot = pool_.allocate();
        assert(slot != kNullIdx);
        pool_.get(slot).order = order;

        const size_t idx = priceToTick(order.price);
        Entry e;
        e.tickIdx = idx;
        e.poolIdx = slot;
        e.side    = order.side;

        if (order.side == Side::BUY) {
            bids_.levels[idx].pushBack(pool_, slot);
            bids_.setBit(idx);
            if (bids_.bestIdx == kInvalidTick || idx > bids_.bestIdx) {
                bids_.bestIdx = idx;
            }
        } else {
            asks_.levels[idx].pushBack(pool_, slot);
            asks_.setBit(idx);
            if (asks_.bestIdx == kInvalidTick || idx < asks_.bestIdx) {
                asks_.bestIdx = idx;
            }
        }
        orderIndex_[order.id] = e;
    }

    void notify(const Order& o) {
        if (orderCallback_) {
            CallbackGuard guard(inCallback_);
            orderCallback_(o);
        }
    }

    static std::string priceToStr(Price p) {
        std::ostringstream oss;
        oss << std::fixed << std::setprecision(2) << (p / 100.0);
        return oss.str();
    }
};
