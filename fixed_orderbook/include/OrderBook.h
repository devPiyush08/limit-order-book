#pragma once
#include "Types.h"
#include "OrderPool.h"
#include "PriceLevel.h"

#include <algorithm>
#include <functional>
#include <iomanip>
#include <limits>
#include <map>
#include <optional>
#include <sstream>
#include <string>
#include <unordered_map>
#include <vector>

class OrderBook {
public:
    using TradeCallback = std::function<void(const Trade&)>;
    using OrderCallback = std::function<void(const Order&)>;

    explicit OrderBook(std::string symbol, size_t maxOrders = kDefaultMaxOrders)
        : symbol_(std::move(symbol)), pool_(maxOrders)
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
            bool canFill = (side == Side::BUY)
                ? hasLiquidity(asks_, side, order.price, order.qty)
                : hasLiquidity(bids_, side, order.price, order.qty);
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
        return addOrder(nextId_++, side, price, qty, type);
    }

    bool cancelOrder(OrderId id) {
        if (inCallback_) return false;

        auto it = orderIndex_.find(id);
        if (it == orderIndex_.end()) return false;

        Entry e = it->second;
        Order cancelled = pool_.get(e.poolIdx).order;

        if (e.side == Side::BUY) {
            PriceLevel& level = e.bidLevelIt->second;
            level.erase(pool_, e.poolIdx);
            if (level.empty()) bids_.erase(e.bidLevelIt);
        } else {
            PriceLevel& level = e.askLevelIt->second;
            level.erase(pool_, e.poolIdx);
            if (level.empty()) asks_.erase(e.askLevelIt);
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

        Entry e = it->second;
        Order& live = pool_.get(e.poolIdx).order;
        const Quantity oldRemaining = live.remainingQty();

        if (newPrice == live.price && newQty <= oldRemaining) {
            const Quantity delta = oldRemaining - newQty;
            if (delta > 0) {
                live.qty -= delta;
                if (e.side == Side::BUY)
                    e.bidLevelIt->second.reduceQty(delta);
                else
                    e.askLevelIt->second.reduceQty(delta);
                notify(live);
            }
            return { id, live.status };
        }

        // Price change or qty increase: lose FIFO priority, keep same OrderId.
        Order order = live;
        if (e.side == Side::BUY) {
            PriceLevel& level = e.bidLevelIt->second;
            level.erase(pool_, e.poolIdx);
            if (level.empty()) bids_.erase(e.bidLevelIt);
        } else {
            PriceLevel& level = e.askLevelIt->second;
            level.erase(pool_, e.poolIdx);
            if (level.empty()) asks_.erase(e.askLevelIt);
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

    Price    bestBid()      const { return bids_.empty() ? 0 : bids_.begin()->first; }
    Price    bestAsk()      const { return asks_.empty() ? 0 : asks_.begin()->first; }
    std::optional<Price> spread() const {
        if (bids_.empty() || asks_.empty()) return std::nullopt;
        return asks_.begin()->first - bids_.begin()->first;
    }
    uint64_t totalOrders()  const { return totalOrders_; }
    uint64_t totalTrades()  const { return totalTrades_; }
    uint64_t totalVolume()  const { return totalVolume_; }
    size_t   poolInUse()    const { return pool_.inUse(); }
    size_t   poolFree()     const { return pool_.freeCount(); }
    size_t   poolCapacity() const { return pool_.capacity(); }
    const std::string& symbol() const { return symbol_; }

    struct Level { Price price; Quantity qty; int orders; };
    std::vector<Level> topBids(int n = 5) const { return topLevels(bids_, n); }
    std::vector<Level> topAsks(int n = 5) const { return topLevels(asks_, n); }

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
    using BidMap = std::map<Price, PriceLevel, std::greater<Price>>;
    using AskMap = std::map<Price, PriceLevel, std::less<Price>>;

    struct Entry {
        BidMap::iterator bidLevelIt;
        AskMap::iterator askLevelIt;
        uint32_t         poolIdx { kNullIdx };
        Side             side    { Side::BUY };
    };

    std::string symbol_;
    OrderPool   pool_;
    BidMap      bids_;
    AskMap      asks_;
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

    template<typename BookSide>
    bool hasLiquidity(const BookSide& book, Side side,
                      Price limitPrice, Quantity needed) const {
        Quantity avail = 0;
        for (const auto& kv : book) {
            Price levelPx = kv.first;
            bool crosses = (side == Side::BUY)
                ? (limitPrice >= levelPx)
                : (limitPrice <= levelPx);
            if (!crosses) break;
            if (kv.second.totalQty >= needed - avail) return true;
            avail += kv.second.totalQty;
        }
        return false;
    }

    void match(Order& aggressor) {
        if (aggressor.side == Side::BUY)
            matchAgainst(aggressor, asks_);
        else
            matchAgainst(aggressor, bids_);
    }

    template<typename BookSide>
    void matchAgainst(Order& aggressor, BookSide& book) {
        while (!aggressor.isFilled() && !book.empty()) {
            auto levelIt = book.begin();
            Price levelPx = levelIt->first;

            bool crosses = (aggressor.side == Side::BUY)
                ? (aggressor.price >= levelPx)
                : (aggressor.price <= levelPx);
            if (!crosses) break;

            PriceLevel& level = levelIt->second;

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
            if (level.empty()) book.erase(levelIt);
        }
    }

    void insertResting(const Order& order) {
        const uint32_t slot = pool_.allocate();
        assert(slot != kNullIdx);
        pool_.get(slot).order = order;

        Entry e;
        e.side    = order.side;
        e.poolIdx = slot;
        if (order.side == Side::BUY) {
            auto res = bids_.emplace(order.price, PriceLevel(order.price));
            e.bidLevelIt = res.first;
            res.first->second.pushBack(pool_, slot);
        } else {
            auto res = asks_.emplace(order.price, PriceLevel(order.price));
            e.askLevelIt = res.first;
            res.first->second.pushBack(pool_, slot);
        }
        orderIndex_[order.id] = e;
    }

    void notify(const Order& o) {
        if (orderCallback_) {
            CallbackGuard guard(inCallback_);
            orderCallback_(o);
        }
    }

    template<typename Map>
    std::vector<Level> topLevels(const Map& m, int n) const {
        std::vector<Level> out;
        out.reserve(static_cast<size_t>(n > 0 ? n : 0));
        for (const auto& kv : m) {
            if (static_cast<int>(out.size()) >= n) break;
            Level lv;
            lv.price  = kv.first;
            lv.qty    = kv.second.totalQty;
            lv.orders = static_cast<int>(kv.second.size());
            out.push_back(lv);
        }
        return out;
    }

    static std::string priceToStr(Price p) {
        std::ostringstream oss;
        oss << std::fixed << std::setprecision(2) << (p / 100.0);
        return oss.str();
    }
};
