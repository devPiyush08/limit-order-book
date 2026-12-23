#pragma once
#include "Types.h"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <functional>
#include <random>
#include <thread>
#include <vector>

struct FeedEvent {
    enum Type : uint8_t { NEW_ORDER, CANCEL, MODIFY } type { NEW_ORDER };
    OrderId   orderId  { kInvalidOrderId };
    Side      side     { Side::BUY };
    Price     price    { 0 };
    Quantity  qty      { 0 };
    OrderId   targetId { kInvalidOrderId };
    Price     newPrice { 0 };
    Quantity  newQty   { 0 };
};

class MarketDataFeed {
public:
    using EventCallback = std::function<void(const FeedEvent&)>;

    explicit MarketDataFeed(Price midPrice = 10000,
                            double /*tickSize*/ = 1.0,
                            uint32_t targetOps = 5000)
        : mid_(midPrice),
          targetOps_(targetOps > 0 ? targetOps : 1),
          rng_(std::random_device{}()),
          priceDist_(-20, 20),
          qtySide_(1, 200),
          actionDist_(0, 99)
    {
        recentIds_.reserve(kMaxTrackedIds);
    }

    ~MarketDataFeed() { stop(); }

    MarketDataFeed(const MarketDataFeed&) = delete;
    MarketDataFeed& operator=(const MarketDataFeed&) = delete;

    void onEvent(EventCallback cb) { callback_ = std::move(cb); }

    void start() {
        bool expected = false;
        if (!running_.compare_exchange_strong(expected, true,
                                              std::memory_order_acq_rel)) {
            return;
        }
        thread_ = std::thread([this] { run(); });
    }

    void stop() {
        running_.store(false, std::memory_order_release);
        if (thread_.joinable()) thread_.join();
    }

    bool isRunning() const { return running_.load(std::memory_order_acquire); }
    uint64_t eventsEmitted() const { return emitted_.load(std::memory_order_relaxed); }

private:
    static constexpr size_t kMaxTrackedIds = 4096;

    Price    mid_;
    uint32_t targetOps_;
    std::atomic<bool>     running_ { false };
    std::atomic<uint64_t> emitted_ { 0 };
    std::thread           thread_;
    EventCallback         callback_;

    std::mt19937_64 rng_;
    std::uniform_int_distribution<int>      priceDist_;
    std::uniform_int_distribution<uint64_t> qtySide_;
    std::uniform_int_distribution<int>      actionDist_;

    OrderId              nextOrderId_ { 1 };
    std::vector<OrderId> recentIds_;

    void run() {
        using namespace std::chrono;
        const nanoseconds periodNs(1000000000ULL / targetOps_);
        auto next = steady_clock::now();

        while (running_.load(std::memory_order_acquire)) {
            emit();
            next += periodNs;
            const auto now = steady_clock::now();
            if (next < now) next = now;
            if (running_.load(std::memory_order_acquire)) {
                std::this_thread::sleep_until(next);
            }
        }
    }

    void emit() {
        if (!callback_) return;

        int action = actionDist_(rng_);
        FeedEvent ev;

        if (recentIds_.empty() || action < 70) {
            ev.type    = FeedEvent::NEW_ORDER;
            ev.orderId = nextOrderId_++;
            ev.side    = (actionDist_(rng_) % 2 == 0) ? Side::BUY : Side::SELL;
            ev.price   = std::max<Price>(1, mid_ + static_cast<Price>(priceDist_(rng_)));
            ev.qty     = qtySide_(rng_);
            if (recentIds_.size() < kMaxTrackedIds) {
                recentIds_.push_back(ev.orderId);
            } else {
                std::uniform_int_distribution<size_t> slotDist(0, recentIds_.size() - 1);
                recentIds_[slotDist(rng_)] = ev.orderId;
            }
        } else if (action < 90) {
            ev.type = FeedEvent::CANCEL;
            std::uniform_int_distribution<size_t> idDist(0, recentIds_.size() - 1);
            size_t idx  = idDist(rng_);
            ev.targetId = recentIds_[idx];
            recentIds_[idx] = recentIds_.back();
            recentIds_.pop_back();
        } else {
            ev.type = FeedEvent::MODIFY;
            std::uniform_int_distribution<size_t> idDist(0, recentIds_.size() - 1);
            size_t idx  = idDist(rng_);
            ev.targetId = recentIds_[idx];
            ev.newPrice = std::max<Price>(1, mid_ + static_cast<Price>(priceDist_(rng_)));
            ev.newQty   = qtySide_(rng_);
        }

        callback_(ev);
        const uint64_t count = emitted_.fetch_add(1, std::memory_order_relaxed) + 1;

        if (count % 500 == 0) {
            Price delta = static_cast<Price>((actionDist_(rng_) % 3) - 1);
            if (mid_ + delta > 100) mid_ += delta;
        }
    }
};
