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
