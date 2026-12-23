#pragma once
#include "Types.h"
#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <limits>
#include <sstream>
#include <string>

// Pre-allocated, zero-allocation, O(1) log-linear latency histogram.
// Covers [0, ~2^63) ns in 1024 buckets (~8 KB, fits in L1 cache).
class LatencyTracker {
public:
    void record(uint64_t latencyNs) {
        const size_t idx = bucketIndex(latencyNs);
        buckets_[idx]++;
        count_++;
        total_ += latencyNs;
        if (latencyNs < min_) min_ = latencyNs;
        if (latencyNs > max_) max_ = latencyNs;
    }

    void reset() {
        buckets_.fill(0);
        count_ = 0;
        total_ = 0;
        min_   = std::numeric_limits<uint64_t>::max();
        max_   = 0;
    }

    uint64_t minNs() const { return count_ == 0 ? 0 : min_; }
    uint64_t maxNs() const { return max_; }
    uint64_t avgNs() const { return count_ == 0 ? 0 : (total_ / count_); }
    uint64_t count() const { return count_; }

    uint64_t percentileNs(double p) const {
        if (count_ == 0) return 0;
        if (p <= 0.0) return min_;
        if (p >= 100.0) return max_;
        uint64_t target = static_cast<uint64_t>((p / 100.0) * static_cast<double>(count_));
        if (target == 0) target = 1;
        uint64_t cum = 0;
        for (size_t i = 0; i < kNumBuckets; ++i) {
            cum += buckets_[i];
            if (cum >= target) {
                uint64_t est = bucketMidpoint(i);
                return std::clamp(est, min_, max_);
            }
        }
        return max_;
    }

    std::string report() const {
        if (count_ == 0) return "No samples\n";

        std::ostringstream oss;
        oss << "  Samples : " << count_               << "\n"
            << "  Min     : " << minNs()              << " ns\n"
            << "  Avg     : " << avgNs()              << " ns\n"
            << "  P50     : " << percentileNs(50.0)   << " ns\n"
            << "  P90     : " << percentileNs(90.0)   << " ns\n"
            << "  P99     : " << percentileNs(99.0)   << " ns\n"
            << "  P99.9   : " << percentileNs(99.9)   << " ns\n"
            << "  Max     : " << maxNs()              << " ns\n";
        return oss.str();
    }

private:
    static constexpr size_t kNumBuckets = 1024;

    std::array<uint64_t, kNumBuckets> buckets_{};
    uint64_t count_ { 0 };
    uint64_t total_ { 0 };
    uint64_t min_   { std::numeric_limits<uint64_t>::max() };
    uint64_t max_   { 0 };

    static size_t bucketIndex(uint64_t v) {
        if (v < 16) return static_cast<size_t>(v);
        const int msb = 63 - __builtin_clzll(v); // msb in [4, 63]
        const size_t sub = static_cast<size_t>((v >> (msb - 4)) & 0xFULL);
        const size_t idx = static_cast<size_t>(msb - 3) * 16 + sub;
        return idx < kNumBuckets ? idx : (kNumBuckets - 1);
    }

    static uint64_t bucketMidpoint(size_t idx) {
        if (idx < 16) return static_cast<uint64_t>(idx);
        const int group = static_cast<int>(idx / 16);
        const uint64_t sub = static_cast<uint64_t>(idx % 16);
        const int msb = group + 3; // [4, 66]
        if (msb >= 63) return std::numeric_limits<uint64_t>::max() / 2;
        const uint64_t base = (1ULL << msb) + (sub << (msb - 4));
        const uint64_t halfStep = 1ULL << (msb - 5 > 0 ? msb - 5 : 0);
        return base + halfStep;
    }
};

class ThroughputCounter {
public:
    void increment(uint64_t n = 1) { count_.fetch_add(n, std::memory_order_relaxed); }
    uint64_t value() const { return count_.load(std::memory_order_relaxed); }
    void     reset()       { count_.store(0, std::memory_order_relaxed); }
private:
    std::atomic<uint64_t> count_ { 0 };
};
