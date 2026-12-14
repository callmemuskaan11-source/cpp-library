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
