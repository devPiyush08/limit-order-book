# Limit Order Book Engine (C++17)

Built with AI coding tools.

Single-symbol C++17 Limit Order Book (LOB) and FIFO price-time matching engine built for correctness, cache locality, and zero heap allocations in its synthetic benchmarks on Apple Silicon (ARM64 macOS).

## Benchmark Progression

Single-threaded unthrottled replay (`bench/bench_orderbook.cpp`), `-O3 -march=native`, 5 trials × 200k measured ops after 20k warmup ops on Apple Silicon ARM64.

| Workload | Earlier version of this engine | + Order pool | + Price bitmap | + Flat ID map | vs earlier version |
| :--- | :--- | :--- | :--- | :--- | :--- |
| `mixed` | 12.28M ops/s (1.47 allocs, 103.27 B/op) | 15.85M ops/s (0.53 allocs) | 16.46M ops/s (0.34 allocs) | **17.24M ops/s** (0.00 B/op) | **1.40×** |
| `resting_only` | 11.81M ops/s (3.00 allocs, 214.86 B/op) | 16.61M ops/s (1.00 allocs) | 17.93M ops/s (1.00 allocs) | **17.17M ops/s** (0.00 B/op) | **1.45×** |
| `crossing_sweeps` | 10.94M ops/s (2.71 allocs, 183.75 B/op) | 12.93M ops/s (1.03 allocs) | 12.96M ops/s (0.68 allocs) | **13.41M ops/s** (0.00 B/op) | **1.23×** |

> **Hardware & Timing Caveats:** `std::chrono::steady_clock` on Apple Silicon has a ~41 ns quantization floor, so single-op percentiles are paired with batched throughput. macOS lacks `sched_setaffinity`, so threads are not CPU-pinned.
>
> The speedup is relative to an earlier version of this engine. In a separate local test, a leaner std::map reference book was about 16–30% faster on 1M synthetic events; the cause is still under investigation.

## Design Choices & Trade-offs

| Subsystem | Replaced | Current Design | Key Trade-off |
| :--- | :--- | :--- | :--- |
| **Order Storage** (`OrderPool.h`) | `std::shared_ptr` / per-order `new` | Contiguous `OrderNode` slab (default `1 << 18`), `uint32_t` indices, intrusive free list | Fixed capacity; pool exhaustion rejects cleanly without touching state |
| **FIFO Queues** (`PriceLevel.h`) | `std::list` | Intrusive doubly-linked index list + cached `totalQty` / `orderCount` | O(1) append/erase/front; requires strict index discipline |
| **Price Levels** (`OrderBook.h`) | `std::map` | Flat 65,536-tick array + 1,024 × `uint64_t` (8 KB/side) bitmap (`ctzll` / `clzll`) | Bounded price window; O(N/64) worst-case sparse scan |
| **ID Lookup** (`FlatOrderMap.h`) | `std::unordered_map` | Power-of-two open addressing (≤0.5 load), SplitMix64, backward-shift delete | No tombstones under heavy cancels; requires `nextPow2(2 * maxOrders)` |
| **Pipeline** (`SPSCQueue.h`, `Engine.h`) | Earlier SPSC ring (64-byte alignment, no cached indices) | 128-byte ARM64 cache-aligned SPSC ring, shadow indices, `CallbackGuard` | Single-producer/consumer per ring; re-entrant mutations rejected |
| **Telemetry** (`Metrics.h`) | Mutexed vectors / sort | Pre-allocated 1,024-bucket (~8 KB) O(1) log-linear histogram | Fixed bucket resolution; zero hot-path locks |

## Order & API Semantics

- **`OrderResult { id, status }`:** Explicit `NEW`, `PARTIAL`, `FILLED`, `CANCELLED`, `REJECTED`.
- **Order IDs:** Caller-supplied `>= 1` (`0` invalid); duplicate live IDs rejected; terminal IDs reusable.
- **`modifyOrder(id, newPrice, newQty)`:** Validates bounds before mutating; `newQty == 0` cancels; same-price decrease preserves FIFO; price change or size increase re-inserts at tail (matching aggressively if crossing).
- **Order types:** `spread()` returns `std::nullopt` when empty/one-sided; `MARKET` and `IOC` cancel unfilled remainders (no `INT64_MAX`/`MIN` resting); `FOK` pre-scans crossing liquidity.
- **Safety:** Zero-qty and pool-full rejections leave book state and counters unchanged; RAII `CallbackGuard` blocks re-entrancy even on exceptions.

## Verification

- **Unit tests** (`tests/test_orderbook.cpp`): 20/20 passing (`-O2`, ASan + UBSan).
- **Differential oracle** (`tests/test_differential.cpp`): 150k ops per run (3 seeds × 50k) matched against a `std::vector` reference book (trades, BBO, spread, counters, depth snapshots).
- **Concurrency** (`src/main.cpp`): No races reported in short pipeline runs on `MarketDataFeed → SPSCQueue → Engine`.
- **Allocations** (`bench/bench_orderbook.cpp`): `0.00 allocs/op` (`0.00 B/op`) post-warmup via global `operator new` counter.

## Layout

```text
fixed_orderbook/
├── include/   # Types, OrderPool, PriceLevel, FlatOrderMap, OrderBook, SPSCQueue, MarketDataFeed, Metrics, Engine
├── src/       # main.cpp
├── tests/     # test_orderbook.cpp, test_differential.cpp
├── bench/     # bench_orderbook.cpp
├── CMakeLists.txt
└── build.sh
```
## Build & Run

Run all commands from the `fixed_orderbook/` directory.

```bash
cd fixed_orderbook

# Unit tests (-O2)
g++ -std=c++17 -O2 -Wall -Wextra -Wpedantic -Iinclude -pthread tests/test_orderbook.cpp -o /tmp/run_tests && /tmp/run_tests

# Unit tests (ASan + UBSan)
g++ -std=c++17 -O1 -g -fno-omit-frame-pointer -fsanitize=address,undefined -Wall -Wextra -Wpedantic -Iinclude -pthread tests/test_orderbook.cpp -o /tmp/run_tests_asan && /tmp/run_tests_asan

# Differential fuzzing
g++ -std=c++17 -O2 -Wall -Wextra -Wpedantic -Iinclude -pthread tests/test_differential.cpp -o /tmp/test_differential && /tmp/test_differential

# ThreadSanitizer pipeline check
g++ -std=c++17 -O1 -g -fno-omit-frame-pointer -fsanitize=thread -Wall -Wextra -Wpedantic -Iinclude -pthread src/main.cpp -o /tmp/orderbook_tsan && /tmp/orderbook_tsan --run 2 --display 2

# Benchmark
g++ -std=c++17 -O3 -march=native -Wall -Wextra -Wpedantic -Iinclude -pthread bench/bench_orderbook.cpp -o /tmp/bench_orderbook && /tmp/bench_orderbook

# CMake build
# Optional, use one at a time: -DENABLE_ASAN_UBSAN=ON or -DENABLE_TSAN=ON
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release && cmake --build build
```
