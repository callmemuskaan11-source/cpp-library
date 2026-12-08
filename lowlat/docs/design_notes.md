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
| Debug, TSan | Passed. Thread sanitizer flag confirmed at compile and link time. | Blocked. Discovery stopped before either test body ran. |

Both passing runs executed `SmokeTest.Addition` and
`CommonTest.CacheLineSizeIs64Bytes`.

## TSan runtime diagnosis

A standalone `int main() { return 0; }` compiled with GCC and
`-std=c++17 -g -fsanitize=thread -fno-omit-frame-pointer` failed outside the
sandbox with `FATAL: ThreadSanitizer: unexpected memory mapping 0x5eeda50e5000-0x5eeda50e6000`
and exited with code 66. The LowLat retry failed during discovery with
`FATAL: ThreadSanitizer: unexpected memory mapping 0x60d11b4da000-0x60d11b4e3000`.
The test executable returned 66 and CTest returned 8.

The standalone reproduction establishes that the installed TSan runtime fails
on this host independently of LowLat and GoogleTest. The runtime rejects the
process memory layout during initialization. The specific host setting behind
that layout remains unconfirmed. TSan execution is still blocked, and Clang
verification remains unavailable on this host. No system settings were changed.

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
