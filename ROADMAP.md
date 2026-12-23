# Limit Order Book v2.0 — Roadmap

A correctness-first, cache-conscious, accurately benchmarked single-symbol C++17 Limit Order Book targeting ARM64 macOS (Apple Silicon).

---

## 1. Repository State (Baseline Audit)

- **Branch:** `v2.0`
- **Commit:** `e12cf25aa57981da8ceda5adc99b23f050a69d0b` (branched from `main` at the same commit; origin: `https://github.com/devPiyush08/limit-order-book.git`)
- **Verified files inspected:**
  - `README.md`, `.gitignore`
  - `fixed_orderbook/CMakeLists.txt`, `fixed_orderbook/build.sh`
  - `fixed_orderbook/src/main.cpp`, `fixed_orderbook/tests/test_orderbook.cpp`
  - `fixed_orderbook/include/{Types,PriceLevel,OrderBook,SPSCQueue,MarketDataFeed,Metrics,Engine}.h`
- **Not verified at audit time:** Shell commands (`git status`, directory listing) could not be run from the initial session's working directory; confirm untracked/committed build or archive files locally with `git status --ignored` before Step 1.
- **Confirmed absent:** `fixed_orderbook/main.cpp`, `fixed_orderbook/.gitignore`, `fixed_orderbook/build/CMakeCache.txt`.
- **`.gitignore` gap:** Root `.gitignore` does not ignore `build/`, `orderbook`, `tests/run_tests`, or archive files (`*.zip`, `*.tar.gz`).

---

## 2. Before Applying (Fast-Track)

- **Scope:** (1) `.gitignore` + `README.md` cleanup, (2) `cancelOrder` double-subtraction, (3) `MARKET` unfilled remainder, (4) `FOK` partial fill.
- **Commit discipline:** One failing test + one fix per commit on `v2.0`.
- **Branch/merge rule:** Never merge or push without explicit approval. Bring **ONLY** verified fixes and cleanup to `main` (e.g., cherry-pick), **NOT** `ROADMAP.md` or unfinished `v2.0` work.

---

## 3. Locked Design Decisions

1. **`modifyOrder(id, newPrice, newQty)` semantics:**
   - `newQty` means **our chosen convention (new remaining quantity)** (note: FIX separates `OrderQty` from `LeavesQty`).
   - `newQty == 0`: cancel the order regardless of `newPrice`.
   - Validate `newPrice` bounds **before** cancelling/mutating the existing order; an out-of-range modify leaves the live order untouched.
   - `newPrice == oldPrice && newQty <= oldRemaining`: reduce quantity in place; keep same `OrderId` and FIFO time priority.
   - `newPrice != oldPrice || newQty > oldRemaining`: cancel and re-insert at the tail of `newPrice` (lose FIFO priority); **keep same `OrderId`**. If the valid `newPrice` crosses the opposite book, treat as a new aggressive limit order keeping the same `OrderId` (matches immediately and rests any remainder at the tail of `newPrice`).
2. **Public API:**
   - `spread()` returns `std::optional<Price>` (`std::nullopt` when the book is empty or one-sided).
   - `addOrder()` returns `OrderResult { OrderId id; OrderStatus status; }` so `qty == 0`, out-of-range price, duplicate ID, and pool-full rejections are explicit (`OrderStatus::REJECTED`).
3. **Price grid & capacity:**
   - Configurable via constructor.
   - Defaults: `maxOrders = 1 << 18` (~262k), `numTicks = 65,536` centered around `midPrice` (`1,024 uint64_t` words = 8 KB bitmap per side; level array size is `65,536 * sizeof(PriceLevel)`).
   - Always check `price < minPrice || price > maxPrice` **before** subtracting `minPrice` to avoid signed overflow (UB). Out-of-range prices explicitly return `OrderStatus::REJECTED`.
4. **`OrderId` index:**
   - Start with `std::unordered_map<OrderId, uint32_t>` reserved to `maxOrders`. Note: `.reserve()` only pre-allocates buckets; each insert still allocates a node.
   - A custom flat open-addressing hash map is strictly gated behind profiling after Step 8.
5. **Callback safety:**
   - Re-entrant mutations inside callbacks are forbidden.
   - Enforced in debug builds with `bool inCallback_ { false };` and `assert(!inCallback_);`.

---

## 4. Prioritized Bug List (from Audit)

| Priority | File & Lines | Status | Issue |
|---|---|---|---|
| **Critical** | `fixed_orderbook/include/OrderBook.h:64-74`, `fixed_orderbook/include/PriceLevel.h:27-30` | `unverified (reading only)` | **Double-subtraction unsigned underflow in `cancelOrder`:** `cancelOrder` calls `level.reduceQty(order->remainingQty())` and then `level.removeOrder(e.listIt)`, which subtracts `(*it)->remainingQty()` a second time without an underflow guard. Any cancel on a level with ≥ 2 orders wraps `totalQty` to `~1.84e19`. |
| **Critical** | `fixed_orderbook/include/Engine.h:42-81` | `unverified (reading only)` | **Shutdown deadlock:** `Engine::run()` exits its pop loop when `runSecs` expires *before* calling `feed_.stop()`. If `queue_` is full, the producer spins forever in `while (!queue_.push(ev)) {}` without checking `running_.load()`, deadlocking `thread_.join()`. |
| **Critical** | `fixed_orderbook/include/OrderBook.h:37-51` | `unverified (reading only)` | **`MARKET` unfilled remainder rests:** Sets `price` to `INT64_MAX`/`INT64_MIN` and falls into `insertResting(order)` if not fully filled, poisoning `bestBid()`/`bestAsk()` and causing signed overflow (UB) in `spread()`. |
| **Critical** | `fixed_orderbook/include/OrderBook.h:42-50` | `unverified (reading only)` | **`FOK` partially fills:** Calls `match(order)` before checking whether sufficient crossing liquidity exists, mutating the book instead of being all-or-nothing. |
| **High** | `fixed_orderbook/include/OrderBook.h:80-86` | `unverified (reading only)` | **`modifyOrder` loses FIFO priority on qty reduction:** Always cancels and re-adds with a new `OrderId`. |
| **High** | `fixed_orderbook/include/OrderBook.h:88-90` | `unverified (reading only)` | **`spread()` UB / misleading values:** Returns `0` for empty sides, `-bestBid` or `+bestAsk` on one-sided books, and overflows signed `int64_t` if a `MARKET` order rests. |
| **High** | `fixed_orderbook/include/MarketDataFeed.h:51-52`, `fixed_orderbook/include/Metrics.h:67` | `unverified (reading only)` | **Uninitialized `std::atomic` members:** `running_`, `emitted_`, and `count_` lack default member initializers (`{ false }` / `{ 0 }`). |
| **High** | `fixed_orderbook/include/MarketDataFeed.h:61-97` | `unverified (reading only)` | **`CANCEL`/`MODIFY` never emitted:** `MarketDataFeed::liveIds_` is never populated, so `emit()` only ever generates `NEW_ORDER`. |
| **High** | `fixed_orderbook/include/Engine.h:32-70` | `unverified (reading only)` | **Throughput double-counting:** `ops_.increment()` fires in both `onTrade` and after `processEvent(ev)`. |
| **High** | `fixed_orderbook/include/Engine.h:95-115` | `unverified (reading only)` | **Unbounded `Engine::liveIds_` leak + O(N) erase:** Pushed on every `NEW_ORDER`, never pruned on fills, linearly erased on cancels, and never read anywhere. |
| **High** | `fixed_orderbook/include/MarketDataFeed.h:36-44` | `unverified (reading only)` | **Missing destructor calling `stop()`:** Destroying a running feed invokes `std::terminate()`. |
| **High** | `fixed_orderbook/include/MarketDataFeed.h:65` | `unverified (reading only)` | **Division by zero:** `1000000000ULL / targetOps_` crashes/UB when `--ops 0` is passed (and `main.cpp` uses unchecked `atoi()`). |
| **Medium** | `fixed_orderbook/include/SPSCQueue.h:13-14` | `unverified (reading only)` | **`Capacity == 0` passes `static_assert`:** Must require `Capacity >= 2 && (Capacity & (Capacity - 1)) == 0`. |
| **Medium** | `fixed_orderbook/include/SPSCQueue.h:39-41` | `unverified (reading only)` | **ARM64 false sharing:** `alignas(64)` places `writePos_` and `readPos_` in the same 128-byte Apple Silicon coherency granule. |
| **Medium** | `fixed_orderbook/include/OrderBook.h:194-216` | `unverified (reading only)` | **Callback re-entrancy hazard:** Callbacks run while holding references to `levelIt`, `orderList`, and `passive` (before `orderIndex_.erase`). |
| **Medium** | `fixed_orderbook/include/OrderBook.h:25-52` | `unverified (reading only)` | **Missing `qty == 0` / price validation:** Zero-qty orders silently skip matching/resting, increment `totalOrders_`, and return a valid `OrderId`. |
| **Medium** | `fixed_orderbook/include/Types.h:8-35` | `unverified (reading only)` | **`std::string symbol` on every `Order`/`Trade`** (hot-path copy/allocation) + comment mismatch (`cents × 100` vs `15000 = $150.00`). |
| **Medium** | `fixed_orderbook/include/Metrics.h:11-48` | `unverified (reading only)` | **Hot-path mutex + unbounded `std::vector` + inline sort in `report()`:** Stalls consumer thread and causes periodic allocations/spikes. |
| **Low** | `fixed_orderbook/include/PriceLevel.h:4-39`, `fixed_orderbook/include/OrderBook.h:248`, `fixed_orderbook/src/main.cpp:8-35`, `fixed_orderbook/tests/test_orderbook.cpp` | `unverified (reading only)` | Unused `#include <unordered_map>`, mutable `orders()` breaking encapsulation, `const_cast` in `topLevels`, unused `tick_`, unbounded `mid_` drift, `sleep_until` catch-up bursts, `setvbuf(_IONBF)` globally, `--help` omitting `--display`, and missing direct `#include <sstream>` / `<vector>` in tests. |

---

## 5. Mandatory Invariants Checklist

Checked after every operation by the differential oracle (Step 3 onward):

- **Uncrossed book:** `bestBid < bestAsk` after any matching operation when both sides are non-empty.
- **Level accounting:** For every non-empty level, `level.totalQty == sum(order.remainingQty)` and `level.orderCount == count(nodes)`.
- **Bitmap consistency *(from Step 8)*:** Occupancy bitmap bit `i` is set iff `level[i].orderCount > 0`.
- **Cached best indices *(from Step 8)*:** `bestBidIdx_` / `bestAskIdx_` match the highest / lowest set bitmap bit (or empty sentinel).
- **Pool accounting *(from Step 7)*:** `liveOrderCount + freeListCount == maxOrders` and `orderIndex_.size() == liveOrderCount`.
- **Callback re-entrancy guard *(from Step 2)*:** `inCallback_` is `true` while invoking callbacks and `assert(!inCallback_)` guards every mutating entry point.

---

## 6. Ordered Build Sequence

Every step should be its own small, independently verifiable commit. Nothing advances until tests and sanitizers pass.

**Estimated effort:** ~25–36 hours core (excluding optional Step 9); ~29–42 hours with Step 9.

- [ ] **Step 1 — Hygiene & Safety Net (~1–2 h)**
  - **Goal:** Establish clean build/sanitizer targets and reproducing tests for bugs observable on the **current** public API only.
  - **Files affected:** `.gitignore`, `fixed_orderbook/CMakeLists.txt`, `fixed_orderbook/build.sh`, `fixed_orderbook/tests/test_orderbook.cpp`
  - **Details:** Ignore `build/`, `orderbook`, `tests/run_tests`, `*.zip`, `*.tar.gz`. Add `-Wall -Wextra -Wpedantic`, CMake options `ENABLE_ASAN_UBSAN` and `ENABLE_TSAN`. Fix missing includes in `tests/test_orderbook.cpp`. Add tests compiling against the current API for multi-order level cancel (`totalQty`), `FOK` all-or-nothing, `MARKET` on empty/thin book, partially-crossing `IOC`, and `qty == 0`. Defer tests for `OrderResult`, `std::optional<Price> spread()`, caller-supplied `OrderId`, and new `modifyOrder` semantics to the steps introducing those APIs.
  - **Verification:** Clean configure/build with zero warnings under both standard and ASan/UBSan configs; new bug-reproducing tests clearly fail as expected prior to Step 2.

- [ ] **Step 2 — Tier 1 Correctness & API Fixes (~3–5 h)**
  - **Goal:** Fix all correctness, lifecycle, integer/bounds, and API issues on the existing `std::map` + `std::list` implementation.
  - **Files affected:** `fixed_orderbook/include/{Types,PriceLevel,OrderBook,SPSCQueue,MarketDataFeed,Metrics,Engine}.h`, `fixed_orderbook/src/main.cpp`, `fixed_orderbook/tests/test_orderbook.cpp`
  - **Details:**
    - Remove `std::string symbol` from `Order` and `Trade`; fix `Types.h` tick comment.
    - Fix `cancelOrder` / `PriceLevel::removeOrder` double-subtraction; encapsulate `totalQty` in `PriceLevel` with `size() const` / `const` accessors (remove `const_cast`).
    - Implement `OrderResult { OrderId id; OrderStatus status; }`, `std::optional<Price> spread()`, `qty == 0` rejection, `price < minPrice || price > maxPrice` check before subtracting `minPrice`, `MARKET` cancel-remainder, `FOK` liquidity pre-scan, locked `modifyOrder` semantics (including bounds check before mutate, `newQty == 0` cancel regardless of `newPrice`, crossing-modify matching immediately while keeping `OrderId`), and `inCallback_` debug re-entrancy guard.
    - Explicitly document `OrderResult.status` and callback order for `MARKET`, `IOC`, and `FOK` (`REJECTED`, `CANCELLED`, `PARTIALLY_FILLED`, `FILLED`).
    - Initialize all `std::atomic` members (`{ false }`, `{ 0 }`); require `Capacity >= 2 && (Capacity & (Capacity - 1)) == 0` in `SPSCQueue`.
    - Add `MarketDataFeed::~MarketDataFeed()` calling `stop()`, guard `targetOps == 0` and `mid_` floor, remove unused `tick_`.
    - Fix `Engine` shutdown deadlock, remove `Engine::liveIds_`, fix `ops_` double-counting (count events separately from trades/fills), and add validated CLI parsing + `--display` in `main.cpp` (remove global `_IONBF`).
    - Add unit tests for `OrderResult`, `std::optional<Price> spread()`, and all `modifyOrder` cases.
  - **Verification:** All unit tests pass under Release and ASan/UBSan with zero warnings.

- [ ] **Step 3 — Differential Fuzzing Oracle (~3–4 h)**
  - **Goal:** Prove matching and book-invariant correctness across randomized and adversarial workloads.
  - **Files affected:** `fixed_orderbook/tests/test_differential.cpp` (new), `fixed_orderbook/CMakeLists.txt`
  - **Details:** Build a simple `ReferenceBook` (`std::map` + `std::list` + brute-force `FOK`). Run seeded random sequences (100k–1M ops) mixing `LIMIT`, `MARKET`, `IOC`, `FOK`, `CANCEL`, `MODIFY`, `qty == 0`, out-of-range prices, unknown IDs, and single-level storms. Assert exact trade sequence equality, `bestBid()`/`bestAsk()`/`spread()`, top-5 L2 snapshots, and all active Mandatory Invariants after every op.
  - **Verification:** Differential fuzzer passes cleanly under ASan/UBSan.

- [ ] **Step 4 — Caller-Supplied `OrderId` Support (~1–2 h)**
  - **Goal:** Support explicit caller-supplied `OrderId`s in `addOrder` for both producer-assigned feed IDs (Step 5) and LOBSTER replay (Step 10).
  - **Files affected:** `fixed_orderbook/include/{Types,OrderBook}.h`, `fixed_orderbook/tests/test_orderbook.cpp`, `fixed_orderbook/tests/test_differential.cpp`
  - **Details:** Define `kInvalidOrderId = 0`; valid IDs are `>= 1`. Reject `id == kInvalidOrderId` or duplicate active `OrderId`s with `OrderStatus::REJECTED`. Keep internal auto-ID helper only if needed by existing tests or migrate callers cleanly. Add unit tests for invalid ID, duplicate ID, and ID reuse after cancel/fill.
  - **Verification:** Unit tests + differential fuzzer pass under ASan/UBSan.

- [ ] **Step 5 — Producer-Assigned IDs, Honest Feed & ARM64 SPSC Tweaks (~2–3 h)**
  - **Goal:** Make the two-thread pipeline emit real `CANCEL`/`MODIFY` traffic, shut down cleanly with full drain, and eliminate Apple Silicon false sharing.
  - **Files affected:** `fixed_orderbook/include/{SPSCQueue,MarketDataFeed,Engine}.h`, `fixed_orderbook/tests/test_spsc.cpp` (new), `fixed_orderbook/CMakeLists.txt`
  - **Details:**
    - Define `kCacheLineSize = 128` on `__APPLE__ && __aarch64__` (`64` otherwise) and align `SPSCQueue` producer/consumer indices accordingly.
    - Add `cachedReadPos_` / `cachedWritePos_` shadow indices to `SPSCQueue`.
    - Use producer-assigned `OrderId`s (bounded ring of recent live IDs in `MarketDataFeed`) so `CANCEL` and `MODIFY` are actually emitted.
    - Add clean `STOP` sentinel / non-deadlocking push loop checking `running_`, and drain remaining queued events before reporting final stats.
  - **Verification:** SPSC stress test + end-to-end `Engine` run pass under **TSan** (TSan only covers executed paths).

- [ ] **Step 6 — Baseline Metrics & Reproducible Benchmarks (Pre-Optimization) (~3–4 h)**
  - **Goal:** Build honest, low-overhead instrumentation and record baseline numbers on the current `std::map` + `std::list` book *before* changing data structures.
  - **Files affected:** `fixed_orderbook/include/Metrics.h`, `fixed_orderbook/bench/bench_orderbook.cpp` (new), `fixed_orderbook/CMakeLists.txt`
  - **Details:**
    - Replace `LatencyTracker`'s mutex + unbounded vector with a pre-allocated fixed-bucket log-linear histogram (O(1) `record()`, zero allocations).
    - Separate `enqueue -> dequeue` (queue wait) from `dequeue -> done` (engine processing).
    - Move all `report()` / printing outside the hot loop.
    - Add a `global operator new` allocation counter inside the bench target (reset after warmup).
    - Measure and print `steady_clock` minimum non-zero tick delta at startup.
  - **Verification:** Record baseline median + IQR across N ≥ 5 trials (single-threaded replay + two-thread pipeline) and baseline hot-loop allocation count.

- [ ] **Step 7 — Order Pool + Intrusive Doubly-Linked `PriceLevel` (~4–5 h)**
  - **Goal:** Eliminate per-order `shared_ptr` and `std::list` node heap allocations and improve cache locality.
  - **Files affected:** `fixed_orderbook/include/{OrderPool,PriceLevel,OrderBook}.h` (new `OrderPool.h`), `fixed_orderbook/tests/test_differential.cpp`
  - **Details:** Pre-allocate `std::vector<OrderNode>` sized to `maxOrders` (`1 << 18` default) using `uint32_t` indices (`kNullIdx = UINT32_MAX`) and an intrusive free list. Replace `std::list` in `PriceLevel` with `headIdx`/`tailIdx` intrusive doubly-linked list. Reject with `OrderStatus::REJECTED` on pool exhaustion. Keep `std::unordered_map<OrderId, uint32_t>` reserved to `maxOrders` (note: `.reserve()` only pre-allocates buckets; inserts still allocate nodes, so zero-allocation claim applies **only to the order pool and price levels** here). Enable pool invariants in the oracle.
  - **Verification:** Unit tests + differential fuzzer pass under ASan/UBSan; re-run Step 6 benchmark and allocation counter to verify improvement and zero allocations from pool/level operations (remaining allocations come from `std::unordered_map` nodes).

- [ ] **Step 8 — Bounded Direct-Indexed Price Array + `uint64_t` Occupancy Bitmap (~4–5 h)**
  - **Goal:** Replace `std::map` tree traversals/node allocations with bounded direct-indexed tick arrays and word-level bitmap scanning.
  - **Files affected:** `fixed_orderbook/include/OrderBook.h`, `fixed_orderbook/tests/test_differential.cpp`
  - **Details:** Configurable `[minPrice, maxPrice]` (`numTicks = 65,536` default centered on `midPrice`; `1,024 uint64_t` words = 8 KB bitmap per side; level array size is `65,536 * sizeof(PriceLevel)`). Always check `price < minPrice || price > maxPrice` before subtracting `minPrice`; out-of-range prices return `OrderStatus::REJECTED`. Use portable wrappers around `__builtin_ctzll` (asks) and `__builtin_clzll` (bids), plus cached `bestBidIdx_`/`bestAskIdx_`. Document honestly that worst-case empty/sparse scan is O(N/64). Enable bitmap and cached-index invariants in the oracle. While `std::unordered_map` remains, zero-allocation claim applies **only to the order pool and price levels**.
  - **Verification:** Unit tests + differential fuzzer (including boundary ticks `minPrice`, `maxPrice`, `minPrice - 1`, `maxPrice + 1`) pass under ASan/UBSan; re-run Step 6 benchmark and record remaining `std::unordered_map` allocations.

- [ ] **Step 9 — *(Optional, Gated Behind Step 8 Profiling)* Flat Open-Addressing `OrderId` Map (~4–6 h)**
  - **Goal:** Replace `std::unordered_map<OrderId, uint32_t>` only if profiling after Step 8 shows it is a meaningful bottleneck.
  - **Files affected:** `fixed_orderbook/include/FlatIdMap.h` (new, if justified), `fixed_orderbook/include/OrderBook.h`, `fixed_orderbook/tests/test_flat_map.cpp` (new)
  - **Details:** Power-of-2 linear-probing table with SplitMix64/Fibonacci hash (avoiding sequential-ID clustering) and backward-shift deletion (avoiding tombstone accumulation under cancel-heavy flow). Only once this step removes `std::unordered_map` node allocations can we claim true **zero hot-loop allocations**.
  - **Verification:** Dedicated map stress test + differential fuzzer under ASan/UBSan; before/after benchmark delta and `0` hot-loop `operator new` calls.

- [ ] **Step 10 — Standalone LOBSTER Sample CSV Replay (~4–6 h)**
  - **Goal:** Validate real-market message replay parity (L1 then L5) without polluting core engine headers with CSV parsing.
  - **Files affected:** `fixed_orderbook/tools/lobster_replay.cpp` (new), `fixed_orderbook/CMakeLists.txt`
  - **Details:** Parse a public NASDAQ LOBSTER `message.csv` + `orderbook.csv` sample using a dedicated **non-matching replay mode** that applies recorded adds, cancels, executions, and deletes directly without re-matching them (avoiding divergence from hidden orders / queue differences). Handle pre-existing resting orders / unknown Order IDs at window start transparently and log `unknown_id_cancels` and `unknown_id_executes` alongside L1 and L5 parity mismatch counts.
  - **Verification:** Reproducible parity report on the sample dataset showing L1 and L5 match rates and exact unknown-ID statistics.

---

## 7. Deliberately Out of Scope

- Networking / UDP / multicast feeds
- Raw binary ITCH parsing (separate project)
- SIMD intrinsics
- Multi-symbol threading / sharding
- ML / AI strategies
- Custom slab allocators / kernel bypass / mmap I/O
- Inline assembly timers (e.g., direct `cntvct_el0`)
- External benchmarking or heavy third-party library dependencies

---

## 8. ARM64 macOS Benchmarking Rules

- **Timer resolution:** Use portable `std::chrono::steady_clock`. Measure and print the machine's minimum non-zero tick delta at the start of every benchmark run (Apple Silicon hardware counters tick at coarser intervals than 1 ns).
- **Both throughput and latency:** Report batched throughput (total events ÷ wall time after warmup) *and* per-event tail latency percentiles (explicitly noting timer quantization floor).
- **Split latency histograms:** Never lump queue wait into engine time. Record `enqueue -> dequeue` and `dequeue -> done` in separate fixed-bucket histograms.
- **Avoid coordinated omission:** For paced producer benchmarks, stamp intended scheduled send time separately from actual enqueue time when reporting fixed-rate latency.
- **Allocation counting:** Track `global operator new` calls in the benchmark target, reset after warmup. While `std::unordered_map` remains (Steps 7–8), report zero allocations **only for the order pool and price levels**; assert `0` total hot-loop allocations only after Step 9 replaces `std::unordered_map`.
- **No CPU pinning:** macOS has no `sched_setaffinity` equivalent; document this limitation explicitly.
- **Reproducibility:** Build Release (`-O3 -march=native -DNDEBUG`), close heavy background apps, run plugged in, fix RNG seed and event mix, and run **N ≥ 5 repeated trials** reporting median and IQR/range (never a single best run).
