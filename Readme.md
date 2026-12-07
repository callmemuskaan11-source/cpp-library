# LowLat: Low-Latency C++ Infrastructure Library

A small, header-first C++17/20 library of building blocks used in latency-sensitive systems (trading engines, audio, game loops, telemetry pipelines).

**Components**

| Component | Purpose |
|---|---|
| `SpscRingBuffer<T, N>` | Lock-free single-producer / single-consumer queue |
| `MemoryPool<T, N>` | Fixed-size block allocator, O(1) alloc/free, no heap calls on the hot path |
| `Timer` / `ScopedTimer` | High-resolution timestamps (`steady_clock` + optional `rdtsc`) |
| `LatencyHistogram` | Log-linear histogram with percentile queries (p50 / p99 / p99.9) |
| `AsyncLogger` | Hot-path logging that hands messages to a background writer thread |

**Concepts explored:** atomic acquire/release semantics, cache-line padding (false-sharing avoidance), memory reuse, and benchmark-driven design.

**Tooling:** CMake, GoogleTest, Google Benchmark (optional), ASan / UBSan / TSan.

---

## Project Layout

```
lowlat/
├── CMakeLists.txt
├── README.md
├── include/lowlat/
│   ├── common.hpp            # cache-line size, helpers, macros
│   ├── timer.hpp
│   ├── latency_histogram.hpp
│   ├── spsc_ring_buffer.hpp
│   ├── memory_pool.hpp
│   └── async_logger.hpp
├── src/                      # only if something is non-header (e.g. logger.cpp)
├── tests/
│   ├── CMakeLists.txt
│   ├── test_timer.cpp
│   ├── test_histogram.cpp
│   ├── test_spsc.cpp
│   ├── test_pool.cpp
│   └── test_logger.cpp
├── benchmarks/
│   ├── CMakeLists.txt
│   ├── bench_spsc.cpp
│   ├── bench_pool.cpp
│   └── bench_logger.cpp
├── examples/
│   └── demo.cpp
└── docs/
    └── design_notes.md       # write your findings here as you go
```

---

## Build & Test

```bash
# Release build + tests
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j
ctest --test-dir build --output-on-failure

# Sanitizer builds (run these separately, never combine ASan and TSan)
cmake -S . -B build-asan -DCMAKE_BUILD_TYPE=Debug -DLOWLAT_SANITIZE=address,undefined
cmake -S . -B build-tsan -DCMAKE_BUILD_TYPE=Debug -DLOWLAT_SANITIZE=thread

# Benchmarks
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release -DLOWLAT_BUILD_BENCHMARKS=ON
./build/benchmarks/bench_spsc
```

---

## Development Stages

Work through the stages in order. Each one builds on the last, and each ends with a clear **Done when** checklist.

### Stage 0: Project Skeleton & Tooling

**Goal:** A buildable empty project with testing and sanitizers wired up *before* any real code.

- Create the directory layout above.
- Top-level `CMakeLists.txt`:
  - `add_library(lowlat INTERFACE)` with `target_include_directories`.
  - Require C++17 (or C++20), enable `-Wall -Wextra -Wpedantic -Werror`.
  - Add a `LOWLAT_SANITIZE` cache option that appends `-fsanitize=...` to compile and link flags.
  - Fetch GoogleTest with `FetchContent`; call `enable_testing()`.
- Add `common.hpp` with:
  ```cpp
  inline constexpr std::size_t kCacheLine = 64; // or std::hardware_destructive_interference_size
  ```
- Add one trivial passing test to prove the pipeline works.

**Done when:** `cmake --build` + `ctest` pass, and the sanitizer builds configure and run.

---

### Stage 1: High-Resolution Timer

**Goal:** Cheap, monotonic timestamps. Everything after this stage (histogram, benchmarks, logger) depends on it.

**Implement**
- `Timer::now_ns()` using `std::chrono::steady_clock`.
- `ScopedTimer`: RAII object that records elapsed time into a callback or histogram on destruction.
- *(Optional, advanced)* `rdtsc`-based timer (`__rdtsc()` / `_mm_lfence`) with calibration against `steady_clock` to convert cycles to nanoseconds.

**Test**
- Monotonicity: successive calls never go backwards.
- Sleep 10 ms, assert elapsed is within a tolerance.
- `ScopedTimer` fires exactly once.

**Learn:** the cost of a clock read, why `steady_clock` and not `system_clock`, and the pitfalls of `rdtsc` (invariant TSC, core migration, out-of-order execution).

**Done when:** you can measure the overhead of a timer call itself (call it 1M times, report ns/call).

---

### Stage 2: Latency Histogram

**Goal:** Record millions of latency samples with fixed memory and no allocation on the record path.

**Implement**
- Log-linear bucketing (the idea behind HdrHistogram): linear sub-buckets within each power-of-two range, giving bounded relative error.
- `record(uint64_t value_ns)`: branch-light, O(1), no allocation.
- `percentile(double p)`, `min()`, `max()`, `mean()`, `count()`.
- `merge(const LatencyHistogram&)` and `reset()`.
- `print_summary()` that outputs p50 / p90 / p99 / p99.9 / max.

**Test**
- Known distributions (e.g. values 1..1000, check p50 ≈ 500 within the error bound).
- Values at bucket boundaries; zero and very large values (clamp or saturate, and document which).
- Merge equals recording everything into one histogram.

**Done when:** percentile error is within your documented bound (e.g. < 1%) and `record()` is allocation-free (verify with a counting `operator new` in a test).

---

### Stage 3: SPSC Ring Buffer

**Goal:** The centerpiece. A correct, fast lock-free queue.

**Design**
- Capacity is a power of two, so indexing uses `& (N - 1)` instead of `%`.
- Two atomic indices: `head_` (written by the consumer) and `tail_` (written by the producer).
- Each index lives on its own cache line via `alignas(kCacheLine)` to avoid false sharing.
- Memory ordering:
  - Producer: load `head_` with `acquire` (or use a cached copy), write the element, then store `tail_` with `release`.
  - Consumer: load `tail_` with `acquire`, read the element, then store `head_` with `release`.
  - Each side reads its *own* index with `relaxed`.
- Use monotonically increasing indices (don't wrap them manually); full is `tail - head == N`, empty is `tail == head`.

**API**
```cpp
template <typename T, std::size_t N>
class SpscRingBuffer {
public:
    bool try_push(const T&);
    bool try_push(T&&);
    bool try_pop(T& out);
    std::size_t size_approx() const;
    bool empty() const;
};
```

**Iterations (do these as separate commits so you can benchmark each)**
1. **v1:** Correct baseline, no padding, always reading the other side's atomic.
2. **v2:** Add cache-line padding between `head_` and `tail_`.
3. **v3:** Add cached copies of the remote index (`cached_head_`, `cached_tail_`) so the producer/consumer only touch the shared atomic when the cache says full/empty.

**Test**
- Single-thread: push/pop order, full and empty behavior, wraparound.
- Two-thread stress: producer pushes 0..10M, consumer verifies strict ordering and no loss.
- Non-trivial `T` (e.g. `std::string`, move-only type) to check construction/destruction correctness.
- **Run under TSan.** A passing TSan run is your proof that the acquire/release pairing is right.

**Done when:** the stress test passes under ASan, UBSan, and TSan, and you've recorded throughput + latency for v1, v2, and v3.

---

### Stage 4: Memory Pool Allocator

**Goal:** Remove `malloc`/`new` from the hot path.

**Design**
- Pre-allocate one contiguous aligned block of `N` slots for `T`.
- Maintain an intrusive free list: each free slot stores the index/pointer of the next free slot inside its own storage.
- `allocate()` pops the free list head; `deallocate(ptr)` pushes it back. Both are O(1).

**API**
```cpp
template <typename T, std::size_t N>
class MemoryPool {
public:
    template <typename... Args> T* create(Args&&...);  // placement new
    void destroy(T*);                                   // dtor + return slot
    std::size_t available() const;
};
```

**Notes**
- Start single-threaded; document that it is not thread-safe.
- Stretch goal: a per-thread pool, or pairing with the SPSC buffer so one thread allocates and another frees (e.g. return freed slots via a second SPSC queue).
- Ensure correct alignment with `alignas(T)` storage.
- Debug mode: detect double free and out-of-pool pointers.

**Test**
- Exhaustion returns `nullptr` (or throws, and document which).
- Allocate everything, free everything, allocate again; the same addresses are reused.
- Constructors and destructors run exactly once (use a counting type).
- ASan: no leaks, no use-after-free.

**Done when:** a benchmark shows pool alloc/free beating `new`/`delete` and you can explain why (no lock, no system allocator, better locality).

---

### Stage 5: Asynchronous Logger

**Goal:** A logging call that costs tens of nanoseconds on the hot thread, with formatting and I/O on a background thread.

**Design**
- Each producing thread owns an SPSC ring buffer (`thread_local`), with a registry so the consumer can find all of them.
- Hot path: capture a timestamp (Stage 1), a log level, a format string pointer, and the arguments into a fixed-size message struct, then `try_push`.
- Background thread: loop over all buffers, pop messages, format, and write to file or stdout in batches.
- Decide on a full-queue policy and document it: **drop** (and count drops) or **spin/block**.
- Clean shutdown: flush remaining messages, then join the thread (`stop()` + destructor).

**API sketch**
```cpp
AsyncLogger log("app.log");
LOG_INFO(log, "order {} filled at {}", id, price);
```

**Test**
- All messages arrive in order (per thread).
- Drop counter is correct under overload.
- Shutdown flushes everything; no data races (TSan).
- Multiple producer threads, each with its own buffer.

**Done when:** hot-path logging latency is measured with your own histogram (Stage 2) and compared against a naive `std::mutex` + `fprintf` logger.

---

### Stage 6: Benchmarks & Analysis

**Goal:** Turn "I think it's faster" into numbers.

**Benchmarks**
- SPSC: throughput (ops/sec) and round-trip latency, comparing v1 / v2 / v3 and a `std::mutex` + `std::queue` baseline.
- Pool: `MemoryPool` vs `new`/`delete` vs `std::allocator`.
- Logger: hot-path latency distribution vs a synchronous logger.
- Timer: `steady_clock` vs `rdtsc` overhead.

**Methodology**
- Release build (`-O2` or `-O3`), pin threads to cores (`pthread_setaffinity_np` / `taskset`), disable turbo and frequency scaling if possible.
- Warm up before measuring; run multiple iterations and report median and tail percentiles, not just the mean.
- Record CPU model, compiler version, and flags with every result.

**Results template** (fill in with your own measurements)

| Benchmark | Baseline | Optimized | Speedup |
|---|---|---|---|
| SPSC throughput (Mops/s) | | | |
| SPSC p99 latency (ns) | | | |
| Pool alloc+free (ns/op) | | | |
| Logger hot path p99 (ns) | | | |

**Done when:** `docs/design_notes.md` explains *why* each optimization helped (or didn't), backed by your numbers.

---

### Stage 7: Hardening, Docs & Polish

- Run the full suite under ASan, UBSan, and TSan; fix everything.
- Add `clang-tidy` and/or `-fanalyzer` pass if available.
- Add GitHub Actions CI: build matrix (GCC + Clang) × (Release, ASan+UBSan, TSan).
- Write `examples/demo.cpp` showing all components working together (e.g. a producer thread pushing messages through the ring buffer, using pool-allocated objects, timed with the histogram, logged asynchronously).
- Finalize this README with real benchmark results and a short "Lessons Learned" section.

**Done when:** a fresh clone builds, tests, and benchmarks with the commands in this README, and CI is green.

---

## Suggested Timeline

| Stage | Focus | Estimated time |
|---|---|---|
| 0 | Skeleton, CMake, GoogleTest, sanitizers | 0.5 day |
| 1 | Timer | 0.5 day |
| 2 | Latency histogram | 1 day |
| 3 | SPSC ring buffer (3 iterations) | 2–3 days |
| 4 | Memory pool | 1–2 days |
| 5 | Async logger | 2 days |
| 6 | Benchmarks & analysis | 1–2 days |
| 7 | Hardening, CI, docs | 1 day |

---

## Key Concepts Cheat Sheet

- **Acquire/release:** the producer's `release` store of `tail_` makes the element write visible to a consumer that `acquire`-loads `tail_`. This pairing is what makes the queue correct without locks.
- **False sharing:** two variables on the same cache line, written by different cores, cause the line to bounce between caches. Pad or align them to separate lines.
- **Cached indices:** reading the other thread's atomic forces a cache-line transfer. Caching its last-seen value avoids most of those transfers.
- **Memory reuse:** pre-allocating and recycling objects avoids allocator latency spikes and keeps data warm in cache.
- **Tail latency:** averages hide problems; always report p99 / p99.9.

---

## Resources

- *C++ Concurrency in Action* by Anthony Williams (memory model chapters)
- Herb Sutter's "atomic<> Weapons" talks
- Erik Rigtorp's SPSCQueue (a good reference implementation to compare against after you write your own)
- HdrHistogram documentation (for the bucketing idea)
- Ulrich Drepper, *What Every Programmer Should Know About Memory*

---

## License

MIT (or your choice).
