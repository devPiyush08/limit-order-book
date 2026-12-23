# Limit Order Book Engine (C++17)

A single-symbol C++17 Limit Order Book (LOB) and price-time priority (FIFO) matching engine built for correctness, cache locality, and zero hot-path heap allocations on Apple Silicon (ARM64 macOS).

---

## Architecture Highlights

- **Pre-allocated `OrderPool` slab allocator (`include/OrderPool.h`):** Contiguous `std::vector<OrderNode>` (default `1 << 18` = 262,144 slots) addressed by `uint32_t` indices (`kNullIdx = UINT32_MAX`) with an intrusive singly-linked free list — no raw pointers, no per-order `std::shared_ptr`, and no hot-path heap allocations.
- **Intrusive doubly-linked `PriceLevel` queues (`include/PriceLevel.h`):** Replaces `std::list<std::shared_ptr<Order>>` with `head` / `tail` pool indices and cached `totalQty` / `orderCount` for O(1) append, erase, and front lookup.
- **Flat 65,536-tick price-level array + occupancy bitmap (`include/OrderBook.h`):** Replaces `std::map` with a contiguous tick array (`minPrice = 0`, `numTicks = 65,536` by default) and a `1,024 × uint64_t` (8 KB per side) occupancy bitmap scanned via `__builtin_ctzll` (asks) and `__builtin_clzll` (bids), plus cached `bestIdx`. Out-of-range prices are checked before subtracting `minPrice` and explicitly rejected. Worst-case empty/sparse scan is O(N/64).
- **Open-addressing `FlatOrderMap` (`include/FlatOrderMap.h`):** Replaces `std::unordered_map<OrderId, Entry>` with a pre-allocated power-of-two linear-probing table sized to `nextPow2(2 * maxOrders)` (load factor ≤ 0.5). Uses SplitMix64 mixing, `kInvalidOrderId` (`0`) as the empty sentinel, and backward-shift deletion to avoid tombstone degradation under cancel-heavy flow.
- **Explicit order & API semantics (`include/Types.h`, `include/OrderBook.h`):**
  - `OrderResult { OrderId id; OrderStatus status; }` for explicit status reporting (`NEW`, `PARTIAL`, `FILLED`, `CANCELLED`, `REJECTED`).
  - Caller-supplied `OrderId` (`>= 1`) with `kInvalidOrderId = 0` and duplicate live ID rejection; cancelled/filled IDs may be reused.
  - `modifyOrder(id, newPrice, newQty)` interprets `newQty` as the new remaining quantity: validates bounds before mutating, cancels on `newQty == 0`, reduces in place preserving FIFO on same-price decrease, and re-inserts at tail (matching aggressively if crossing) while keeping the same `OrderId` on price change or quantity increase.
  - `std::optional<Price> spread()` returns `std::nullopt` when the book is empty or one-sided.
  - `MARKET` cancels unfilled remainders (never rests at `INT64_MAX`/`INT64_MIN`); `IOC` cancels unfilled remainders; `FOK` pre-scans crossing liquidity for all-or-nothing execution.
  - `qty == 0` and pool-exhaustion rejections leave book state and counters untouched.
  - RAII `CallbackGuard` (`inCallback_`) rejects re-entrant mutations inside user callbacks and resets cleanly even if a callback throws.
- **Thread-safe pipeline & O(1) metrics (`include/Engine.h`, `include/MarketDataFeed.h`, `include/SPSCQueue.h`, `include/Metrics.h`):**
  - `SPSCQueue` with `Capacity >= 2` power-of-two check, 128-byte cache-line alignment on Apple Silicon ARM64 (`64` otherwise), and shadow read/write indices.
  - `MarketDataFeed` with producer-assigned `OrderId`s, bounded live-ID tracking for `CANCEL`/`MODIFY` emission, initialized atomics, destructor calling `stop()`, and clean shutdown drain in `Engine`.
  - Pre-allocated 1,024-bucket (`~8 KB`) O(1) log-linear `LatencyTracker` histogram (no mutex, no hot-path vector growth or inline sort).

---

## Benchmark Progression

Single-threaded unthrottled replay (`bench/bench_orderbook.cpp`), `-O3 -march=native`, **5 trials × 200,000 measured ops** after **20,000 warmup ops** on MacBook Air (Apple Silicon ARM64).

| Workload | Baseline (`std::map` + `std::list` + `std::unordered_map`) | Step 7 (`OrderPool` + intrusive `PriceLevel`) | Step 8 (flat 65,536-tick array + bitmap) | Step 9 (`FlatOrderMap`) |
|---|---|---|---|---|
| **`mixed`** | 12.28M ops/s (`1.47 allocs/op`, `103.27 B/op`) | 15.85M ops/s (`0.53 allocs/op`) | 16.46M ops/s (`0.34 allocs/op`) | **17.24M ops/s (`0.00 allocs/op`, `0.00 B/op`)** |
| **`resting_only`** | 11.81M ops/s (`3.00 allocs/op`, `214.86 B/op`) | 16.61M ops/s (`1.00 allocs/op`) | 17.93M ops/s (`1.00 allocs/op`) | **17.17M ops/s (`0.00 allocs/op`, `0.00 B/op`)** |
| **`crossing_sweeps`** | 10.94M ops/s (`2.71 allocs/op`, `183.75 B/op`) | 12.93M ops/s (`1.03 allocs/op`) | 12.96M ops/s (`0.68 allocs/op`) | **13.41M ops/s (`0.00 allocs/op`, `0.00 B/op`)** |

> **Measurement note:** `std::chrono::steady_clock` on Apple Silicon has a measured minimum non-zero tick delta of **41 ns** (quantization floor), which limits single-operation latency resolution below that granularity. Batched throughput (`measured_ops / elapsed_wall_time`) is used alongside per-op histogram percentiles. macOS has no `sched_setaffinity` API, so threads are not CPU-pinned.

---

## Verification

- **Unit tests (`tests/test_orderbook.cpp`):** 20/20 passing under `-O2 -Wall -Wextra -Wpedantic` and ASan + UBSan.
- **Differential oracle (`tests/test_differential.cpp`):** 300k+ seeded randomized operations matching an independent `std::vector`-backed reference book across trades, return values, `bestBid()`, `bestAsk()`, `spread()`, counters, and full depth snapshots under `-O2` and ASan + UBSan.
- **ThreadSanitizer (`src/main.cpp`):** 0 data races across 149,890 feed events on the `MarketDataFeed` → `SPSCQueue` → `Engine` pipeline.
- **Allocation tracking (`bench/bench_orderbook.cpp`):** `0.00 allocs/op` (`0.00 B/op`) on the measured hot path across all three workloads after Step 9 (verified via global `operator new` override reset after warmup).

---

## Project Structure

```text
fixed_orderbook/
├── include/
│   ├── Types.h
│   ├── OrderPool.h
│   ├── PriceLevel.h
│   ├── FlatOrderMap.h
│   ├── OrderBook.h
│   ├── SPSCQueue.h
│   ├── MarketDataFeed.h
│   ├── Metrics.h
│   └── Engine.h
├── src/
│   └── main.cpp
├── tests/
│   ├── test_orderbook.cpp
│   └── test_differential.cpp
├── bench/
│   └── bench_orderbook.cpp
├── CMakeLists.txt
└── build.sh
```

---

## Build & Run Commands (macOS / Linux)

### Unit tests (`-O2` and ASan + UBSan)

```zsh
cd fixed_orderbook
g++ -std=c++17 -O2 -Wall -Wextra -Wpedantic -Iinclude -pthread tests/test_orderbook.cpp -o /tmp/run_tests && /tmp/run_tests
g++ -std=c++17 -O1 -g -fno-omit-frame-pointer -fsanitize=address,undefined -Wall -Wextra -Wpedantic -Iinclude -pthread tests/test_orderbook.cpp -o /tmp/run_tests_asan && /tmp/run_tests_asan
```

### Differential fuzzing oracle (`-O2` and ASan + UBSan)

```zsh
cd fixed_orderbook
g++ -std=c++17 -O2 -Wall -Wextra -Wpedantic -Iinclude -pthread tests/test_differential.cpp -o /tmp/test_differential && /tmp/test_differential
g++ -std=c++17 -O1 -g -fno-omit-frame-pointer -fsanitize=address,undefined -Wall -Wextra -Wpedantic -Iinclude -pthread tests/test_differential.cpp -o /tmp/test_differential_asan && /tmp/test_differential_asan
```

### ThreadSanitizer check (`MarketDataFeed` → `SPSCQueue` → `Engine`)

```zsh
cd fixed_orderbook
g++ -std=c++17 -O1 -g -fno-omit-frame-pointer -fsanitize=thread -Wall -Wextra -Wpedantic -Iinclude -pthread src/main.cpp -o /tmp/orderbook_tsan && /tmp/orderbook_tsan --run 2 --display 2
```

### Benchmark (`-O3 -march=native`)

```zsh
cd fixed_orderbook
g++ -std=c++17 -O3 -march=native -Wall -Wextra -Wpedantic -Iinclude -pthread bench/bench_orderbook.cpp -o /tmp/bench_orderbook && /tmp/bench_orderbook
```

### CMake

```zsh
cd fixed_orderbook
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build
```

Optional sanitizer flags: `-DENABLE_ASAN_UBSAN=ON` or `-DENABLE_TSAN=ON` (mutually exclusive).

---

## License

MIT License
