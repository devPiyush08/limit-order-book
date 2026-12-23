# Limit Order Book (C++17)

A single-symbol C++17 Limit Order Book (LOB) and price-time priority (FIFO) matching engine simulator.

## Current Implementation

- **Price levels:** `std::map` (descending bids, ascending asks) mapping tick price to a `PriceLevel` holding a `std::list<std::shared_ptr<Order>>`.
- **Order lookup:** `std::unordered_map<OrderId, Entry>` storing price-level and list iterators for order cancellation and modification.
- **Order types:** `LIMIT`, `MARKET`, `IOC`, and `FOK`.
- **Pipeline:** `MarketDataFeed` producer thread pushes events into a single-producer, single-consumer ring buffer (`SPSCQueue`), consumed by `Engine` on the main thread.
- **Metrics:** `LatencyTracker` (currently `std::mutex`-guarded `std::vector<uint64_t>`) and `ThroughputCounter`.

## Recent Correctness Fixes (`v2.0`)

- Fixed `OrderBook::cancelOrder` double-subtraction of `PriceLevel::totalQty` on cancels where other orders remain at the same price level.
- Fixed `OrderType::MARKET` orders so unfilled remainders are cancelled instead of resting at `INT64_MAX`/`INT64_MIN`.
- Fixed `OrderType::FOK` orders by adding a crossing-liquidity pre-scan so insufficient liquidity cancels cleanly without mutating the book.

## Project Structure

```text
fixed_orderbook/
├── include/
│   ├── Types.h
│   ├── PriceLevel.h
│   ├── OrderBook.h
│   ├── SPSCQueue.h
│   ├── MarketDataFeed.h
│   ├── Metrics.h
│   └── Engine.h
├── src/
│   └── main.cpp
├── tests/
│   └── test_orderbook.cpp
├── CMakeLists.txt
└── build.sh
```

## Build & Test (macOS / Linux)

### Run unit tests

```bash
cd fixed_orderbook
g++ -std=c++17 -O2 -Wall -Iinclude -pthread tests/test_orderbook.cpp -o /tmp/run_tests && /tmp/run_tests
```

### Build and run the engine binary

```bash
cd fixed_orderbook
g++ -std=c++17 -O3 -march=native -Wall -Iinclude -pthread src/main.cpp -o orderbook
./orderbook --help
```

Or use CMake:

```bash
cd fixed_orderbook
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build
```

## Known Limitations & Planned Work

The current implementation is a correctness-focused baseline and is **not** yet benchmarked or zero-allocation:

- `modifyOrder` currently cancels and re-inserts with a new `OrderId`, losing FIFO time priority even on quantity reductions.
- `spread()` returns `0` for empty sides and misleading signed values on one-sided books (planned: `std::optional<Price>`).
- `OrderBook` still performs per-order heap allocations (`std::shared_ptr<Order>`, `std::list`, `std::map`, `std::unordered_map`, and `std::string symbol` copies).
- `LatencyTracker` uses a `std::mutex` and an unbounded `std::vector` sorted inside `report()`.
- `MarketDataFeed` currently emits `NEW_ORDER` events only (its internal `liveIds_` is never populated), and several `std::atomic` members and shutdown/edge-case paths still need cleanup.
- Planned upgrades tracked on `v2.0`: differential fuzzing oracle, caller-supplied `OrderId` support, fixed-bucket latency histograms, pre-allocated order pool with intrusive doubly-linked price levels, bounded direct-indexed price array with occupancy bitmap, and standalone LOBSTER CSV replay.

## License

MIT License
