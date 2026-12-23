#pragma once
#include "Types.h"
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <vector>

constexpr uint32_t kNullIdx          = std::numeric_limits<uint32_t>::max();
constexpr size_t   kDefaultMaxOrders = static_cast<size_t>(1) << 18; // 262,144

struct OrderNode {
    Order    order{};
    uint32_t prev { kNullIdx };
    uint32_t next { kNullIdx };
};

// Pre-allocated contiguous order pool with intrusive singly-linked free list.
// All allocate/deallocate operations are O(1) with zero heap allocations after construction.
class OrderPool {
public:
    explicit OrderPool(size_t capacity = kDefaultMaxOrders)
        : nodes_(capacity)
    {
        reset();
    }

    void reset() {
        const size_t cap = nodes_.size();
        for (size_t i = 0; i < cap; ++i) {
            nodes_[i].prev = kNullIdx;
            nodes_[i].next = (i + 1 < cap)
                ? static_cast<uint32_t>(i + 1)
                : kNullIdx;
        }
        freeHead_  = (cap > 0) ? 0u : kNullIdx;
        liveCount_ = 0;
    }

    uint32_t allocate() {
        if (freeHead_ == kNullIdx) return kNullIdx;
        const uint32_t idx = freeHead_;
        freeHead_ = nodes_[idx].next;
        nodes_[idx].prev = kNullIdx;
        nodes_[idx].next = kNullIdx;
        liveCount_++;
        return idx;
    }

    void deallocate(uint32_t idx) {
        assert(idx < nodes_.size());
        assert(liveCount_ > 0);
        nodes_[idx].prev = kNullIdx;
        nodes_[idx].next = freeHead_;
        freeHead_ = idx;
        liveCount_--;
    }

    OrderNode&       get(uint32_t idx)       { assert(idx < nodes_.size()); return nodes_[idx]; }
    const OrderNode& get(uint32_t idx) const { assert(idx < nodes_.size()); return nodes_[idx]; }

    size_t inUse()     const { return liveCount_; }
    size_t freeCount() const { return nodes_.size() - liveCount_; }
    size_t capacity()  const { return nodes_.size(); }

private:
    std::vector<OrderNode> nodes_;
    uint32_t freeHead_  { kNullIdx };
    size_t   liveCount_ { 0 };
};
