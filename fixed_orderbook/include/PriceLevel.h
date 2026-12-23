#pragma once
#include "OrderPool.h"
#include "Types.h"
#include <cassert>
#include <cstddef>

// ─── PriceLevel ───────────────────────────────────────────────────────────────
// Intrusive doubly-linked FIFO queue backed by OrderPool uint32_t indices.
// All operations are O(1) with zero heap allocations.
class PriceLevel {
public:
    Price    price      { 0 };
    Quantity totalQty   { 0 };
    uint32_t head       { kNullIdx };
    uint32_t tail       { kNullIdx };
    size_t   orderCount { 0 };

    explicit PriceLevel(Price p = 0) : price(p) {}

    // Append order index to back of queue – O(1)
    void pushBack(OrderPool& pool, uint32_t idx) {
        OrderNode& node = pool.get(idx);
        node.prev = tail;
        node.next = kNullIdx;
        if (tail != kNullIdx) {
            pool.get(tail).next = idx;
        } else {
            head = idx;
        }
        tail = idx;
        totalQty += node.order.remainingQty();
        orderCount++;
    }

    // Remove order index from queue – O(1)
    void erase(OrderPool& pool, uint32_t idx) {
        OrderNode& node = pool.get(idx);
        const Quantity rem = node.order.remainingQty();
        assert(totalQty >= rem);
        totalQty -= rem;

        if (node.prev != kNullIdx) {
            pool.get(node.prev).next = node.next;
        } else {
            head = node.next;
        }
        if (node.next != kNullIdx) {
            pool.get(node.next).prev = node.prev;
        } else {
            tail = node.prev;
        }
        node.prev = kNullIdx;
        node.next = kNullIdx;
        assert(orderCount > 0);
        orderCount--;
    }

    // Reduce aggregate qty (partial fill / in-place qty reduction) – O(1)
    void reduceQty(Quantity qty) {
        if (totalQty >= qty) totalQty -= qty;
        else                 totalQty  = 0;
    }

    uint32_t front() const { return head; }
    bool     empty() const { return orderCount == 0; }
    size_t   size()  const { return orderCount; }
};
