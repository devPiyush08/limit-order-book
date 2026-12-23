#pragma once
#include <atomic>
#include <array>
#include <cstddef>

#if defined(__APPLE__) && defined(__aarch64__)
constexpr size_t kCacheLineSize = 128;
#else
constexpr size_t kCacheLineSize = 64;
#endif

// ─── SPSCQueue ────────────────────────────────────────────────────────────────
// Single-Producer Single-Consumer lock-free ring buffer.
// Cache-line aligned to prevent false sharing (128B on Apple Silicon ARM64).
// Uses shadow indices so each side only loads the remote atomic when full/empty.
// ─────────────────────────────────────────────────────────────────────────────
template<typename T, size_t Capacity>
class SPSCQueue {
    static_assert(Capacity >= 2 && (Capacity & (Capacity - 1)) == 0,
                  "Capacity must be a power of 2 and >= 2");
public:
    bool push(const T& item) {
        const size_t w = writePos_.load(std::memory_order_relaxed);
        const size_t next = (w + 1) & (Capacity - 1);
        if (next == cachedReadPos_) {
            cachedReadPos_ = readPos_.load(std::memory_order_acquire);
            if (next == cachedReadPos_) return false; // full
        }
        buffer_[w] = item;
        writePos_.store(next, std::memory_order_release);
        return true;
    }

    bool pop(T& item) {
        const size_t r = readPos_.load(std::memory_order_relaxed);
        if (r == cachedWritePos_) {
            cachedWritePos_ = writePos_.load(std::memory_order_acquire);
            if (r == cachedWritePos_) return false; // empty
        }
        item = buffer_[r];
        readPos_.store((r + 1) & (Capacity - 1), std::memory_order_release);
        return true;
    }

    bool empty() const {
        return readPos_.load(std::memory_order_acquire) ==
               writePos_.load(std::memory_order_acquire);
    }

private:
    alignas(kCacheLineSize) std::array<T, Capacity> buffer_{};
    alignas(kCacheLineSize) std::atomic<size_t> writePos_ { 0 };
    alignas(kCacheLineSize) size_t cachedReadPos_         { 0 };
    alignas(kCacheLineSize) std::atomic<size_t> readPos_  { 0 };
    alignas(kCacheLineSize) size_t cachedWritePos_        { 0 };
};
