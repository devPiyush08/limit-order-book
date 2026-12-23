#pragma once
#include "Types.h"
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <vector>

// Pre-allocated, power-of-two open-addressing hash map (OrderId -> Value).
// Uses kInvalidOrderId (0) as empty sentinel, SplitMix64 mixing, and
// backward-shift deletion (no tombstones). Zero heap allocations after construction.
template<typename Value>
class FlatOrderMap {
public:
    explicit FlatOrderMap(size_t maxItems)
        : cap_(computeCapacity(maxItems)),
          mask_(cap_ - 1),
          table_(cap_)
    {}

    bool contains(OrderId key) const {
        return find(key) != nullptr;
    }

    Value* find(OrderId key) {
        if (key == kInvalidOrderId) return nullptr;
        size_t idx = hashKey(key) & mask_;
        while (true) {
            if (table_[idx].key == key)             return &table_[idx].val;
            if (table_[idx].key == kInvalidOrderId) return nullptr;
            idx = (idx + 1) & mask_;
        }
    }

    const Value* find(OrderId key) const {
        if (key == kInvalidOrderId) return nullptr;
        size_t idx = hashKey(key) & mask_;
        while (true) {
            if (table_[idx].key == key)             return &table_[idx].val;
            if (table_[idx].key == kInvalidOrderId) return nullptr;
            idx = (idx + 1) & mask_;
        }
    }

    bool insert(OrderId key, const Value& val) {
        if (key == kInvalidOrderId) return false;
        assert(size_ < cap_);
        size_t idx = hashKey(key) & mask_;
        while (table_[idx].key != kInvalidOrderId) {
            if (table_[idx].key == key) return false;
            idx = (idx + 1) & mask_;
        }
        table_[idx].key = key;
        table_[idx].val = val;
        size_++;
        return true;
    }

    bool erase(OrderId key) {
        if (key == kInvalidOrderId) return false;
        size_t idx = hashKey(key) & mask_;
        while (true) {
            if (table_[idx].key == key)             break;
            if (table_[idx].key == kInvalidOrderId) return false;
            idx = (idx + 1) & mask_;
        }

        size_--;
        size_t hole = idx;
        size_t curr = (hole + 1) & mask_;
        while (table_[curr].key != kInvalidOrderId) {
            const size_t home = hashKey(table_[curr].key) & mask_;
            if (((hole - home) & mask_) < ((curr - home) & mask_)) {
                table_[hole] = table_[curr];
                hole = curr;
            }
            curr = (curr + 1) & mask_;
        }
        table_[hole].key = kInvalidOrderId;
        return true;
    }

    size_t size()     const { return size_; }
    size_t capacity() const { return cap_; }

private:
    struct Slot {
        OrderId key { kInvalidOrderId };
        Value   val {};
    };

    size_t            cap_;
    size_t            mask_;
    size_t            size_ { 0 };
    std::vector<Slot> table_;

    static size_t computeCapacity(size_t maxItems) {
        const size_t target = (maxItems == 0) ? 2 : (maxItems * 2);
        size_t cap = 2;
        while (cap < target) cap <<= 1;
        return cap;
    }

    static size_t hashKey(OrderId x) {
        x += 0x9e3779b97f4a7c15ULL;
        x = (x ^ (x >> 30)) * 0xbf58476d1ce4e5b9ULL;
        x = (x ^ (x >> 27)) * 0x94d049bb133111ebULL;
        x = x ^ (x >> 31);
        return static_cast<size_t>(x);
    }
};
