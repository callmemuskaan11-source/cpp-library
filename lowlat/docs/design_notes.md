# Stage 0 — Project skeleton and tooling

The project contains every path listed in the README layout, plus the Stage 0
tests `tests/test_smoke.cpp` and `tests/test_common.cpp`. CMake defines a
header-only `lowlat` interface target with public headers under `include/`,
requires C++17, and disables compiler extensions by default for project targets.
Both test sources compile with `-Wall -Wextra -Wpedantic -Werror` under GCC.

FetchContent pins GoogleTest to v1.15.2. The `lowlat_tests` executable links
`lowlat` and `GTest::gtest_main`, and CTest discovers both cases through
`gtest_discover_tests()`. The smoke test checks simple addition.
`common.hpp` defines the 64-byte cache-line assumption, which the common test
checks at runtime and verifies is a nonzero power of two at compile time.

## Verification environment

- Ubuntu 24.04.5 LTS (Noble Numbat), x86_64, under WSL2.
- Linux kernel `6.18.58.1-microsoft-standard-WSL2`.
- GCC/G++ 13.3.0 (Ubuntu package `13.3.0-6ubuntu2~24.04.1`) and CMake 3.28.3.
- No Clang or newer GCC was found in the executable path or installed Ubuntu packages.
- `kernel.randomize_va_space = 2`. Reading `vm.mmap_rnd_bits` returned
  `sysctl: permission denied on key 'vm.mmap_rnd_bits'` even outside the sandbox.

## Build and test results

`LOWLAT_SANITIZE` accepts an empty string, `address`, `undefined`,
`address,undefined`, or `thread`. The interface target propagates
`-fsanitize=<mode>` to compilation and linking. Enabled modes also compile
with `-fno-omit-frame-pointer`. UBSan modes compile with
`-fno-sanitize-recover=undefined`. An explicit `address,thread` configure
attempt failed with the expected unsupported-value diagnostic.

| Build | Compile and link | CTest |
|---|---|---|
| Release, sanitizers disabled | Passed. No sanitizer flags in test commands. | 2/2 passed. |
| Debug, ASan+UBSan | Passed. Combined sanitizer flag confirmed at compile and link time. | 2/2 passed outside the sandbox with leak checking enabled. The earlier sandbox run hit a LeakSanitizer fatal error with a ptrace hint. |
| Debug, GCC TSan on WSL2 (original Stage 0 run) | Passed. Thread sanitizer flag confirmed at compile and link time. | Runtime initialization failed before discovery could finish. |
| Debug, Clang TSan on GitHub Actions (Stage 3 follow-up) | PASS. Standalone runtime smoke test, instrumented build, and link succeeded. | 129/129 passed. See [Stage 3 verification](#threadsanitizer-verification). |

Both passing runs executed `SmokeTest.Addition` and
`CommonTest.CacheLineSizeIs64Bytes`.

## TSan runtime diagnosis

A standalone `int main() { return 0; }` compiled with GCC and
`-std=c++17 -g -fsanitize=thread -fno-omit-frame-pointer` failed outside the
sandbox with `FATAL: ThreadSanitizer: unexpected memory mapping 0x5eeda50e5000-0x5eeda50e6000`
and exited with code 66. The LowLat retry failed during discovery with
`FATAL: ThreadSanitizer: unexpected memory mapping 0x60d11b4da000-0x60d11b4e3000`.
The test executable returned 66 and CTest returned 8.

The standalone reproduction showed that GCC's TSan runtime rejected the
WSL2 process memory layout independently of LowLat and GoogleTest. The
specific host setting behind that layout remains unconfirmed. This remains
a local GCC/WSL2 limitation. The hosted Clang verification passed without
changing local OS or security settings.

# Stage 1 — High-resolution timer

## Clock and scope timing

`Timer::now_ns()` is a header-only, `noexcept` C++17 function. It reads
`std::chrono::steady_clock`, converts the duration since its unspecified epoch
to nanoseconds, and returns a `std::uint64_t`. A steady clock provides
nondecreasing readings for elapsed-time measurement. Wall-clock adjustments can
move `system_clock` readings, which makes that clock unsuitable for this use.

The timestamp unit is one nanosecond. Resolution is the smallest change the
clock can distinguish. Accuracy is how closely a measured interval matches the
actual elapsed time. Expressing timestamps in nanoseconds guarantees neither
nanosecond resolution nor nanosecond accuracy.

`ScopedTimer` stores its callback by value and records its start timestamp
after callback construction. Its destructor calculates elapsed nanoseconds and
invokes the callback once. RAII gives the same behavior on normal scope exit,
early return, and exception-driven stack unwinding. The callback's concrete
type is retained through a template, which supports move-only callables and
avoids the type erasure and possible storage allocation of `std::function`.
The timer itself performs no explicit heap allocation.

Construction is conditionally `noexcept` and callback construction can fail
before timing starts. The destructor is `noexcept`, and a compile-time check
requires a nonthrowing callback invocation with the elapsed nanoseconds.
Callers must supply a valid callable, keep any referenced objects alive through
invocation, and ensure destruction of callback state does not throw. Copy and
move operations are disabled so one object owns the scope-exit action, without
needing to transfer or disarm it.

## Standalone benchmark

The benchmark warms up with 100,000 calls, then measures 20 batches of
1,000,000 calls each using two boundary timestamps per batch. A GCC/Clang
compiler barrier consumes each timestamp. It emits no hardware fence, but its
register operand and memory clobber can affect generated code. A separate loop
records 1,000,000 consecutive timestamp differences using preallocated storage.
Sorting, percentile calculation, and output occur after measurement.

The recorded run used an Intel Core i7-5600U @ 2.60 GHz on Ubuntu 24.04.5 LTS
under WSL2, with GCC 13.3.0. It used Release flags
`-O3 -DNDEBUG -Wall -Wextra -Wpedantic -Werror`, with sanitizers disabled.
The process was pinned to logical CPU 2 with `taskset -c 2`.

| Metric | Observed value |
|---|---:|
| Minimum batch average | 23.658 ns/call |
| Median batch average | 38.037 ns/call |
| Mean batch average | 48.726 ns/call |
| Maximum batch average | 102.703 ns/call |
| Consecutive-read p50 | 0 ns |
| Consecutive-read p99 | 105 ns |
| Consecutive-read p99.9 | 313 ns |

A batch average divides the bracketed duration by the number of calls.
It includes loop control, compiler-barrier effects, and amortized boundary
measurement overhead. The nearest-rank percentiles describe individual gaps
between consecutive timestamps and include the loop's subtraction and sample
store between reads. A zero gap means that two reads reported the same value at
the clock's effective resolution. Execution can still take time within that
interval. Neither method isolates the cost of a single clock call from the
measurement code.

CPU affinity limits migration inside the guest. WSL2 virtualization and host
or guest scheduling can still affect the measurements. The observed variation
does not establish a specific cause.

## Final verification

Release and Debug ASan+UBSan both built and passed all nine tests. The
ASan+UBSan run was outside the sandbox with leak checking enabled. Both test
targets retained `-Wall -Wextra -Wpedantic -Werror`. With
`LOWLAT_BUILD_BENCHMARKS=OFF`, the generated target list omitted `bench_timer`.
With it enabled, `bench_timer` compiled with `-O3 -DNDEBUG` and strict warnings,
and compiled and linked without sanitizer flags.

The optional `rdtsc` implementation is deferred. TSan execution remains
blocked by the WSL2 runtime startup error `FATAL: ThreadSanitizer: unexpected memory mapping`
documented in Stage 0. Stage 1 has no passing TSan result.

# Stage 2 — Latency histogram

## Bucket layout and storage

`LatencyHistogram` summarizes nanosecond samples over the full `uint64_t`
range using fixed storage. Values 0 through 255 each have an exact bucket.
Each of the 56 power-of-two intervals starting at `2^e`, for `e = 8..63`,
has 128 equal-width sub-buckets. For a grouped value `v`, let
`e = floor(log2(v))` and `s = e - 7`. The bucket width is `2^s` and its
index is `256 + (e - 8) * 128 + ((v >> s) & 127)`. The highest set bit is
found in six fixed binary-search steps.

| Sample | Bucket index | Inclusive bounds |
|---|---:|---|
| 0 | 0 | 0–0 |
| 255 | 255 | 255–255 |
| 256 | `256 + 0 + 0 = 256` | 256–257 |
| 515 | `256 + 128 + 0 = 384` | 512–515 |
| 516 | `256 + 128 + 1 = 385` | 516–519 |
| `UINT64_MAX` | `256 + 55 * 128 + 127 = 7423` | `0xff00000000000000`–`UINT64_MAX` |

The 7,424 counters use 59,392 bytes. Five aggregate words add 40 bytes,
for a measured `sizeof(LatencyHistogram)` of 59,432 bytes on this platform.
The full footprint is paid per instance and stays fixed as samples accumulate.

## Statistical aggregation, merge, and reset

Each accepted `record()` updates one bucket, the count, the exact extrema,
and the exact sum of original samples. The sum uses two unsigned words and
represents `high * 2^64 + low`. A low word smaller after addition signals a
carry into the high word. Even the largest allowed count of maximum-valued
samples fits in those two words. `mean()` converts the sum and count to
floating point only when queried. The division uses `long double` and the
result is returned as `double`, so rounding and platform precision apply.
Empty statistical queries return zero.

At `UINT64_MAX` samples, recording discards further samples without changing
any state. Merge tests used repeated self-merging to reach that limit and
verified rejection of further records and overflowing merges.

`merge()` adds corresponding buckets and combines the exact extrema, count,
and sum. It checks the source count against `UINT64_MAX - destination.count()`
before writing any state. Overflow silently rejects the entire merge under
the current `void` API. Self-merge doubles the counts and sum while preserving
extrema. Both result words are computed before either is written so aliasing
cannot change an input word halfway through the calculation. `reset()` clears
the array and restores the aggregate initial values so storage can be reused.

The histogram is single-threaded. Callers must synchronize access involving
writes. During merge, callers must prevent concurrent access to the
destination and concurrent writes to the source.

## Percentiles and summary reporting

Interior percentiles use nearest rank, `ceil(p * count / 100)`, clamped to
the valid one-based rank range. The query scans cumulative bucket counts and
returns the selected bucket's lower bound, raised to the recorded minimum
if needed. Zero is exact. For a positive value in a grouped interval, the
underestimate is less than one bucket width, which is `2^e / 128`. Since the
value is at least `2^e`, relative bucket-value error is strictly below
`1/128 = 0.78125%` at the selected rank.

Empty histograms and NaN return zero. Percentiles at or below 0 return the
exact minimum, and those at or above 100 return the exact maximum. Infinities
follow the corresponding endpoint rules. Interior rank arithmetic uses
`double`, and the implementation guards conversion at `2^64`. Rounding
near integer rank boundaries or at large counts can change the selected
rank. A rank change across a large sample gap can cause a large value change
independently of bucket approximation.

`print_summary()` accepts a caller-supplied stream and defaults to
`std::cout`. It uses classic-locale formatting and an unformatted write,
preserving destination flags, precision, fill, and width even on output
failure. Its cold-path formatting and I/O may allocate, lock, or make system
calls.

## Allocation and accuracy verification

`lowlat_allocation_tests` isolates global C++ allocation replacements in a
separate executable. Tracking is thread-local and enabled only around each
operation. The positive control detected 1 request. Exactly 1,000,000
`record()` calls were accepted with 0 covered requests. `percentile()`,
`min()`, `max()`, `mean()`, `count()`, `merge()`, and `reset()` each recorded
0 covered requests. Direct `malloc` calls, operating-system allocations, and
allocations on other threads are outside the tracker’s coverage.

Accuracy tests independently sorted the original samples and computed exact
integer nearest ranks for the requested decimal percentiles. They checked
p50, p90, p95, p99, p99.9, additional positions, monotonicity, exact p0 and
p100, and exact zero values. Separate large-gap tests exercised floating-point
rank rounding. The maximum observed bucket-value error was 0.582524272% at
p50 in the same-bucket distribution.

| Distribution | Maximum observed error |
|---|---:|
| Uniformly increasing | 0.402526316% |
| Identical | 0% |
| Same bucket | 0.582524272% |
| Highly skewed | 0.170606873% |
| Bimodal | 0.027458279% |
| Rare extreme outliers | 0.390625000% |
| Zero-heavy | 0.500834725% |
| Power-of-two boundaries | 0.390577503% |
| Near `UINT64_MAX` | 0.400000000% |
| Seeded wide-range random | 0.513601554% |

## Complexity and final verification

| Operation | Time |
|---|---|
| `record()`, `min()`, `max()`, `mean()`, `count()` | O(1) |
| `percentile()`, `merge()`, `reset()` | O(B) worst case for B buckets |
| `print_summary()` | O(B) plus formatting and I/O |

Both test executables built with GCC 13.3.0 and CMake 3.28.3 under WSL2.
Both configurations retained `-Wall -Wextra -Wpedantic -Werror`.
Release used `-O3 -DNDEBUG` without sanitizers and passed 54/54 tests
in 0.54 s. Debug used `-g -fsanitize=address,undefined` with frame pointers
and nonrecovering UBSan, and passed 54/54 tests in 6.41 s outside the
sandbox with leak checking enabled. The accuracy run confirmed the
59,432-byte object size after 2,000,000 samples.

TSan execution remains blocked by the WSL2 startup error
`FATAL: ThreadSanitizer: unexpected memory mapping` documented in Stage 0.
Histogram recording latency has not been measured.

# Stage 3 — SPSC ring buffer

## Architecture and API

The ring buffer passes FIFO messages between exactly one producer and one
consumer. It owns a fixed inline array of `N` slots. A compile-time check
requires a nonzero power of two, and every slot is usable. The unsigned
`std::size_t` indices advance monotonically in logical order and wrap naturally
in the machine representation. `index & (N - 1)` maps each logical position
to its physical slot. With a consistent pair of indices, `tail - head == N`
means full and `tail == head` means empty. The subtraction is unsigned, so a
valid occupancy in `[0, N]` survives rollover. Because a power-of-two capacity
divides the counter modulus, rollover also preserves the slot mask.

`SpscRingBuffer<T, N>`, `SpscRingBufferPadded<T, N>`, and
`SpscRingBufferCached<T, N>` expose the same operations. They accept move-only
and non-trivial elements, including types with no default constructor.

| Operation | Contract |
|---|---|
| `bool try_push(const T&)` | Copy-construct into an available slot. Returns false on observed full and is conditionally `noexcept`. |
| `bool try_push(T&&)` | Move-construct into an available slot. Returns false on observed full and is conditionally `noexcept`. |
| `bool try_pop(T& out) noexcept` | Move-assign the oldest element into an existing output object, then destroy the slot element. Returns false on observed empty. |
| `std::size_t size_approx() const noexcept` | Read the published indices and bound their unsigned difference to `[0, N]`. |
| `bool empty() const noexcept` | Check whether the approximate size is zero. |

Concurrent observers can sample the indices at different instants. They
access only atomics and cannot be used as synchronization or as a reservation.

## Memory ordering and lifetime

Only the producer writes `tail_`, and only the consumer writes `head_`.
Each thread relaxed-loads its own index. The producer placement-constructs
the payload and release-stores the new tail. A consumer acquire-load that
observes that publication makes the earlier construction happen-before
access to the element. In the reverse direction, the consumer move-assigns
and destroys the element before release-storing head. The producer
acquire-loads head before reusing the released slot. Relaxed ordering alone
would keep the index accesses atomic while leaving the ordinary slot accesses
without those happens-before edges. The two release/acquire handoffs supply
the ordering the algorithm needs, without a sequentially consistent total
order across the two atomics.

Each slot contains an `alignas(T)` byte array. Placement new starts the
lifetime only on insertion, including for over-aligned elements.
`std::launder` obtains a pointer to the live object at the reused address.
Pop explicitly destroys the object before releasing the slot. Pop requires
nonthrowing move assignment, and the queue requires nonthrowing destruction.
A throwing push constructor leaves tail unchanged. A throwing move
constructor may already have changed its source. A full push never starts
construction, and an empty pop leaves the output untouched. Copy and move
operations on the queue are deleted. Callers must stop and synchronize with
both workers before destruction. At that point the destructor reads the
final indices and destroys any elements still queued.

## V1 baseline, V2 padding, and V3 cached indices

**V1** stores adjacent atomics and acquire-loads the other thread's index on
every attempt. It is the simplest comparison point and has a compact layout.
Independent head and tail writes can still invalidate the same cache line
when the indices share it.

**V2** uses `alignas(kCacheLine)` on an index wrapper with a verified size
of one full cache line. Aligning a member's start alone would leave room
for other data after the member in that line. V2 reserves two independent
64-byte regions outside payload storage. The two atomic addresses were
64 bytes apart on this build. False sharing involves separate variables on
one line. True sharing remains when a worker reads the peer's atomic. The
64-byte size is a compile-time assumption. Hardware with a larger coherence
line can still place both regions on one line.

**V3** groups the producer's `tail_` and non-atomic `cached_head_` in one
region, and the consumer's `head_` and non-atomic `cached_tail_` in the other.
Each cache is accessed only by its owner. The producer refreshes cached head
with an acquire load only at apparent full. A stale head can hide newly
freed slots, but it cannot authorize overwrite. The consumer refreshes
cached tail only at apparent empty. A stale tail can hide newly published
slots, but it cannot authorize reading a slot before publication. The
previous acquire covers all slots in the range it observed. Every successful
operation still release-stores its new boundary so the peer can acquire it
on refresh. The producer never advances more than capacity beyond the cached
head, and the consumer never passes the cached tail. These bounded unsigned
distances preserve the full and empty comparisons through counter rollover.
Observers and shutdown use published indices exclusively.

Measured object size and alignment in bytes on the Stage 3 build:

| Configuration | V1 size / align | V2 size / align | V3 size / align | Mutex size / align |
|---|---:|---:|---:|---:|
| `int, 1` | 24 / 8 | 192 / 64 | 192 / 64 | 64 / 8 |
| `int, 4` | 32 / 8 | 192 / 64 | 192 / 64 | 72 / 8 |
| `std::uint64_t, 1024` | 8,208 / 8 | 8,320 / 64 | 8,320 / 64 | 8,248 / 8 |
| `std::string, 16` | 528 / 8 | 640 / 64 | 640 / 64 | 568 / 8 |
| `alignas(128)` element, 4 slots | 640 / 128 | 640 / 128 | 640 / 128 | 640 / 128 |

V3's cached values fit inside the regions already reserved by V2 in all five
configurations. Small ordinary queues incurred the largest proportional
padding overhead.

## Mutex benchmark reference

The private benchmark reference uses one `std::mutex` and RAII ownership via
`std::lock_guard` for slot and index access. A lock guard releases ownership
during exception unwinding. It uses the same fixed-capacity storage, FIFO
operations, masks, and element lifetime rules as the SPSC versions. That
keeps synchronization as the main intentional difference from the SPSC
comparison, whereas a dynamically growing queue would also introduce
allocation and different storage behavior. Acquiring the mutex can block
and may involve the operating system under contention. A false push or pop
result describes the protected full or empty state after acquiring the lock.

## Review, testing, and correctness evidence

The final review covered the three queues, the mutex reference, the
functional and stress tests, the benchmark harness, and their CMake targets.
It found no defect requiring a source change or invalidating the recorded
benchmark runs. Worker-written results and the benchmark histogram are read
after joining. Stress workers retry externally, report failures without
abandoning a waiting peer, and have cancellation and deadlines. CTest's
120-second limit also bounds a test process if a worker stops returning from
a queue operation. Benchmark cancellation is cooperative, with an outer
process timeout in the reproduction command below.

Functional tests check FIFO, all slots usable, capacity one, physical
wraparound, failed operations, exception recovery, alignment, and shutdown
with live elements. The concurrent cases include ten million consecutive
integer transfers per implementation, structured payload validation,
move-only ownership transfer, balanced object lifetimes, and concurrent
bounded observers. Each SPSC version transferred 12 million elements across
its stress scenarios, and the mutex reference transferred 11 million.
Per implementation, the move-only and non-trivial stress cases observed
100,001 and 200,001 constructions respectively, with equal destruction
counts. Eight-bit models cover full/empty arithmetic, physical masks, and
conservative cached boundaries across rollover. Production tests exercise
physical slot wraparound. Full production `std::size_t` rollover is covered
by the arithmetic argument and reduced-width model.

The final Release suite passed 132/132 in 4.61 s. Debug ASan+UBSan passed
132/132 in 19.34 s outside the sandbox with leak detection enabled.

### ThreadSanitizer verification

**PASS** for the GitHub-hosted Clang configuration. Local GCC TSan compiled
and linked on WSL2, but initialization failed during GoogleTest discovery
with `FATAL: ThreadSanitizer: unexpected memory mapping`. The executable
exited 66 and CTest exited 8. The same failure occurred in a standalone
program. It remains an environment-specific limitation of the local
GCC/WSL2 configuration.

The first hosted Clang build hit a separate link error. The global
`operator new` and `operator delete` replacements in
`test_histogram_allocations.cpp` collided with definitions in Clang's
`libclang_rt.tsan_cxx-x86_64.a(tsan_new_delete.cpp.o)`. CMake excludes only
the allocation-counting executable and its three CTest cases in Clang TSan
builds. The main test executable remains instrumented. These three cases
remain enabled in Release and ASan+UBSan. The GCC TSan configuration also
keeps their registration.

- `LatencyHistogramAllocationTest.DetectsIntentionalAllocation`
- `LatencyHistogramAllocationTest.RecordsOneMillionSamplesWithoutAllocations`
- `LatencyHistogramAllocationTest.QueriesMergeAndResetDoNotAllocate`

The independently inspected artifact `tsan-logs-clang-18.zip` is from
ThreadSanitizer #2 on branch `ci/tsan` at commit `e696960`. The GitHub-hosted
runner used Ubuntu 24.04.5 LTS, Clang 18.1.3, and CMake 3.31.6.
[Workflow run 49244944653](https://github.com/callmemuskaan11-source/cpp-library/actions/runs/49244944653) ·
[Artifact 16730727243](https://github.com/callmemuskaan11-source/cpp-library/actions/runs/49244944653/artifacts/16730727243)

The standalone TSan smoke test passed. CTest passed 129/129 in 34.89 s.
The JUnit report recorded 129 cases with zero failures, disabled cases, or
skips. All 27 SPSC concurrent stress cases, all eight mutex concurrent
stress cases, and both rollover model tests passed. No ThreadSanitizer
warning, fatal error, or summary report appeared in the supplied logs.
`verification.log` records `Verified all 129 tests passed under ThreadSanitizer.`

| Ten-million-element stress test | Result | TSan test time |
|---|---|---:|
| V1 | PASS | 3.83 s |
| V2 | PASS | 3.21 s |
| V3 | PASS | 1.91 s |
| Mutex | PASS | 14.90 s |

These durations come from sanitizer test execution. The separate Release
performance measurements are recorded below. TSan provides dynamic evidence
for the executions and interleavings exercised by the suite. Race freedom
across all possible executions still depends on the synchronization
invariants and their review.

On a compatible native Linux host or Linux CI runner, run from the repository
root with a TSan-capable GCC or Clang toolchain:

```bash
cmake -S lowlat -B build-stage3-tsan -DCMAKE_BUILD_TYPE=Debug \
  -DCMAKE_CXX_STANDARD=17 -DLOWLAT_BUILD_BENCHMARKS=OFF \
  -DLOWLAT_SANITIZE=thread -DCMAKE_GTEST_DISCOVER_TESTS_DISCOVERY_MODE=PRE_TEST
cmake --build build-stage3-tsan -j 3
ctest --test-dir build-stage3-tsan --output-on-failure
```

## Benchmark methodology

The host measurement environment was an Intel Core i7-5600U @ 2.60 GHz,
Ubuntu 24.04.5 LTS under WSL2 kernel
`6.18.58.1-microsoft-standard-WSL2`, GCC 13.3.0, CMake 3.28.3, and Google
Benchmark v1.9.1. Release used
`-std=c++17 -O3 -DNDEBUG -Wall -Wextra -Wpedantic -Werror`, with sanitizers
disabled. The guest exposed two cores and four logical CPUs, with sibling
pairs 0/1 and 2/3. All measured runs verified the producer pinned to guest
CPU 0 and the consumer to guest CPU 2. Guest affinity does not guarantee
exclusive physical-core placement or control scheduling on the Windows host.

Each named Google Benchmark case runs exactly one transfer with capacity
1,024 and 100,000 warm-up transfers. There are five measured repetitions per
implementation per workload, and implementation order rotates each round.
The producer and consumer use the same external retry policy across
implementations. The clock starts after both workers arrive at the measured
phase and the warm-up queue is confirmed empty. The consumer stops the clock
after processing the last value. Queue construction, thread creation,
warm-up, joins, percentile queries, and output formatting are outside the
measured interval. Google Benchmark receives the elapsed wall time via
`SetIterationTime`.

Throughput transfers 10,000,000 eight-byte integers per run and validates
each value without per-element timestamps. Elements per second counts each
transfer once. Amortized nanoseconds per element divides wall time by that
count and describes aggregate transfer cost. Latency uses a separate
16-byte timestamped payload and records 1,000,000 samples per run.
The producer timestamps immediately before each push attempt, and the
consumer timestamps immediately after the successful pop. This includes the
successful push, time resident in the queue, successful pop, and clock
overhead. Earlier unsuccessful push attempts are outside the sample.
Sequence and timestamp checks precede histogram recording. Timestamping
and recording can change the workload's timing and queue occupancy.

The consumer owns the histogram until join. Percentiles use the histogram's
bucket lower-bound estimates and the documented bucket approximation of less
than 0.78125% relative value error at the selected rank. A table entry is
the median of five run-level values for that statistic. It gives each run
equal weight and differs from a percentile calculated over pooled samples.

The preserved evidence contains 20 throughput runs, 20 latency runs, and
the corresponding 40 successful raw Google Benchmark records. The explicit
affinity and unpinned smoke runs are outside this comparison.
[Throughput CSV](benchmarks/spsc_throughput.csv) ·
[Latency CSV](benchmarks/spsc_latency.csv) ·
[Raw JSON](benchmarks/spsc_runs.json)

To reproduce the performance run from the repository root:

```bash
cmake -S lowlat -B build-stage3-bench -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_CXX_STANDARD=17 -DLOWLAT_BUILD_BENCHMARKS=ON -DLOWLAT_SANITIZE=
cmake --build build-stage3-bench --target bench_timer bench_spsc -j 3
timeout 600s build-stage3-bench/benchmarks/bench_spsc \
  --benchmark_min_warmup_time=0 \
  --benchmark_out=spsc_reproduction.json --benchmark_out_format=json
```

## Measured throughput

| Queue | Min M/s | Median M/s | Max M/s | Amortized ns/element | Speedup vs mutex | Speedup vs V1 |
|---|---:|---:|---:|---:|---:|---:|
| Mutex | 4.894 | 5.112 | 5.408 | 195.62 | 1.00x | 0.076x |
| V1 | 58.648 | 67.024 | 71.056 | 14.92 | 13.11x | 1.00x |
| V2 | 63.350 | 74.478 | 81.642 | 13.43 | 14.57x | 1.11x |
| V3 | 107.751 | 146.543 | 212.724 | 6.82 | 28.67x | 2.19x |

## Measured latency

Values are nanoseconds and are medians of five per-run statistics. The
last column is the median of the five run maxima. The largest individual
maximum for each implementation can be read from the latency CSV.

| Queue | Min | Mean | p50 | p90 | p99 | p99.9 | Median run max |
|---|---:|---:|---:|---:|---:|---:|---:|
| Mutex | 0 | 180283 | 118272 | 327680 | 442368 | 917504 | 948700 |
| V1 | 100 | 37597 | 40192 | 49664 | 87552 | 160768 | 325875 |
| V2 | 91 | 46701 | 48896 | 58624 | 95744 | 165888 | 429857 |
| V3 | 100 | 44412 | 45312 | 47872 | 89088 | 181248 | 307267 |

## Performance interpretation and trade-offs

V3 achieved the highest median throughput, at 28.67x the mutex queue and
2.19x V1. V2 achieved about 1.11x V1. V3 also had substantial run-to-run
variation, from 107.751 to 212.724 million elements per second. In the
separate latency workload V1 had lower p50, p99, and p99.9 than both V2 and
V3. A higher transfer rate does not imply lower individual message
latency. Queue occupancy, instrumentation, guest scheduling, and
virtualization could influence those results. The measurements do not
isolate their effects, and no hardware-counter evidence establishes a
cache-coherence cause. These results describe this machine and workload.
A zero mutex minimum means both timestamps were equal at the observed
timer resolution.

The SPSC queue control paths and observers take constant time. Storage is
fixed and proportional to capacity and element size, plus index and
alignment overhead. The queues make no explicit allocations, but element
operations can allocate or block. The atomics are required to be lock-free.
An end-to-end wait-free guarantee would also require bounded individual
atomic and element operations. Padding trades footprint for index
separation. Cached indices can avoid remote reads within a previously
observed range, and workloads near full or empty may still refresh often.
Only one producer and one consumer may operate on each queue.

## README Stage 3 completion checklist

| README requirement | Status | Evidence |
|---|---|---|
| Correct lock-free SPSC design and documented API | PASS | All three variants use always-lock-free index atomics and expose both pushes, pop, and the two observers. |
| Power-of-two capacity and masked indexing | PASS | Compile-time capacity checks and wraparound tests. |
| Producer-owned tail, consumer-owned head, natural rollover, and full/empty detection | PASS | Source review, capacity-one tests, and both rollover models. |
| Relaxed owned loads, remote acquire loads, and release publication and reuse | PASS | Both happens-before directions reviewed. |
| Cache-line separation in padded variants | PASS | Separate 64-byte regions verified at compile time and by layout checks. |
| V1 baseline, V2 padding, V3 cached remote indices as separate iterations | PASS | Existing commits `83342f6`, `f67d745`, and `9441f93`. |
| Single-thread FIFO, full/empty behavior, and physical wraparound | PASS | Typed functional tests passed for V1, V2, and V3. |
| Two-thread ten-million-element transfer with strict order and no loss | PASS | Each implementation passed in Release, ASan+UBSan, and hosted Clang TSan. |
| Non-trivial elements, strings, move-only values, and lifetime handling | PASS | Functional and stress coverage passed in both configurations. |
| ASan and UBSan stress verification | PASS | Full Debug suite passed 132/132. |
| TSan stress verification | PASS | Hosted Clang TSan passed all 129 registered cases, including every queue stress case. |
| Throughput and latency measurements for V1, V2, and V3 | PASS | Five measured runs per workload and implementation, plus the mutex reference. |
| Combined README completion criterion | PASS | ASan, UBSan, and hosted Clang TSan passed. Throughput and latency measurements for V1, V2, and V3 are preserved. |

# Stage 4 — Fixed-size memory pool

## Architecture and public API

`MemoryPool<T, N>` serves repeated object creation and destruction from
`N` contiguous inline slots. Capacity must be positive and can be any
representable size supported by the object layout. The pool owns an
intrusive free list. Each free slot stores the pointer to the next free slot
in the same union that holds `T` when occupied. The pool keeps a free-list
head, an occupancy bitmap for live objects, and an available-slot counter.

| Operation | Contract |
|---|---|
| `template <typename... Args> T* create(Args&&... args)` | Pop the free-list head and construct a `T` using perfect forwarding. Return `nullptr` on exhaustion before invoking a constructor. Conditionally `noexcept` according to construction. |
| `void destroy(T* ptr) noexcept` | Explicitly destroy the live object and push the slot back onto the free-list head. `destroy(nullptr)` is a no-op. |
| `std::size_t available() const noexcept` | Return the current number of free slots. |

The pool is single-threaded, with deleted copy and move operations.
Constructors and destructors of `T` must not reenter the same pool, including
during teardown. The pool requires nonthrowing element destruction.

## Object lifetime, memory reuse, and complexity

A slot starts with an active pointer member. Creation saves its successor,
updates the free-list head and count, then placement-constructs `T` in the
union. The bitmap marks the slot occupied only after construction succeeds.
If construction throws, the pool reconstructs the link member and restores
the head and count before propagating the original exception. C++ unwinds
the successfully constructed subobjects of the failed construction.
Subsequent pool cleanup visits only fully constructed live objects.

The union's size and alignment accommodate both the payload and the link.
This supports small, over-aligned, non-default-constructible, non-trivial,
and move-only types. Placement new returns a fresh pointer to the live
object. Ordinary destruction and teardown access the active member before
switching back to the free link or ending the slot lifetime. These accesses
need no `std::launder`. A union is pointer-interconvertible with its member,
including when `T` is a non-standard-layout type. In Release, the live
object pointer recovers its owning `Slot*`, and subtraction within the
actual slot array yields the bitmap index.

Release `create()` and `destroy()` take O(1) for the pool's free-list,
bitmap, and count operations. `available()` is O(1). Initialization and
final cleanup are O(N), and Debug pointer validation scans O(N) slot
addresses. Storage is proportional to capacity and slot size, with a
bitmap and two scalar bookkeeping fields. Element construction and
destruction can add their own costs, including allocation or blocking.
The pool itself uses placement new on existing storage and has no
explicit heap allocations, mutexes, atomic operations, or system calls
on valid Release paths.

## Debug-mode safety

Debug `destroy()` compares a non-null candidate address for equality with
the start of each actual slot. This rejects foreign and interior addresses
before pointer subtraction, bitmap indexing, or object access. Subtracting
pointers to unrelated objects is outside the array-relative arithmetic
guaranteed by C++. After finding a slot, the pool asserts that its
occupancy bit is set before destroying the object or changing the pool.
An unoccupied slot catches a double-free attempt before its next reuse.

The six Debug GoogleTest death cases passed under ASan+UBSan and Clang
TSan. They cover a double free, another pool's pointer, a stack pointer,
a heap pointer, an interior pointer, and a free slot with occupied
neighbors. On Linux they require the expected diagnostic and `SIGABRT`.
`NDEBUG` removes validation and the invalid-input test registrations.
Use consistent `NDEBUG` settings across translation units instantiating
the same specialization. GCC 13.3.0 emitted identical 14-instruction
bodies for the representative `MemoryPool<int, 17>::destroy()` wrapper
before and after adding debug validation, using `-O3 -DNDEBUG`.

Invalid pointers violate the API contract in Release. Once a new object
occupies the same address, a raw pointer carries no generation identity
and cannot reliably distinguish the old lifetime. Generation-tagged
handles are outside the current scope.

## Correctness and allocation evidence

- The capacity-one test reconstructed one non-standard-layout object
  containing const and reference members and a move-only resource in the
  same slot for 100,000 cycles. It observed 100,000 constructions and
  100,000 destructions, with zero live objects remaining.
- A fixed-seed model test used capacity 17 and seed `0x4C4F574C`. Its
  1,000,000 randomized operations included 448,463 creations, 448,448
  destructions, and 103,089 exhausted requests. A final 15-object drain
  and a complete 17-slot refill/destruction verified address-set reuse.
  The total was 448,480 constructions and 448,480 destructions, with zero
  live objects and all slots available at completion.
- Alignment tests checked five slots through 16 fill-and-release rounds
  at each of 1, 8, 16, 32, 64, 128, and 256 bytes.
- The exception test observed 68 constructor attempts, including 64
  throws. Four complete objects and 68 RAII members were constructed
  and destroyed. Previously live objects remained valid, the same free
  slot was recovered, and an exhausted request did not call a constructor.
- A partial-occupancy teardown test observed six constructions and six
  destructions, including three live objects cleaned up by the pool.

The isolated `lowlat_allocation_tests` executable reuses a single set of
global replacement `operator new` and `operator delete` overloads.
Thread-local scoped tracking counts requests separately for scalar and
array, ordinary, aligned, and nothrow allocation, and for the matching
deallocation overloads, including sized forms. All eight positive-control
pairs observed one allocation and one deallocation. Volatile function
pointers keep those calls observable where a compiler could elide a
matching `new` and `delete` expression. The million-cycle test reads each
value through an opaque call. Assertions and reporting run outside the
tracked regions.

| Tracked workload | Observed operations | Allocation / deallocation requests |
|---|---|---:|
| Empty pool construction and initialization | 1,024 inline slots initialized | 0 / 0 |
| Empty pool destruction | One pool destroyed | 0 / 0 |
| Repeated `uint64_t` create/destroy | 1,000,000 pairs, checksum 500000500000, 1,024 slots available at the end | 0 / 0 |
| Full-capacity reuse in non-sequential order | 64 rounds of 17 slots, 1,088 creates and destroys, 64 exhausted requests | 0 / 0 |
| Non-trivial lifetime and automatic cleanup | 4,099 constructions and destructions, including three live objects cleaned up at teardown | 0 / 0 |
| 256-byte-aligned full-capacity reuse | 32 rounds of 17 slots, 544 creates and destroys, 32 exhausted requests | 0 / 0 |
| Element-owned resource | One resource acquired and released, with pool capacity restored | 1 / 1 |

Release and ASan+UBSan produced identical request counts. The tracker
observes calls to the replaced operators on the tracked thread. Direct
`malloc/free` calls, custom allocators that bypass those operators,
operating-system allocations, and work on untracked threads are outside
its scope. User-defined elements can allocate independently of the pool.

## Memory footprint

Measured on the GCC 13.3 x86-64 build. Sizes and alignments are in bytes.

| Pool | Slot size / alignment | Pool size / alignment | Bitmap |
|---|---:|---:|---:|
| `char, 16` | 8 / 8 | 152 / 8 | 8 |
| `int, 1` | 8 / 8 | 32 / 8 | 8 |
| `int, 10` | 8 / 8 | 104 / 8 | 8 |
| `uint64_t, 1024` | 8 / 8 | 8336 / 8 | 128 |
| `std::string, 16` | 32 / 8 | 536 / 8 | 8 |
| `alignas(128)` element, 4 slots | 128 / 128 | 640 / 128 | 8 |

The pointer link sets the minimum slot size and alignment, so it costs
space for small payloads. The occupancy bitmap uses one logical bit per
slot and rounds to the library's storage granularity. The free-list head
and available counter each use eight bytes on this build. Over-alignment
can require tail padding. The pool reserves all slots up front and links
them in its constructor, even when only one object will be live. The
benchmarked 1,024-slot pools reserve 8,336 bytes for the eight-byte payload
and 65,680 bytes for the 64-byte payload.

## Benchmark methodology and evidence

The benchmark used an Intel Core i7-5600U @ 2.60 GHz, Ubuntu 24.04.5 LTS
under WSL2 kernel `6.18.58.1-microsoft-standard-WSL2`, GCC 13.3.0,
CMake 3.28.3, Google Benchmark v1.9.1, glibc 2.39, and
`libstdc++.so.6.0.33`. The Release build used
`-std=c++17 -O3 -DNDEBUG -Wall -Wextra -Wpedantic -Werror` with sanitizers
disabled. The benchmark ran on one thread pinned and verified on guest
CPU 2. Guest affinity does not reserve the underlying physical core or
control Windows host scheduling.

The three strategies use the same payload, constructor arguments, payload
checks, and matched non-inlined create/destroy call boundaries.
`DoNotOptimize` and `ClobberMemory` keep values and storage observable.
Optimized disassembly confirmed that both heap baselines call
`operator new(unsigned long)` and sized `operator delete` in the primary
workload. The pool wrappers use inline slot and free-list operations with
no calls. No allocation-counting replacements are linked into the
benchmark.

Each strategy runs five times per workload, with rotating strategy order.
Capacity is 1,024. The primary payload is an eight-byte `uint64_t`.
The additional payload is a non-trivial allocation-free 64-byte object.
Immediate reuse keeps one object live at a time. Batched runs construct
and validate a whole batch before destroying its elements in a precomputed
non-sequential order. Pool and allocator construction, setup, warm-up,
final cleanup, percentile queries, and reporting are outside the measured
interval. Throughput counts one successful create/destroy pair per cycle
and divides that count by wall-clock seconds.

| Workload | Warm-up pairs per run | Measured pairs per run |
|---|---:|---:|
| Immediate `uint64_t` | 100,000 | 1,000,000 |
| Batch 16 | 100,000 | 1,000,000 |
| Batch 128 | 100,096 | 999,936 |
| Batch 1,024 | 100,352 | 999,424 |
| Immediate non-trivial 64-byte payload | 100,000 | 1,000,000 |
| Split latency and pair latency, each | 100,000 | 1,000,000 |

The preserved JSON contains 105 successful runs, including 75 throughput
runs and 30 latency runs. Fifteen split-latency runs produce two rows each
in the latency CSV. Fifteen independent pair-latency runs produce one row
each, for 45 per-metric rows. Every recorded run completed the intended
operation count and passed the payload and checksum checks. Each latency
metric recorded exactly 1,000,000 samples per run. The report script
regenerates both CSVs byte-for-byte from the archived JSON.
[Throughput CSV](benchmarks/pool_throughput.csv) ·
[Latency CSV](benchmarks/pool_latency.csv) ·
[Raw JSON](benchmarks/pool_runs.json) ·
[Timer sanity check](benchmarks/pool_timer.txt) ·
[Report script](benchmarks/pool_report.py)

```bash
cmake -S lowlat -B build-stage4-bench -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_CXX_STANDARD=17 -DLOWLAT_BUILD_BENCHMARKS=ON -DLOWLAT_SANITIZE=
cmake --build build-stage4-bench --target bench_timer bench_spsc bench_pool -j 3
LOWLAT_POOL_CPU=2 timeout 180s build-stage4-bench/benchmarks/bench_pool \
  --benchmark_min_warmup_time=0 --benchmark_out=/tmp/pool_reproduction.json \
  --benchmark_out_format=json
python3 lowlat/docs/benchmarks/pool_report.py --raw /tmp/pool_reproduction.json
```

## Throughput results

Median million create/destroy pairs per second:

| Workload | Pool | `new/delete` | `std::allocator` |
|---|---:|---:|---:|
| Immediate `uint64_t` | 122.056 | 57.280 | 59.608 |
| Batch 16 | 133.284 | 42.116 | 43.250 |
| Batch 128 | 144.725 | 43.459 | 45.137 |
| Batch 1,024 | 139.719 | 42.756 | 42.136 |
| Immediate non-trivial 64-byte payload | 103.170 | 46.081 | 45.701 |

Primary immediate `uint64_t` workload:

| Strategy | Min M pairs/s | Median M pairs/s | Max M pairs/s | Median amortized ns/pair | vs. `new/delete` | vs. `std::allocator` |
|---|---:|---:|---:|---:|---:|---:|
| MemoryPool | 118.598 | 122.056 | 134.077 | 8.19 | 2.131x | 2.048x |
| `new/delete` | 54.155 | 57.280 | 61.523 | 17.46 | 1.000x | 0.961x |
| `std::allocator` | 57.170 | 59.608 | 60.615 | 16.78 | 1.041x | 1.000x |

## Latency results

Split latency brackets allocation/construction and destruction/deallocation
separately, with payload validation between them. The separate pair
workload brackets the whole create, validation, and destroy sequence.
Histogram recording follows the timed operation. Percentiles use the
existing histogram estimates. Every entry below is the median of five
per-run statistics, in nanoseconds. The last column is the median of
the five run maxima. These values are not percentiles of a pooled
distribution.

| Metric | Strategy | Min | Mean | p50 | p90 | p99 | p99.9 | Median run max |
|---|---|---:|---:|---:|---:|---:|---:|---:|
| Allocate + construct | MemoryPool | 0 | 26.91 | 0 | 94 | 94 | 94 | 112935 |
| Allocate + construct | `new/delete` | 0 | 28.79 | 0 | 94 | 94 | 94 | 157809 |
| Allocate + construct | `std::allocator` | 0 | 28.23 | 0 | 94 | 94 | 94 | 81956 |
| Destroy + deallocate | MemoryPool | 0 | 23.65 | 0 | 94 | 94 | 94 | 117911 |
| Destroy + deallocate | `new/delete` | 0 | 30.53 | 0 | 94 | 94 | 94 | 354107 |
| Destroy + deallocate | `std::allocator` | 0 | 30.50 | 0 | 94 | 94 | 94 | 228874 |
| Complete pair | MemoryPool | 0 | 26.57 | 0 | 94 | 94 | 94 | 94816 |
| Complete pair | `new/delete` | 0 | 38.33 | 0 | 94 | 94 | 187 | 90310 |
| Complete pair | `std::allocator` | 0 | 37.52 | 0 | 94 | 94 | 94 | 226621 |

The timer sanity check on guest CPU 2 measured a median batched average
of 20.81 ns/call. Consecutive reads had a p50 of 0 ns and a p99 of 94 ns.
Equal timestamps produce zero-duration samples. The observed timer
granularity obscures differences between short operations. Timestamp reads
and histogram recording also perturb the workload. No assumed timer
overhead was subtracted.

## Performance interpretation and limitations

The pool led both heap baselines in median throughput across all five
measured workloads. It achieved 122.056 million pairs per second and
8.19 amortized ns/pair in the primary workload. Its relative advantage
increased in the tested batches, reaching 3.330x over `new/delete` at batch
128. The intrusive list and contiguous storage allow the pool to serve
allocation-free element operations without calls to a general-purpose
allocator. Both heap baselines used the same underlying allocation
operators on this build.

The measurements did not isolate allocator caching, locks, system calls,
cache locality, or scheduling effects. The throughput result therefore
does not establish a per-operation tail-latency advantage. The coarse
individual samples and mixed run maxima leave such differences unresolved.
The comparison applies to these payloads, capacities, and the tested
WSL2 environment. Fixed capacity, up-front memory reservation and
initialization, and single-threaded ownership remain design trade-offs.

## Final verification

| Configuration | Result |
|---|---|
| Release | 153/153 passed in 6.28 s. |
| Debug ASan+UBSan | 159/159 passed in 35.59 s with leak detection enabled. |
| Debug Clang 18 TSan, local | 149/149 passed in 99.59 s. |

There were zero skips and no unexpected sanitizer reports. Both Debug
suites passed all six pool death tests. The applicable test lists match
the previous verification runs, including all concurrent stress tests.
Release and ASan+UBSan retain the ten allocation-counting cases. Clang
TSan excludes exactly those cases because its runtime defines the same
global allocation operators. The workflow expects 149 tests with Clang
TSan and 159 with its GCC fallback. GitHub's Actions API reported that
the latest ThreadSanitizer run on `main`, at the reviewed code commit
`2f30e3e`, completed successfully.
[ThreadSanitizer run 49297949900](https://github.com/callmemuskaan11-source/cpp-library/actions/runs/49297949900)

Benchmark-disabled builds retain the full applicable test suites and fetch
no Google Benchmark dependency. The enabled Release build produced
`bench_timer`, `bench_spsc`, and `bench_pool`, with strict project warnings
and sanitizers disabled. Review found no defect in the pool, allocation
tracker, or benchmark that required a source change or invalidated the
preserved measurements. TSan provides dynamic coverage of executed paths
and does not prove race freedom for all possible executions.

## README Stage 4 completion checklist

| Requirement | Status | Evidence |
|---|---|---|
| Contiguous aligned storage for every slot | PASS | Inline union array and alignment tests through 256 bytes. |
| Intrusive free list and positive fixed capacity | PASS | Each free slot holds its own link. Capacity 17 completed the model test. |
| Constant-time Release allocation and deallocation | PASS | Free-list head, bitmap, and count updates use fixed work per operation. |
| Single-threaded contract and documented API | PASS | Both lifetime operations and `available()` are documented, including the no-reentry precondition. |
| Exhaustion handling | PASS | `create()` returned `nullptr` without invoking the constructor or allocating fallback storage. |
| Complete address-set reuse | PASS | Randomized refill, full-capacity allocation tests, and over-aligned reuse recovered the original slots. |
| Constructor, destructor, and exception behavior | PASS | Balanced lifetime counts, partial-construction unwinding, recovery, and destruction of remaining live objects. |
| Debug double-free detection | PASS | Both Debug sanitizer suites passed the occupancy-assertion death tests. |
| Debug out-of-pool pointer detection | PASS | Foreign-pool, stack, heap, and interior addresses reached the expected diagnostic. |
| ASan verification | PASS | 159/159 passed with leak detection enabled. |
| Benchmark advantage over `new/delete` | PASS | The pool led the heap baseline in median throughput in all five tested workloads. |
| Explain design advantages and trade-offs | PASS | Inline storage and the intrusive list avoid heap calls for allocation-free elements. Fixed capacity and initialization cost remain. |
| Combined README completion criterion | PASS | Correctness and allocator performance verified for the tested configurations and workloads. |

Per-thread pools and cross-thread slot return are optional stretch goals.

# Stage 5 — Asynchronous Logger

## Architecture and submission contract

Synchronous logging puts formatting, stream locking, and potentially blocking
output on the caller's critical path. AsyncLogger moves formatting and file
output to one background worker. Each producer thread owns the write side of a
separate cached SPSC ring. The fixed default capacity is 1,024 entries, and
custom capacities must be nonzero powers of two. A producer does one queue
attempt without waiting for a free slot.

```mermaid
flowchart LR
    P1[Producer thread 1] --> Q1[Producer 1 SPSC queue]
    P2[Producer thread 2] --> Q2[Producer 2 SPSC queue]
    PN[Producer thread N] --> QN[Producer N SPSC queue]
    R[Registry owns stable queue states] -. membership snapshot .-> W
    Q1 --> W[Single background worker]
    Q2 --> W
    QN --> W
    W --> F[Deferred formatting and buffered file output]
```

A thread-local hash map indexes borrowed producer-state pointers by a logger's
non-reused identity. `prepare_producer()` establishes this lookup explicitly
for the calling thread. The first submission can also register automatically.
Registration allocates a producer state, inserts the TLS entry, and adds
ownership to the registry under its mutex. If ownership insertion throws, the
TLS entry is erased. The registry owns states through stable heap addresses,
so vector growth preserves the pointers. The worker refreshes its private
membership snapshot when it notices an addition. A successful established
lookup bypasses the registry mutex.

The worker checks the queues in registry order each pass, consuming up to
64 entries per queue before visiting the next. This bounds the work per visit
when a producer stays busy. A pass with no consumed entries sleeps for
100 microseconds before polling again. This interval and scheduling can delay
delivery. Each producer has FIFO ordering, with interleaved file output across
producers and no global chronological order. The worker owns a buffered file
stream opened in truncate mode during construction.

## API and format lifetime

This complete C++17 example uses literal formats and joins every caller before
the logger leaves scope. Build it with
`c++ -std=c++17 -Wall -Wextra -Wpedantic -Werror -pthread -Ilowlat/include example.cpp -o example`.

```cpp
#include <lowlat/async_logger.hpp>

#include <exception>
#include <iostream>
#include <future>

int main() {
    try {
        lowlat::AsyncLogger<> logger("app.log");
        if (!logger.prepare_producer()) {
            return 1;
        }

        const auto produce = [&logger](unsigned id) {
            if (logger.prepare_producer()) {
                LOG_INFO(logger, "producer {} ready {}", id, true);
            }
        };
        // Async futures join their producers, including during unwinding.
        auto first = std::async(std::launch::async, produce, 1u);
        auto second = std::async(std::launch::async, produce, 2u);
        first.get();
        second.get();

        const bool started = logger.log(lowlat::LogLevel::Info, "started");
        LOG_DEBUG(logger, "checkpoint");
        LOG_INFO(logger, "order {} filled at {}", 42u, 10.5);
        LOG_WARN(logger, "{{retry}} count {}", 2);
        LOG_ERROR(logger, "connected {}", false);

        switch (logger.log_result(lowlat::LogLevel::Info, "final index {}", 3u)) {
        case lowlat::LogSubmission::Accepted: break;
        case lowlat::LogSubmission::Full: std::cerr << "queue full\n"; break;
        case lowlat::LogSubmission::Stopped: std::cerr << "logger stopped\n"; break;
        case lowlat::LogSubmission::Failed: std::cerr << "worker failed\n"; break;
        }

        logger.flush();
        logger.stop();
        std::cout << "started=" << started << " drops=" << logger.dropped_count() << '\n';
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
```

`log()` and the macros return true for an accepted submission. Zero through
four arguments are captured by value. Supported types are signed or unsigned
integral values that fit their respective 64-bit storage, `bool`, `float`,
and `double`. Strings, pointers, and other unsupported arguments are rejected
at compile time. The format itself must be a null-terminated character array
whose contents and storage stay valid and unchanged through consumption.
Accepting an array reference does not guarantee static storage duration.
String literals satisfy the lifetime requirement. For caller-owned arrays,
keep the array alive and unchanged through a successful covering flush or
stop, and synchronize any concurrent access.

Each `{}` consumes the next argument. `{{` and `}}` emit literal braces.
Unsupported brace syntax and missing or excess arguments produce
`[FORMAT ERROR]`. Unknown levels produce `UNKNOWN`. CR and LF are escaped as
`\r` and `\n`, leaving one physical output line per entry. Floating-point
arguments use classic-locale default formatting with the captured type's
`max_digits10` precision. The timestamp comes from the steady clock in
nanosecond units with an unspecified epoch.

## Synchronization and lifecycle

| Shared state | Access and ordering |
|---|---|
| Admission gate | One 64-bit atomic contains a closed bit, a failed bit, and 62 active-count bits. The initial read is relaxed. |
| Successful admission CAS | Acquire/release increment reads the preceding gate modification. The maximum-count check prevents carry into the flags. |
| Failed CAS | Relaxed failure refreshes the speculative state for a retry. It acquires no admission. |
| Admission release | Each successfully admitted call has one RAII decrement using an acquire/release RMW, including on full-queue and exception exits. |
| Closure and failure bits | Stop publishes closure with an acquire/release OR. Worker failure sets both bits with the same ordering. Flags are monotonic and these operations preserve active count. |
| Registry publication | The mutex protects the owning vector. A release count store announces registration and the worker compares an acquire load against its private snapshot size. Refresh locks the registry. |
| SPSC publication | Placement construction precedes the producer's release tail store. The worker acquires the tail before reading the slot. It ends the slot lifetime before releasing the head, which the producer acquires before reuse. Cached indices retain these boundaries. |
| Accepted sequence | The sole producer uses a relaxed read and publishes its increment with release after a successful push. Flush reads targets with acquire. |
| Processed sequence | Only the worker accesses this counter. It advances after successful stream insertion and is used to service flush targets. |
| Flush request and acknowledgment | The flush mutex protects targets and pending state. The lifecycle mutex permits one active request. The worker clears pending under the flush mutex after successful stream flush and notifies the waiter. |
| Drop counters | Each producer writes its own saturating count with relaxed operations. Registry traversal is under the registry mutex. Live counts can mix observations, while synchronized quiescent totals are exact up to saturation. |
| Worker exception publication | The worker saves the exception and marks the gate closed and failed under the flush mutex, then notifies. A waiter sees the exception under that mutex. After join, the caller can read the saved exception via join synchronization. |
| Shutdown completion | The worker acquires closed with zero active admissions and refreshes and drains its final snapshot on the successful path. `stop()` waits for admitted calls to settle and joins, including after worker failure. |

A producer's registration and final queue publication are sequenced before its
release decrement. Every later gate RMW reads the preceding gate modification
with acquire semantics and releases the accumulated happens-before ordering.
The worker's acquire load of closed and zero therefore sees all admitted
producers' publications before final membership refresh and drain. If
closure wins first in modification order, an admission CAS against the
earlier open value cannot succeed. If admission wins first, its active count
keeps the worker from reaching the final drain until the call exits. These
two cases ensure no producer can publish after the successful final drain.

| Submission result | Meaning |
|---|---|
| `Accepted` | The entry was queued. A later output failure can still prevent delivery. |
| `Full` | Drop newest. Previously queued entries remain, and this producer's full counter increments up to saturation. |
| `Stopped` | The admission gate was closed for shutdown. |
| `Failed` | The admission gate reports worker failure. |

Registration and counter-exhaustion exceptions propagate without counting as
full drops. The accepted sequence refuses another push once exhausted, so
flush comparisons never depend on wrapping sequence numbers. Gate admission
cannot overflow into the flag bits. The identity allocator refuses exhaustion
instead of reusing an identity.

Flush acquires completed admission releases with an acquire/release no-op
RMW, then captures registry membership and per-producer accepted sequences.
A successful request covers those targets. Calls that overlap the snapshot
may be included and later registrants are outside it. The worker can
acknowledge while a queue still contains later entries. The waiter checks
pending state or worker failure under the mutex, handling spurious wakeups and
notifications that arrive before it sleeps. Public flush and stop operations
serialize on the lifecycle mutex. The lock order for a flush snapshot is
lifecycle, flush, registry. The worker refreshes its registry snapshot
separately from flush service, and registration takes only the registry
mutex. Stop joins without holding either the registry or flush mutex.

A successful stop writes remaining accepted entries, flushes, closes, and
joins. Flush and stop rethrow a saved worker error and a repeated stop
continues to report it. The nonthrowing destructor settles admissions and
joins, reporting an unreported worker error to stderr. Destruction requires
external synchronization with **every caller**, even though explicit stop
can overlap submissions and other lifecycle operations. Buffered flush and
close provide stream completion. Physical storage durability would require
a separate contract.

## Footprint and review

| Item | Measured x86-64 size |
|---|---:|
| LogLevel | 1 B |
| LogArgument | 16 B |
| LogEntry | 88 B |
| Default cached queue | 90,240 B |
| AsyncLogger<> | 384 B |
| Default per-producer state | 90,368 B |
| Admission atomic in its reserved cache line | 8 B |
| Producer statistics region | 64 B |
| Worker processed region | 64 B |
| Flush target | 16 B |

| Queue capacity | Cached queue bytes | Producer state bytes |
|---:|---:|---:|
| 16 | 1,536 | 1,664 |
| 128 | 11,392 | 11,520 |
| 1,024 | 90,240 | 90,368 |
| 4,096 | 360,576 | 360,704 |

Each entry embeds four tagged argument slots. Padding and cache-line
alignment separate the SPSC indices, producer statistics, worker progress,
and shared admission RMWs from unrelated writes. Every registered producer
adds a full queue and its counters. Further memory includes the registry
owner vector, worker snapshot pointers, flush targets, and TLS map nodes and
buckets. Queues of exited producer threads survive until logger destruction.
TLS metadata for past logger identities survives until thread exit. Allocation
overhead, stream buffers, and worker stack costs are separate from these
sizes. A process with many short-lived producers must budget for retention.

Final source review found no production defect requiring a change. The
tagged union constructs the appropriate active member and tests its tag before
reading; the C++17 trivially copyable entry preserves the representation
through queue transfer. Queue placement construction, published indices, and
slot destruction protect lifetime and reuse. Identity uniqueness prevents
stale TLS pointers being selected after an address is reused. The worker owns
its stream and joins before owned state is released. Output opening and
worker startup use RAII, and worker exception handling preserves admission
settlement. The lifecycle and mutex analysis assumes callers observe the
format and object lifetime contracts.

The optimized benchmark binary showed an admission `lock cmpxchg`, exit
`lock subq`, established TLS lookup, and SPSC publication stores. It placed
formatting and file output on the worker path and global allocation and
registry locking on cold registration branches. Ordinary producer
instantiations had no test-hook calls. The shared gate still permits CAS
retries and cache-line contention, and the clock call has platform-dependent
cost. Established submission has neither a capacity wait nor a wait-free
latency guarantee.

## Concurrency and allocation evidence

Step 5.5 exercised eight producers with 125,000 accepted entries each.
Each full stress run delivered all one million with zero missing or duplicate
records, correct deterministic payloads, FIFO within each producer, and exact
full-drop accounting. Tests covered queue capacities 1, 2, 16, 128, and
1,024; 40 flush calls across 20 verified boundaries; 12 controlled shutdown
schedules; 100 same-address lifecycles; and 64 short-lived producer threads
with independent queues. The targeted suite completed 110 Release
executions across five repetitions and 66 Clang TSan executions across three
repetitions with zero unexpected failures, skips, or timeouts. Registration
allocation failure was reviewed for rollback and admission release without
fault injection. Sanitizers observe executed paths and interleavings.

| Step 5.6 measured producer operation | Allocation / deallocation requests |
|---|---:|
| First explicit preparation | 4 / 0 |
| First automatic registration with an existing TLS map | 3 / 0 |
| 2,000 repeated preparations | 0 / 0 |
| One million accepted messages from one producer | 0 / 0 |
| Four producers with 400,000 accepted messages total | 0 / 0 on each producer |
| 100,000 forced full-queue rejections, followed by recovery | 0 / 0 |
| Macro calls and alternating between prepared loggers | 0 / 0 |
| Stopped and failed rejections | 0 / 0 |

Both Release and ASan+UBSan observed these counts. The isolated replacement
operator harness tracks scalar, array, aligned, nothrow, and sized-deallocation
requests through a thread-local slot. Ordinary and aligned positive controls
used volatile function pointers to keep requests observable. Before and after
the submission workloads each control recorded one allocation/deallocation
pair. Nested-scope and second-thread controls verified restoration and
isolation. Producer counts exclude the background worker. Direct malloc/free,
custom allocators, operating-system allocation, and untracked threads are
outside the measurement. Initial registration, the background formatter,
caller argument evaluation, and exceptional paths can allocate.

## Benchmark methodology and evidence

The fresh Release run completed all 130 cases across five repetitions per
configuration, with 56,000,000 measured attempts and 36,508,973 verified
deliveries. Each producer made 100,000 warm-up attempts. Strategy order
alternated each repetition. Latency workloads used one million measured
attempts per strategy per single-producer run and 100,000 per producer for the
other configurations. The capacity sweep and separate throughput workloads
used 100,000 attempts per producer. Producer starts used a barrier.
Controlled workloads flushed every 256 attempts per producer between bursts,
outside individual call timing.

The guest ran Ubuntu 24.04.5 LTS and WSL2 kernel 6.18.58.1 on an Intel Core
i7-5600U with two guest-visible cores and four logical CPUs. Both strategies
used verified producer pinning on CPUs 0, 1, and 3. The asynchronous worker
inherited CPU 2 and its affinity was verified. Four and eight producers
oversubscribed the three assigned producer CPUs. The asynchronous variants
also had five and nine logger threads on four guest CPUs. Guest affinity
does not reserve host cores. Compilation used GCC 13.3, CMake 3.28.3,
Google Benchmark 1.9.1, glibc 2.39, C++17, and
`-O3 -DNDEBUG -Wall -Wextra -Wpedantic -Werror`. Measurements used Release
without sanitizers.

Both strategies wrote real temporary files on ext4 using default buffering.
The synchronous reference owns a `FILE` and uses one mutex around a fixed
`fprintf` operation. The asynchronous worker invokes a general-purpose
deferred formatter and writes to an ofstream. The default libstdc++ buffer
size was 8,192 bytes, while a separate stdio probe observed 4,096 bytes.
Formatter and buffering differences are part of this comparison.

Latency brackets each submission wrapper with Timer reads and records the
sample after the call interval. Asynchronous acceptance is successful
queueing. Synchronous success means the formatted record reached its buffered
stream. Submission throughput ends when the last producer finishes its loop.
The dedicated throughput workload omits per-call timing and histogram
insertion. Shutdown measures stop after the producer futures complete.
Delivery throughput runs from the measured barrier release to successful
stop, including the producer join and final drain, flush, and close.
Afterward, the incremental parser checked exact count, routing, payload,
per-producer order, and accepted sequence membership, including rejection
exclusion. Exact full-drop accounting was verified and temporary output
files were removed. Output validation was outside timing.

[Throughput CSV](benchmarks/logger_throughput.csv),
[latency CSV](benchmarks/logger_latency.csv),
[run metadata and summaries](benchmarks/logger_runs.json),
[timer evidence](benchmarks/logger_timer.txt), and
[report verifier](benchmarks/logger_report.py) preserve the completed run.
The measurement files are byte-identical to the fresh originals.
`python3 lowlat/docs/benchmarks/logger_report.py` validates the exact workload
inventory and sample counts, recomputes rates, medians, and ratios from the
CSVs, and compares the regenerated structure with the archived JSON without
rewriting it. The archive contains all 750 latency rows with individual and
aggregate attempted, accepted, and full distributions, including minima,
means, percentiles and maxima, plus summary statistics for each producer.
An empty distribution has no latency summary.

### Controlled successful-call latency

The one-producer latency workload delivered one million records per strategy
per repetition with zero drops. Values are medians of five per-run
statistics, not pooled percentiles. The ratio divides synchronous latency
by the corresponding asynchronous latency.

| Metric | Async ns | Sync ns | Sync / async |
|---|---:|---:|---:|
| Mean | 108.99 | 384.92 | 3.53× |
| p50 | 92 | 274 | 2.98× |
| p90 | 183 | 458 | 2.50× |
| p99 | 274 | 1,552 | 5.66× |
| p99.9 | 732 | 13,440 | 18.36× |

### Complete aggregate latency summaries

All latency columns are in nanoseconds. Samples, minima, means, percentiles,
and maxima are medians of the individual run statistics. Full-rejection
samples are listed separately from successful calls.

| Workload | Strategy | Producers | Capacity | Distribution | Samples | Min | Mean | p50 | p90 | p99 | p99.9 | Max |
|---|---|---:|---:|---|---:|---:|---:|---:|---:|---:|---:|---:|
| capacity | async | 1 | 16 | accepted | 11,140 | 0 | 168.08 | 183 | 184 | 200 | 2,096 | 100,284 |
| capacity | async | 1 | 16 | attempted | 100,000 | 0 | 85.91 | 92 | 92 | 184 | 274 | 108,808 |
| capacity | async | 1 | 16 | full | 88,860 | 0 | 74.97 | 92 | 92 | 100 | 274 | 38,600 |
| capacity | async | 1 | 128 | accepted | 16,936 | 0 | 186.49 | 183 | 184 | 274 | 2,096 | 113,500 |
| capacity | async | 1 | 128 | attempted | 100,000 | 0 | 89.19 | 92 | 100 | 189 | 284 | 147,859 |
| capacity | async | 1 | 128 | full | 83,064 | 0 | 74.56 | 92 | 92 | 183 | 200 | 47,800 |
| capacity | async | 1 | 1024 | accepted | 12,630 | 0 | 160.87 | 95 | 184 | 189 | 2,016 | 55,825 |
| capacity | async | 1 | 1024 | attempted | 100,000 | 0 | 92.85 | 92 | 95 | 184 | 274 | 55,825 |
| capacity | async | 1 | 1024 | full | 87,370 | 0 | 81.44 | 92 | 92 | 92 | 189 | 38,500 |
| capacity | async | 1 | 4096 | accepted | 19,805 | 0 | 169.35 | 183 | 184 | 184 | 458 | 329,817 |
| capacity | async | 1 | 4096 | attempted | 100,000 | 0 | 98.06 | 92 | 183 | 184 | 300 | 939,100 |
| capacity | async | 1 | 4096 | full | 80,195 | 0 | 84.05 | 92 | 92 | 183 | 274 | 62,975 |
| controlled_latency | async | 1 | 1024 | accepted | 1,000,000 | 0 | 108.99 | 92 | 183 | 274 | 732 | 142,908 |
| controlled_latency | async | 1 | 1024 | attempted | 1,000,000 | 0 | 108.99 | 92 | 183 | 274 | 732 | 142,908 |
| controlled_latency | sync | 1 | 0 | accepted | 1,000,000 | 183 | 384.92 | 274 | 458 | 1,552 | 13,440 | 1,019,700 |
| controlled_latency | sync | 1 | 0 | attempted | 1,000,000 | 183 | 384.92 | 274 | 458 | 1,552 | 13,440 | 1,019,700 |
| latency | async | 1 | 1024 | accepted | 146,358 | 0 | 167.83 | 183 | 184 | 274 | 2,368 | 348,058 |
| latency | async | 1 | 1024 | attempted | 1,000,000 | 0 | 90.14 | 92 | 92 | 184 | 282 | 376,292 |
| latency | async | 1 | 1024 | full | 853,642 | 0 | 78.15 | 92 | 92 | 95 | 274 | 376,292 |
| latency | async | 2 | 1024 | accepted | 21,223 | 0 | 260.49 | 184 | 274 | 376 | 2,192 | 352,916 |
| latency | async | 2 | 1024 | attempted | 200,000 | 0 | 148.96 | 100 | 184 | 284 | 400 | 425,792 |
| latency | async | 2 | 1024 | full | 178,777 | 0 | 140.14 | 95 | 184 | 274 | 378 | 109,725 |
| latency | async | 4 | 1024 | accepted | 36,397 | 0 | 886.67 | 183 | 274 | 366 | 2,016 | 4,287,900 |
| latency | async | 4 | 1024 | attempted | 400,000 | 0 | 232.45 | 95 | 274 | 366 | 458 | 4,287,900 |
| latency | async | 4 | 1024 | full | 363,603 | 0 | 170.05 | 95 | 184 | 274 | 378 | 4,045,500 |
| latency | async | 8 | 1024 | accepted | 62,592 | 0 | 2,807.53 | 183 | 274 | 366 | 3,104 | 13,017,307 |
| latency | async | 8 | 1024 | attempted | 800,000 | 0 | 491.15 | 183 | 274 | 366 | 458 | 16,188,500 |
| latency | async | 8 | 1024 | full | 737,408 | 0 | 261.20 | 183 | 274 | 366 | 458 | 12,706,650 |
| latency | sync | 1 | 0 | accepted | 1,000,000 | 183 | 372.21 | 274 | 366 | 3,200 | 12,800 | 1,569,609 |
| latency | sync | 1 | 0 | attempted | 1,000,000 | 183 | 372.21 | 274 | 366 | 3,200 | 12,800 | 1,569,609 |
| latency | sync | 2 | 0 | accepted | 200,000 | 183 | 2,669.90 | 400 | 1,696 | 45,312 | 97,792 | 1,691,250 |
| latency | sync | 2 | 0 | attempted | 200,000 | 183 | 2,669.90 | 400 | 1,696 | 45,312 | 97,792 | 1,691,250 |
| latency | sync | 4 | 0 | accepted | 400,000 | 183 | 3,341.37 | 400 | 1,464 | 52,224 | 193,536 | 9,846,833 |
| latency | sync | 4 | 0 | attempted | 400,000 | 183 | 3,341.37 | 400 | 1,464 | 52,224 | 193,536 | 9,846,833 |
| latency | sync | 8 | 0 | accepted | 800,000 | 183 | 6,107.06 | 300 | 1,400 | 103,424 | 348,160 | 14,588,699 |
| latency | sync | 8 | 0 | attempted | 800,000 | 183 | 6,107.06 | 300 | 1,400 | 103,424 | 348,160 | 14,588,699 |

### Throughput, overload, and shutdown

Rates are millions of attempts or records per second. Each column is a
median of five per-run statistics. Rates on latency rows include the timing
and histogram instrumentation. The separate throughput rows omit those
per-call measurements. Capacity zero denotes the synchronous reference.

| Workload | Strategy | Producers | Capacity | Attempted M/s | Accepted M/s | Delivered M/s | Full % | Shutdown ms |
|---|---|---:|---:|---:|---:|---:|---:|---:|
| capacity | async | 1 | 16 | 8.188 | 0.769 | 0.756 | 88.86 | 0.189 |
| capacity | async | 1 | 128 | 8.085 | 1.230 | 1.213 | 83.06 | 0.119 |
| capacity | async | 1 | 1024 | 7.482 | 0.949 | 0.895 | 87.37 | 0.626 |
| capacity | async | 1 | 4096 | 7.254 | 1.378 | 1.084 | 80.19 | 3.939 |
| controlled_latency | async | 1 | 1024 | 0.577 | 0.577 | 0.577 | 0.00 | 0.211 |
| controlled_latency | sync | 1 | 0 | 2.272 | 2.272 | 2.272 | 0.00 | 0.029 |
| controlled_throughput | async | 1 | 1024 | 0.652 | 0.652 | 0.651 | 0.00 | 0.264 |
| controlled_throughput | async | 4 | 1024 | 0.720 | 0.720 | 0.720 | 0.00 | 0.302 |
| controlled_throughput | sync | 1 | 0 | 2.839 | 2.839 | 2.831 | 0.00 | 0.028 |
| controlled_throughput | sync | 4 | 0 | 1.154 | 1.154 | 1.154 | 0.00 | 0.015 |
| latency | async | 1 | 1024 | 7.828 | 0.998 | 0.993 | 85.36 | 0.627 |
| latency | async | 2 | 1024 | 9.453 | 0.928 | 0.890 | 89.39 | 0.813 |
| latency | async | 4 | 1024 | 9.663 | 0.887 | 0.874 | 90.90 | 0.969 |
| latency | async | 8 | 1024 | 10.134 | 0.868 | 0.852 | 92.18 | 1.497 |
| latency | sync | 1 | 0 | 2.431 | 2.431 | 2.430 | 0.00 | 0.034 |
| latency | sync | 2 | 0 | 0.727 | 0.727 | 0.726 | 0.00 | 0.017 |
| latency | sync | 4 | 0 | 0.891 | 0.891 | 0.891 | 0.00 | 0.015 |
| latency | sync | 8 | 0 | 1.120 | 1.120 | 1.119 | 0.00 | 0.014 |
| throughput | async | 1 | 1024 | 15.367 | 0.984 | 0.875 | 92.03 | 0.718 |
| throughput | async | 2 | 1024 | 14.569 | 1.030 | 0.927 | 93.97 | 1.203 |
| throughput | async | 4 | 1024 | 15.942 | 0.693 | 0.626 | 95.26 | 2.406 |
| throughput | async | 8 | 1024 | 15.952 | 0.916 | 0.818 | 94.13 | 3.142 |
| throughput | sync | 1 | 0 | 2.716 | 2.716 | 2.708 | 0.00 | 0.027 |
| throughput | sync | 2 | 0 | 0.755 | 0.755 | 0.755 | 0.00 | 0.018 |
| throughput | sync | 4 | 0 | 1.025 | 1.025 | 1.025 | 0.00 | 0.013 |
| throughput | sync | 8 | 0 | 1.353 | 1.353 | 1.353 | 0.00 | 0.015 |

The controlled single-producer latency workload delivered 0.577 M/s for async
and 2.272 M/s for sync. The separate controlled throughput workload delivered
0.651 M/s and 2.831 M/s respectively. Both had zero drops. Unrestricted
asynchronous throughput dropped about 92–95% of attempts. The synchronous
logger delivered more records per second in most configurations. The
two-producer unrestricted throughput exception delivered 0.927 M/s for
async versus 0.755 M/s for sync, with a 93.97% async full-drop rate. High
attempt rates therefore describe responsiveness to submissions, including
fast rejection. They cannot establish delivery capacity.

Lower successful producer-call latency was the main observed benefit.
Deferring formatting transfers work to the worker, whose service capacity
still limits sustainable delivery. Drop-newest protects the producer's
responsiveness at the cost of losing log attempts. The shared admission CAS
and RMWs may contribute to scaling limits. Their cost was not independently
isolated from oversubscription, WSL2 scheduling, and formatter and stream
costs. Bigger queues absorb bursts at the cost of memory and can increase
residence time and final draining. In this sweep, capacity 4,096 had the
highest median accepted rate and cost 360,704 bytes per producer. Capacity
128 had the highest median delivered rate. Raising capacity alone does not
raise sustained worker service capacity.

Future experiments could separately profile formatter and sink costs, evaluate
buffer sizing and batch formatting, and measure admission contention on
distinct physical cores. Any change to the gate, polling, or queue retention
would need the same shutdown and loss-accounting verification.

### Timer limits

The batched average was 24.17 ns per Timer call. One million consecutive
differences contained 692,424 zeros. The smallest observed positive
difference was 91 ns, and p50, p99, and p99.9 were 0, 92, and 274 ns.
Zero denotes equal consecutive timestamps. The controlled asynchronous
median of 92 ns is about one observed tick, so these samples cannot establish
a typical latency below that tick. No estimated timer overhead was
subtracted. Timestamp reads and histogram instrumentation can perturb short
calls. The aspirational tens-of-nanoseconds goal remains unverified.

## Final verification and README Stage 5 checklist

The latest successful local artifacts correspond to benchmark source commit
`7f61577`. This documentation and evidence update changes no implementation or
benchmark source. Release passed 205/205, Debug ASan+UBSan passed 211/211 with
leak detection, and local Debug Clang 18 TSan passed 192/192. There were zero
unexpected skips and no sanitizer reports. All six Debug pool death tests
ran in both Debug configurations. Exactly 19 allocation-counting cases were
excluded from Clang TSan, with logger, SPSC and mutex concurrency cases
retained. The sanitizer builds used benchmarks disabled, while the Release
benchmark build produced `bench_timer`, `bench_spsc`, `bench_pool`, and
`bench_logger`. Strict C++17 compiler flags were verified. CI expects 192
Clang TSan cases and 211 GCC TSan cases. GitHub's API reported that
[ThreadSanitizer run 49500070968](https://github.com/callmemuskaan11-source/cpp-library/actions/runs/49500070968)
completed successfully on `main` at `7f61577c55bad9b1d9ef0b6163f3f78669043d8f`.
This hosted result applies to the benchmark commit.

| Requirement | Status | Evidence |
|---|---|---|
| Asynchronous logger implementation | PASS | Producer captures fixed data and queues it for a background worker. |
| Fixed-size log entries | PASS | An 88-byte entry with four inline argument slots. |
| Per-thread SPSC queues and FIFO | PASS | One queue per producer and exact sequence verification. |
| Producer registration and registry | PASS | Explicit and automatic registration, stable ownership, reusable TLS lookup. |
| Background formatting | PASS | Deferred formatting and format grammar tests. |
| Background file output | PASS | Buffered real-file records verified after stop. |
| Queue overflow policy | PASS | Drop newest with deterministic full-queue tests. |
| Accurate drop accounting | PASS | Exact counts under controlled and sustained overload. |
| Flush and clean shutdown | PASS | Boundary, failure, drain, explicit stop, and destructor tests. |
| Multiple concurrent producers | PASS | Eight producers and one million accepted records. |
| Logging macros | PASS | All four levels and zero through four arguments verified. |
| TSan verification | PASS | 192 local Debug Clang TSan cases passed, with the scoped allocation exclusion. |
| Allocation-free established submission | PASS | Zero observed replacement-operator requests in tested Release and ASan+UBSan workloads. |
| Hot-path latency using LowLat histogram | PASS | Timed calls recorded in LatencyHistogram, with accepted and rejected paths separate. |
| Mutex + fprintf comparison | PASS | Validated reference, matched workloads, five repetitions per configuration. |
| README completion criterion | PASS | Hot-path latency measured and compared. |
| Aspirational tens-of-nanoseconds target | BLOCKED | The best controlled median is about one observed clock tick, leaving sub-tick typical latency unresolved. |

# Stage 6 — Consolidated benchmarks and analysis

## Methodology and headline results

The [generated results](benchmarks/benchmark_summary.md) trace each value
to a verified archive or fresh run. The generator checks the manifests and
existing validators before aggregating individual runs. Medians give each
run equal weight. The latency percentiles are medians of per-run estimates,
with no pooling across runs. Ratios divide candidate throughput by baseline
throughput and baseline duration by candidate duration. A ratio below one
favors the baseline.

| Matched workload | Baseline | Candidate | Ratio |
|---|---:|---:|---:|
| Stage 6.2 streaming SPSC, mutex + std::queue vs. V3 | 5.021 M elements/s | 220.061 M elements/s | 43.830× |
| Stage 6.2 round-trip p99, mutex + std::queue vs. V3 | 4,672 ns | 1,648 ns | 2.835× |
| Stage 4 immediate uint64_t create/destroy, new/delete vs. MemoryPool | 57.280 M pairs/s | 122.056 M pairs/s | 2.131× |
| Stage 4 same workload, amortized wall time | 17.46 ns/pair | 8.19 ns/pair | 2.131× |
| Stage 5 controlled successful-call p99, sync vs. async | 1,552 ns | 274 ns | 5.664× |
| Stage 5 controlled throughput, delivered records, sync vs. async | 2.831 M/s | 0.651 M/s | 0.230× |
| Stage 6.3 empty bracket batch cost, steady clock vs. ordered TSC | 42.076 ns/op | 32.272 ns/op | 1.304× |

Stage 6.2 is the primary SPSC comparison. Stage 3 one-way latency is kept
separate. Stage 4 and Stage 5 use their respective historical workloads.
Stage 6.3 uses its own steady-clock reference to time every batch, including
the TSC operations. These runs share an environment family, with different
measurement boundaries and instrumentation.

| Execution | Environment and placement | Measurement boundary |
|---|---|---|
| Stage 3 historical SPSC | GCC 13.3, CMake 3.28.3, Google Benchmark 1.9.1; producer CPU 0, consumer CPU 2 | Bulk stream throughput and separately timed one-way message transfer. |
| Stage 4 historical pool | Same compiler, CMake and Google Benchmark versions; one thread verified on CPU 2 | One create/destroy pair in the throughput denominator; separate split-operation and whole-pair samples. |
| Stage 5 historical logger | Same compiler, CMake and Google Benchmark versions; worker CPU 2, producer CPUs 0/1/3 | Timed producer calls; separate uninstrumented submission throughput and end-to-end delivered throughput. |
| Stage 6.2 fresh SPSC | Same compiler, CMake and Google Benchmark versions; CPUs 0 and 2 verified on separate guest cores | Bulk sequence transfer or one request/reply per sample. Both timestamps for round trip are read by the initiator. |
| Stage 6.3 fresh timer | GCC 13.3 and CMake 3.28.3; standalone executable verified on CPU 0 | Steady-clock-bracketed batches; consecutive gaps and empty brackets collected separately. |

The recorded machine was an Intel Core i7-5600U with two guest-visible
cores and four logical CPUs, Ubuntu 24.04.5 LTS and WSL2 kernel
6.18.58.1. The performance builds used C++17,
`-O3 -DNDEBUG -Wall -Wextra -Wpedantic -Werror`, with sanitizers disabled.
The archive retains the historical benchmark contexts and the fresh
manifests include actual compile and link commands. The logger used ext4
temporary files and different default buffers: a 4,096-byte stdio buffer
in the probe and an 8,192-byte libstdc++ file-buffer default. The other
measurements do not have that file-output workload. Warm-up and named
repetitions follow each workload's own protocol. No host frequency or
turbo settings were changed, and the guest exposed no readable controls
in the fresh runs.

## SPSC throughput and latency

The ring reserves fixed inline storage. A power-of-two capacity permits a
mask for the storage slot, while unsigned logical head and tail indices
advance and wrap under modular arithmetic. The producer and consumer each
use relaxed access to their own index. Release publication of a produced
slot pairs with the consumer's acquire before it reads or destroys that
slot. The consumer in turn releases a reclaimed slot, which the producer
acquires before reuse. This separates slot lifetime and handoff from
physical wraparound.

V2 separates index cache lines, which can keep writes to one index from
invalidating a line containing the other's index. V3 also caches the remote
index on the local side and refreshes it when a cached boundary would
otherwise indicate full or empty. A producer or consumer can therefore
transfer several values without reloading that remote index. These are
implementation mechanisms; no hardware counters in this measurement
isolated misses, invalidations, or coherence traffic.

The fresh run verified 250 million transfers and 25 million round trips.
V2 throughput was 81.082 M/s versus V1's 72.703 M/s, an 11.5% increase.
Its round-trip median rose from 458 to 548 ns. V3 reached 220.061 M/s,
2.71× V2, and reduced V2's round-trip p50 from 548 to 366 ns and p99.9
from 14,912 to 11,776 ns. All three SPSC versions recorded the same
1,648 ns median p99. The streaming workload can use a prefix of published
slots before refreshing the remote index. The ping-pong workload permits
only one outstanding request and must hand off in both directions every
time. A change that helps steady streaming need not improve that handshake
or its scheduling tails. Variation between the five runs is visible in
the generated minimum and maximum columns.

Both references lock a mutex per operation. The mutex ring keeps inline
preallocated slots; the bounded std::queue uses its default deque and can
manage dynamic storage during the run. Their fresh medians were 5.632 and
5.021 M/s respectively, while their round-trip p50 values were 1,736 and
1,712 ns. Neither the lock cost nor deque storage cost was independently
isolated. V1, V2, V3, and mutex ring used 8,208, 8,320, 8,320, and 8,248
inline bytes at capacity 1,024. The std::queue reference's 120 inline
bytes include a 40-byte mutex and 80-byte deque object and exclude
dynamic storage and allocator overhead. A ping-pong pair contains two
queue objects.

## Memory pool throughput and operation timings

The pool reserves contiguous slots and reuses each free slot's storage for
an intrusive free-list link. Release create/destroy takes constant work in
the pool to pop or return one slot. Construction and destruction run in
place and still incur the element's own work. The established slot path
needs no general-purpose allocator request from the pool itself. Debug
checks validate ownership and occupancy. The ownership contract is
single-threaded, so these measurements neither include nor establish
performance under allocator contention. Contiguous reuse can improve
locality, but the benchmark did not isolate it. The heap baselines can
reuse allocator caches; an individual new/delete pair need not enter the
kernel or acquire a global lock.

The matched immediate uint64_t workload measured 122.056, 57.280 and
59.608 million pairs/s for pool, new/delete and std::allocator. The pool's
8.19 ns/pair versus new/delete's 17.46 ns/pair is an aggregate wall-time
cost. The pool led new/delete in all five workloads, with its largest
measured ratio, 3.330×, at batch 128. The [summary](benchmarks/benchmark_summary.md)
includes batch 16, 128 and 1,024, the 64-byte payload, and independent
allocate/construct, destroy/deallocate and whole-pair distributions.

Split-operation p50 was zero and p99 was 94 ns for all three strategies.
Complete-pair p99 was also 94 ns for all three, with p99.9 of 94 ns for
the pool, 187 ns for new/delete and 94 ns for std::allocator. With the
independent timer check reporting 94 ns at p99 and p99.9, these quantized
observations do not establish individual-operation tail superiority.
Fewer allocation requests reduced measured aggregate work for these
payloads, while construction, destruction, clock reads and scheduling
still affect individual tails.

Release and ASan+UBSan observed zero replacement-operator requests for
one million allocation-free uint64_t create/destroy pairs. The
element-owned positive case observed one acquisition and one release.
That test demonstrates the pool's established slot behavior within the
instrumented scope and leaves room for a user element to allocate. The
1,024-slot pools reserve 8,336 bytes for the eight-byte payload and 65,680
bytes for the 64-byte payload. That fixed reservation and exhaustion
policy are costs of predictable slot reuse.

## Asynchronous logger call cost and delivery

Stage 5 verified 130 runs, 56 million measured attempts, and 36,508,973
deliveries. The worker performs deferred formatting and writes to the
file. A first registration creates one producer-owned SPSC queue and
establishes a thread-local identity lookup; an established call bypasses
registry locking. The tracked producer path recorded zero replacement
allocation and deallocation requests for a million accepted single-producer
entries and 400,000 accepted entries across four producers. The tracker
does not cover direct malloc/free or worker-side work. Each submission
still shares the admission CAS and release RMW, and the worker visits up
to 64 records per queue before moving on. The benchmark did not isolate
the gate's contribution to scaling.

The controlled single-producer workload used 256-attempt bursts and
flushed between bursts outside call timing. Both strategies delivered
every record. Async mean/p50/p90/p99/p99.9 were 108.99/92/183/274/732 ns;
sync measured 384.92/274/458/1,552/13,440 ns. Async successful calls
returned sooner in this comparison. Acceptance means queued for the async
logger and buffered submission for the sync reference. Neither is a
measure of elapsed time to delivery or physical durability. Deferring
formatting moves work to the worker, whose service rate still limits
sustainable output. The formatters and buffering differ as well.

For the same controlled latency workload, async delivered 0.577 M/s and
sync 2.272 M/s. For the independent controlled throughput workload they
delivered 0.651 and 2.831 M/s, respectively, with zero drops. In the
unrestricted throughput runs the async full rate ranged from 92.03% to
95.26%. The two-producer configuration was a delivery-rate exception
(0.927 M/s async versus 0.755 M/s sync), with 93.97% async full rejection.
Most configurations favored sync delivery. Drop-newest lets the producer
return promptly when the worker cannot keep up, at the cost of recording
fewer entries. It also changes which calls appear in successful-call
latency distributions. Counting failed attempts as delivered work would
overstate throughput.

Queues of 16, 128, 1,024 and 4,096 entries use 1,664, 11,520, 90,368 and
360,704 bytes per producer state. In the capacity sweep, 4,096 reduced
drops to 80.19% and raised accepted rate to 1.378 M/s, but shutdown took
3.939 ms versus 0.626 ms at 1,024. The 128-slot case delivered 1.213 M/s,
above the 4,096-slot case's 1.084 M/s. More slots can absorb a burst and
increase the backlog that must later drain. They do not make the consumer
faster. The four- and eight-producer placements oversubscribed the three
producer CPUs, and the worker had its own guest CPU. Producer queues and
TLS metadata can accumulate with short-lived threads under the current
lifetime rules. These factors limit extrapolation to other deployments.

## Timer overhead and calibration

The standalone comparison verified guest CPU 0, 120 batches, and 30
million timestamp-gap or empty-bracket samples. CPUID reported RDTSC,
RDTSCP, SSE2 and a hypervisor, without invariant TSC or usable frequency
leaves. Linux exposed `constant_tsc` and `tsc_known_freq` but no
`nonstop_tsc` in the recorded flags, and user-mode TSC reads were
permitted. This is a virtualized TSC environment. The OS labels do not
guarantee that its tick rate against the guest reference stays stable.

Raw RDTSC is not serializing. The Intel ordered read uses
LFENCE/RDTSC/LFENCE. The ordered end uses RDTSCP/LFENCE. RDTSCP waits for
earlier instructions and loads before reading the counter and AUX; the
following LFENCE holds later execution. These sequences do not establish
global visibility of prior stores. The compiler memory clobber prevents
memory motion by the compiler and does not act as a hardware fence.
AUX was used as a consistency check alongside verified CPU placement.
It is OS-programmed and not a universal CPU index.

The independently timed median batch costs were 20.858 ns for steady
clock, 7.413 ns for raw RDTSC, 13.801 ns for ordered RDTSC and 17.074 ns
for ordered RDTSCP. Whole brackets cost 42.076 ns steady and 32.272 ns
ordered TSC. The raw read's lower cost comes with weaker ordering, and
neither single-read cost measures the complete bracket. The table's
nanoseconds come from the steady-clock outer interval, so those overhead
comparisons remain valid without calibrated TSC conversion.

Calibration used five roughly 120 ms intervals before and after the run.
The reference endpoint is the midpoint of steady-clock timestamps around
each TSC read. Comparing actual reference durations with raw tick
differences produced median apparent rates of 2.740180065 GHz before
and 2.802854117 GHz after. The 2.287% combined spread exceeded the
0.5% criterion. TSC ticks remain raw ticks in gap and bracket
distributions, and conversion into nanoseconds is blocked for this run.
TSC ticks are not core execution cycles. The raw values distinguished
successive reads that often tied in steady clock, but there is no verified
resolution advantage in common time units. Earlier measurements are
unchanged. The production Timer retains its portable steady-clock
semantics and the logger latency target remains unresolved.

## Histogram accuracy and measurement uncertainty

LatencyHistogram has fixed storage for 7,424 counters. It records
0–255 exactly and groups larger values into 128 sub-buckets per power of
two. A fixed-step bucket computation, one bucket update and constant
aggregate work let `record()` run without allocating. The total count
saturates, additional samples are ignored at saturation, the sum uses
two unsigned words with carry, and an overflowing merge is rejected
before any state changes. A valid merge combines bucket frequencies and
exact aggregates. Percentiles scan cumulative counts to find a nearest
rank and return the selected bucket's lower bound, clamped to the
recorded minimum. The established grouped-value approximation is below
0.78125% at the selected rank; floating-point rank rounding can separately
change which rank is selected. Stage 2 verified boundaries, known and
seeded distributions, merge and self-merge, and saturation. There is no
standalone histogram throughput benchmark in this evidence.

Bucket error applies to measured samples. Timer granularity, bracket
cost, scheduling, and instrumentation change those samples before the
histogram sees them. A zero says that two readings tied; it is not a
zero-cost operation. p99 and p99.9 matter because occasional delays can
consume the time budget even when the median is small. In this guest,
scheduling interruptions, oversubscription and coarse reads can shape
those tails, and guest affinity does not reserve host cores. Neither
histogram precision nor affinity removes that uncertainty.

## Engineering trade-offs and lessons

The benchmark results describe the given workloads. Streaming throughput,
a single handoff, a successful producer call, and a delivered output are
different boundaries. Keeping them separate shows where a change removes
work, where it amortizes coordination, and where it transfers work across
threads. The fixed-capacity choices reserve more memory up front and make
backpressure explicit. They also limit capacity and can retain memory for
rare peaks. Debug checks and sanitizer coverage increase confidence in
the tested operations without proving all possible executions or giving
a production latency guarantee.

| Priority | Observed limitation | Investigation and possible effect | Validation |
|---|---|---|---|
| 1 | Async formatted delivery lagged sync in most runs. | Profile the worker and compare faster numeric formatting such as to_chars and batched file writes. They could reduce work per record. | Match payload formatting and buffering; compare output correctness, successful-call tails, delivery, and drain time at equal acceptance. |
| 2 | Logger concurrency shares an admission RMW and observed tail behavior depends on placement. | Measure contention, then investigate reducing shared admission traffic while preserving shutdown ordering. | Use equal-affinity 1/2/4/8-producer runs, contention counters where available, and shutdown stress plus TSan. |
| 3 | Larger queues increased memory and sometimes drain time; short-lived producers retain their states. | Tune queue sizes against observed bursts and investigate safe producer-state reclamation after last use. | Measure zero-drop and saturation workloads, queue residence, retained memory, drain time, and reclamation races. |
| 4 | Guest scheduling and differing cache behavior obscure causes. | Repeat on native Linux and collect hardware counters for cache misses, coherence where supported, and scheduling. | Hold workload and placement fixed and match versions across runs; compare counters and run-level distributions. |
| 5 | WSL2 calibration drift blocked TSC conversion. | Calibrate on a suitable native environment and check pre/post stability against the portable clock. | Repeat the pinned long-interval calibration and controlled intervals; only then compare timing resolution in common units. |

The [benchmark inventory](benchmarks/benchmark_inventory.md) records the
verified evidence, current workflow status, and the remaining Stage 6.5
archival and closeout work.

## Stage 6.5 closeout

All mandatory Stage 6 README requirements passed. The
[consolidated results](benchmarks/benchmark_summary.md) and analysis above
explain the observed gains and trade-offs using actual measurements.
Permanent repository evidence is in [Stage 6.2](benchmarks/stage62/) and
[Stage 6.3](benchmarks/stage63/). The original Stage 3–5 archive and its
13 hashes are unchanged. Current archive manifests and preserved source-run
manifests serve different scopes. The latter continue to describe the
original files byte for byte, including the externally stored raw stream.

| README benchmark or method | Status | Verified evidence |
|---|---|---|
| SPSC throughput for V1, V2, V3, and mutex + std::queue | PASS | The mutex ring is a fifth strategy. Five repetitions per strategy account for 250 million transfers. |
| SPSC round-trip latency | PASS | Five repetitions per strategy account for 25 million completed request/reply exchanges. Stage 3 one-way results retain their original label. |
| Pool versus new/delete and std::allocator | PASS | The Stage 4 archive contains matched immediate and batched workloads, plus separate latency distributions. |
| Logger producer latency versus synchronous mutex + fprintf | PASS | The Stage 5 archive distinguishes accepted and rejected calls, drop rate, and delivered throughput. |
| steady_clock versus RDTSC overhead | PASS | Stage 6.3 verified 120 steady-reference overhead batches and 30 million native gap or bracket samples. |
| Optimized Release measurements with affinity, warm-up and repetitions | PASS | Benchmark execution records include compiler and linker commands, no performance sanitizers, verified guest affinity where supported, and workload iteration counts. |
| CPU, compiler and flags; medians and tail percentiles | PASS | Historical metadata is documented with the component evidence; fresh runs retain environment and build metadata. |
| Consolidated results and explanation of why each optimization helped or did not | PASS | Regenerated tables match the reviewed results, including slower or less productive workloads. |

SPSC V3 reached 220.061 M elements/s versus 5.021 M/s for mutex +
std::queue, and 1,648 ns round-trip p99 versus 4,672 ns. Pool immediate
create/destroy throughput was 122.056 versus 57.280 M pairs/s for
new/delete. The async logger reduced controlled successful-call p99 from
1,552 to 274 ns and p99.9 from 13,440 to 732 ns; delivered throughput in
the separate controlled throughput workload was 0.651 versus 2.831 M
records/s. The empty steady-clock and ordered TSC brackets measured
42.076 and 32.272 ns/op in independently reference-timed batches.
These differences describe their respective measurement boundaries.
Moving work to another thread can reduce the caller's cost while
increasing the work or backlog that determines delivery.

Fresh tables can be regenerated without the large sample stream:

```bash
python3 lowlat/docs/benchmarks/verify_evidence.py
python3 lowlat/scripts/benchmark_summary.py
```

The [archive verification guide](benchmarks/README.md#stage-6-archive-verification)
includes the lossless extraction and original-manifest checks, full
sample verification, and commands for reproducing each workload. Fresh
measurements can differ with hardware, scheduling, virtualization and
runtime conditions.

The Stage 6.3 raw stream was restored byte for byte from the locally
prepared gzip asset. Its original 240,000,000 bytes compressed to
2,465,987 bytes. The original raw checksum, sample count and all
derived raw distributions passed verification after extraction. The
repository retains both the original digest and the gzip asset digest.
The raw stream and gzip asset stay outside regular Git storage.
**External upload remains PENDING.**

Existing regression artifacts were revalidated on unchanged production,
benchmark and test source. Release passed 214/214, ASan+UBSan passed
220/220 with leak detection, and local Clang 18 TSan passed 201/201.
Six Debug pool death tests and 19 intentional Clang allocation-test
exclusions matched the inventories. GCC TSan expects 220 tests.
Hosted TSan passed on [Stage 6.2 at cb27f6a](https://github.com/callmemuskaan11-source/cpp-library/actions/runs/49507120720)
and [Stage 6.3 at a3965ce](https://github.com/callmemuskaan11-source/cpp-library/actions/runs/49512544468).
Step 6.5 did not rerun performance or sanitizer suites.

| Additional goal or environment control | Status |
|---|---|
| Calibrated TSC duration conversion | BLOCKED on the measured WSL2 guest. The 2.287% pre/post spread exceeded the 0.5% criterion. Raw gaps stay in ticks. |
| Turbo and frequency-scaling control | Unavailable in the measured guest. Verified guest affinity does not reserve host cores. |
| Aspirational tens-of-nanoseconds logger target | Unverified at the observed clock resolution. |
| Publication of the external gzip asset | PENDING. Verified local restoration is complete. |
