#include "../include/Metrics.h"
#include "../include/OrderBook.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <iomanip>
#include <iostream>
#include <new>
#include <random>
#include <string>
#include <vector>

namespace {
std::atomic<bool>     g_trackAllocs { false };
std::atomic<uint64_t> g_allocCount  { 0 };
std::atomic<uint64_t> g_allocBytes  { 0 };

inline void resetAllocStats() {
    g_allocCount.store(0, std::memory_order_relaxed);
    g_allocBytes.store(0, std::memory_order_relaxed);
}
} // namespace

void* operator new(std::size_t n) {
    if (g_trackAllocs.load(std::memory_order_relaxed)) {
        g_allocCount.fetch_add(1, std::memory_order_relaxed);
        g_allocBytes.fetch_add(static_cast<uint64_t>(n), std::memory_order_relaxed);
    }
    void* p = std::malloc(n == 0 ? 1 : n);
    if (!p) throw std::bad_alloc();
    return p;
}

void* operator new[](std::size_t n) {
    if (g_trackAllocs.load(std::memory_order_relaxed)) {
        g_allocCount.fetch_add(1, std::memory_order_relaxed);
        g_allocBytes.fetch_add(static_cast<uint64_t>(n), std::memory_order_relaxed);
    }
    void* p = std::malloc(n == 0 ? 1 : n);
    if (!p) throw std::bad_alloc();
    return p;
}

void operator delete(void* p) noexcept { std::free(p); }
void operator delete(void* p, std::size_t) noexcept { std::free(p); }
void operator delete[](void* p) noexcept { std::free(p); }
void operator delete[](void* p, std::size_t) noexcept { std::free(p); }

namespace {

enum class OpKind : uint8_t { ADD, CANCEL, MODIFY };

struct BenchOp {
    OpKind    kind     { OpKind::ADD };
    OrderId   id       { 0 };
    Side      side     { Side::BUY };
    OrderType type     { OrderType::LIMIT };
    Price     price    { 10000 };
    Quantity  qty      { 10 };
};

uint64_t measureSteadyClockTickNs() {
    using Clock = std::chrono::steady_clock;
    uint64_t minDelta = ~0ULL;
    auto prev = Clock::now();
    for (int i = 0; i < 10000; ++i) {
        auto cur = Clock::now();
        auto d = static_cast<uint64_t>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(cur - prev).count());
        if (d > 0 && d < minDelta) minDelta = d;
        prev = cur;
    }
    return minDelta == ~0ULL ? 0 : minDelta;
}

std::vector<BenchOp> generateMixed(size_t count, uint64_t seed) {
    std::vector<BenchOp> ops;
    ops.reserve(count);
    std::mt19937_64 rng(seed);
    std::uniform_int_distribution<int>      rollDist(0, 99);
    std::uniform_int_distribution<int>      sideDist(0, 1);
    std::uniform_int_distribution<Price>    pxDist(9980, 10020);
    std::uniform_int_distribution<Quantity> qtyDist(1, 100);

    std::vector<OrderId> activeIds;
    activeIds.reserve(count);
    OrderId nextId = 1;

    for (size_t i = 0; i < count; ++i) {
        int r = rollDist(rng);
        BenchOp op;
        if (activeIds.empty() || r < 50) {
            op.kind  = OpKind::ADD;
            op.id    = nextId++;
            op.side  = sideDist(rng) == 0 ? Side::BUY : Side::SELL;
            op.type  = OrderType::LIMIT;
            op.price = pxDist(rng);
            op.qty   = qtyDist(rng);
            activeIds.push_back(op.id);
        } else if (r < 75) {
            std::uniform_int_distribution<size_t> idDist(0, activeIds.size() - 1);
            size_t idx = idDist(rng);
            op.kind = OpKind::CANCEL;
            op.id   = activeIds[idx];
            activeIds[idx] = activeIds.back();
            activeIds.pop_back();
        } else if (r < 90) {
            std::uniform_int_distribution<size_t> idDist(0, activeIds.size() - 1);
            op.kind  = OpKind::MODIFY;
            op.id    = activeIds[idDist(rng)];
            op.price = pxDist(rng);
            op.qty   = qtyDist(rng);
        } else {
            op.kind  = OpKind::ADD;
            op.id    = nextId++;
            op.side  = sideDist(rng) == 0 ? Side::BUY : Side::SELL;
            int t    = r % 3;
            op.type  = (t == 0) ? OrderType::MARKET
                     : (t == 1) ? OrderType::IOC
                                : OrderType::FOK;
            op.price = pxDist(rng);
            op.qty   = qtyDist(rng);
        }
        ops.push_back(op);
    }
    return ops;
}

std::vector<BenchOp> generateRestingOnly(size_t count, uint64_t seed) {
    std::vector<BenchOp> ops;
    ops.reserve(count);
    std::mt19937_64 rng(seed);
    std::uniform_int_distribution<int>      sideDist(0, 1);
    std::uniform_int_distribution<Price>    bidPx(9500, 9999);
    std::uniform_int_distribution<Price>    askPx(10001, 10500);
    std::uniform_int_distribution<Quantity> qtyDist(1, 100);

    OrderId nextId = 1;
    for (size_t i = 0; i < count; ++i) {
        BenchOp op;
        op.kind  = OpKind::ADD;
        op.id    = nextId++;
        op.side  = sideDist(rng) == 0 ? Side::BUY : Side::SELL;
        op.type  = OrderType::LIMIT;
        op.price = (op.side == Side::BUY) ? bidPx(rng) : askPx(rng);
        op.qty   = qtyDist(rng);
        ops.push_back(op);
    }
    return ops;
}

std::vector<BenchOp> generateCrossingSweeps(size_t count, uint64_t seed) {
    std::vector<BenchOp> ops;
    ops.reserve(count);
    std::mt19937_64 rng(seed);
    std::uniform_int_distribution<int>      sideDist(0, 1);
    std::uniform_int_distribution<Price>    offDist(0, 15);
    std::uniform_int_distribution<Quantity> qtyDist(10, 50);

    OrderId nextId = 1;
    for (size_t i = 0; i < count; ++i) {
        BenchOp op;
        op.kind = OpKind::ADD;
        op.id   = nextId++;
        op.type = OrderType::LIMIT;
        if (i % 5 == 4) {
            op.side  = sideDist(rng) == 0 ? Side::BUY : Side::SELL;
            op.price = (op.side == Side::BUY) ? 10020 : 9980;
            op.qty   = 200;
        } else {
            op.side  = sideDist(rng) == 0 ? Side::BUY : Side::SELL;
            op.price = (op.side == Side::BUY) ? (9999 - offDist(rng))
                                              : (10001 + offDist(rng));
            op.qty   = qtyDist(rng);
        }
        ops.push_back(op);
    }
    return ops;
}

inline void execOp(OrderBook& book, const BenchOp& op) {
    switch (op.kind) {
    case OpKind::ADD:
        book.addOrder(op.id, op.side, op.price, op.qty, op.type);
        break;
    case OpKind::CANCEL:
        book.cancelOrder(op.id);
        break;
    case OpKind::MODIFY:
        book.modifyOrder(op.id, op.price, op.qty);
        break;
    }
}

void runWorkload(const std::string& name,
                 const std::vector<BenchOp>& ops,
                 size_t warmupCount,
                 int trials) {
    using Clock = std::chrono::steady_clock;
    std::vector<double> trialOpsSec;
    trialOpsSec.reserve(static_cast<size_t>(trials));

    LatencyTracker lastHist;
    uint64_t lastAllocs = 0;
    uint64_t lastBytes  = 0;
    const size_t measuredCount = ops.size() - warmupCount;

    for (int t = 0; t < trials; ++t) {
        OrderBook book("BENCH");
        LatencyTracker hist;

        g_trackAllocs.store(false, std::memory_order_relaxed);
        for (size_t i = 0; i < warmupCount; ++i) {
            execOp(book, ops[i]);
        }

        resetAllocStats();
        g_trackAllocs.store(true, std::memory_order_relaxed);
        const auto tStart = Clock::now();

        for (size_t i = warmupCount; i < ops.size(); ++i) {
            const auto s0 = Clock::now();
            execOp(book, ops[i]);
            const auto s1 = Clock::now();
            const uint64_t ns = static_cast<uint64_t>(
                std::chrono::duration_cast<std::chrono::nanoseconds>(s1 - s0).count());
            hist.record(ns);
        }

        const auto tEnd = Clock::now();
        g_trackAllocs.store(false, std::memory_order_relaxed);

        const double elapsedSec =
            std::chrono::duration<double>(tEnd - tStart).count();
        trialOpsSec.push_back(elapsedSec > 0.0
            ? static_cast<double>(measuredCount) / elapsedSec : 0.0);

        if (t == trials - 1) {
            lastHist   = hist;
            lastAllocs = g_allocCount.load(std::memory_order_relaxed);
            lastBytes  = g_allocBytes.load(std::memory_order_relaxed);
        }
    }

    std::sort(trialOpsSec.begin(), trialOpsSec.end());
    const double medianOps = trialOpsSec[trialOpsSec.size() / 2];

    std::cout << "\n=== Workload: " << name
              << " (warmup=" << warmupCount
              << ", measured=" << measuredCount
              << ", trials=" << trials << ") ===\n";
    std::cout << std::fixed << std::setprecision(0)
              << "  Throughput (median) : " << medianOps << " ops/s\n"
              << "  Throughput (min/max): " << trialOpsSec.front()
              << " / " << trialOpsSec.back() << " ops/s\n";
    std::cout << std::fixed << std::setprecision(2)
              << "  Allocs (last trial) : " << lastAllocs
              << " (" << (static_cast<double>(lastAllocs) / measuredCount) << " allocs/op)\n"
              << "  Bytes  (last trial) : " << lastBytes
              << " (" << (static_cast<double>(lastBytes) / measuredCount) << " B/op)\n";
    std::cout << "  Latency (last trial, per-op):\n" << lastHist.report();
}

} // namespace

int main(int argc, char* argv[]) {
    const int trials = (argc >= 2) ? std::max(1, std::atoi(argv[1])) : 5;
    const size_t measuredOps = (argc >= 3)
        ? static_cast<size_t>(std::strtoull(argv[2], nullptr, 10))
        : 200000ULL;
    const size_t warmupOps = std::min<size_t>(20000, measuredOps / 5);
    const size_t totalOps  = warmupOps + measuredOps;

    std::cout << "==========================================\n";
    std::cout << "  LIMIT ORDER BOOK — BASELINE BENCHMARK\n";
    std::cout << "==========================================\n";
    std::cout << "  steady_clock min non-zero tick : "
              << measureSteadyClockTickNs() << " ns\n";
    std::cout << "  Note: per-op latency reflects timer quantization floor.\n";

    const uint64_t seed = 20261223ULL;
    runWorkload("mixed (50% LIMIT, 25% CANCEL, 15% MODIFY, 10% MKT/IOC/FOK)",
                generateMixed(totalOps, seed), warmupOps, trials);
    runWorkload("resting_only (non-crossing LIMIT)",
                generateRestingOnly(totalOps, seed + 1), warmupOps, trials);
    runWorkload("crossing_sweeps (depth + aggressive sweeps)",
                generateCrossingSweeps(totalOps, seed + 2), warmupOps, trials);

    return 0;
}
