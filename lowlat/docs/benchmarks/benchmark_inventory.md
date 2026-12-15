# Stage 6.1 benchmark inventory

The audit began on `main` at `ec34aa90d37da3cfa92b4e38691930fddbe35b79`
with a clean working tree. That commit contains the finished Stage 5
documentation. The previous implementation and benchmark commit is
`7f61577`. Existing execution instructions are in the corresponding
[design notes](../design_notes.md). The [reproduction guide](README.md)
documents the unified wrapper and native commands.

## Original Stage 6 requirements

| Requirement from the repository README | Status | Current evidence or gap |
|---|---|---|
| SPSC throughput for V1, V2, V3 and a mutex baseline | PARTIALLY COMPLETE | All four variants have throughput measurements, but the mutex variant is a fixed-capacity ring. The requested `std::mutex` + `std::queue` comparison is missing. |
| SPSC round-trip latency for V1, V2, V3 and the requested baseline | MISSING | The current benchmark times a one-way transfer. It has no return leg or acknowledgment timed by the origin. |
| MemoryPool versus new/delete versus std::allocator | COMPLETE | Matched payloads, immediate and batched workloads, amortized throughput costs and separate latency distributions. |
| Logger hot-path latency versus synchronous logger | COMPLETE | Real-file comparison against mutex + fprintf, including accepted and full-rejection distributions and separate delivery throughput. |
| steady_clock versus rdtsc overhead | PARTIALLY COMPLETE | Batched steady-clock and consecutive-read measurements exist. The RDTSC side and direct comparison are missing. |
| Release optimization | COMPLETE | The archived build flags are documented, and the runner checks the fresh compile and link commands. |
| Thread pinning | COMPLETE | Historical measurements used verified benchmark-specific affinities for SPSC, pool and logger, and an explicit CPU mask for the Stage 1 timer run. The timer executable itself inherits its mask. |
| Disable turbo and frequency scaling if possible | BLOCKED | WSL2 guest controls available to this run do not establish or control host turbo and governor settings. The runner observes visible settings without changing them. |
| Warm-up and multiple measured iterations | COMPLETE | Every executable has a native warm-up and repeated workload. The wrapper leaves that methodology intact. |
| Median and tail percentiles | COMPLETE | Archived latency distributions include tail percentiles. The timer's batch statistics and timestamp-gap percentiles describe different quantities. |
| CPU model, compiler version, and flags with every result | PARTIALLY COMPLETE | Historical context is split between native outputs, the design notes, and logger JSON. The old standalone timer emits no environment metadata. Fresh runs capture the available common metadata alongside native results. |
| Reproduce statistical summaries from archived evidence | COMPLETE | The Stage 3–5 archives retain named runs, and CSV/JSON agreement and report regeneration are checked. The Stage 1 timer summary in design notes has no standalone per-run archive in this directory. |
| Consolidated explanation of why each optimization helped or did not | PARTIALLY COMPLETE | Component explanations exist. The consolidated Stage 6 comparison and the missing workloads remain pending. |

## Workloads and preserved results

| Executable | Boundary and comparison | Evidence | Reproduction |
|---|---|---|---|
| Timer | `Timer::now_ns()` wraps steady_clock. Sequence of one million calls bracketed by two timestamps; a separate timestamp-gap loop. The compiler barrier emits no hardware fence. | Stage 1 design notes report a 38.037 ns/call median. [Pool timer check](pool_timer.txt) gives 20.814 ns/call median for its recorded environment. [Logger timer check](logger_timer.txt) gives a 24.17 ns/call batch average and a 91 ns smallest observed positive gap. | `lowlat/scripts/run_benchmarks.sh --timeout 15 timer` |
| SPSC | Capacity 1,024. V1 baseline, padded V2, cached-index V3, and mutex ring. The throughput clock brackets the measured transfer; the timestamped payload starts at the successful push attempt and ends at the successful pop. | [Raw JSON](spsc_runs.json), [throughput](spsc_throughput.csv), [latency](spsc_latency.csv). Twenty throughput and twenty latency runs. | `lowlat/scripts/run_benchmarks.sh --timeout 600 spsc` |
| Pool | Create/destroy wall-clock pairs for all three allocators. Separate timestamped distributions for allocation, deallocation, and complete pairs; construction, warm-up and reporting outside measured intervals. | [Raw JSON](pool_runs.json), [throughput](pool_throughput.csv), [latency](pool_latency.csv), [report script](pool_report.py). 105 measured runs, with 75 throughput and 45 latency metric rows. | `lowlat/scripts/run_benchmarks.sh --timeout 180 pool` |
| Logger | Submission wraps one caller operation. Untimed throughput ends with producers finished. Verified delivery includes final drain, flush and close. Async uses deferred formatting; sync formats fixed numeric payloads in one mutex-protected fprintf. | [Raw and metadata JSON](logger_runs.json), [throughput](logger_throughput.csv), [latency](logger_latency.csv), [report script](logger_report.py). 130 runs, 56 million measured attempts and 36,508,973 verified deliveries. | `lowlat/scripts/run_benchmarks.sh --timeout 900 logger` |

SPSC throughput medians were **5.112, 67.024, 74.478, and 146.543 M/s**
for mutex ring, V1, V2 and V3. Their one-way p99 medians were **442,368,
87,552, 95,744, and 89,088 ns**. Cached indices improved throughput in this
setup while V1 had a slightly lower measured p99. The 8-byte throughput
payload, 16-byte timed payload, and guest thread scheduling limit
comparisons across the two workloads. The mutex reference has a ring layout
and fixed capacity, so these numbers cannot stand in for a std::queue
comparison.

The pool's immediate uint64 workload achieved **122.056 million pairs/s**,
**8.19 amortized ns/pair**, and **2.131×** versus new/delete. The maximum
measured speedup versus new/delete was **3.330×**. The amortized cost is a
throughput statistic, and the independent per-operation distributions are
partly clock-resolution limited.

The controlled zero-drop logger p50/p99/p99.9 were **92/274/732 ns async**
and **274/1,552/13,440 ns sync**. Controlled single-producer throughput
delivered **0.651 M/s async versus 2.831 M/s sync**. Unrestricted async
throughput dropped about **92–95%** of attempts. Its short accepted-call
latency does not imply greater delivery capacity. Actual formatter,
buffering, queueing, guest scheduling, and worker availability all affect
the comparison. The 92 ns controlled median was about one observed timer
step. The aspirational latency target remains unverified.

## Integrity and verification

[SHA256SUMS](SHA256SUMS) freezes all 13 pre-existing evidence files and
report scripts. The [archive verifier](verify_evidence.py) matched every
hash and checked the run-level data against the CSVs and reporting scripts.
SPSC warm-up is identified in JSON context, pool warm-up and measured
pairs are separate fields, and logger warm-up and measured counts are
separate columns. SPSC and pool archived JSON contain only successful
named runs and no benchmark error entries. The logger records rows after
output verification and its verifier checks the complete run inventory,
accepted/delivered/full counts and sample counts. The pool timer text
retains batch totals, but its raw consecutive timestamp gaps were not
archived, so their percentiles cannot be independently regenerated.

All four benchmark executables linked in the runner's Release build-only
check. Existing successful regression artifacts on the unchanged source
cover Release 205/205, ASan+UBSan 211/211, and local Clang TSan 192/192,
with six Debug-only death tests and 19 allocation cases excluded from Clang
TSan. The sanitizer builds had benchmarks disabled. CI expects 192 Clang
and 211 GCC TSan tests. This step revalidated the existing artifacts and
did not repeat the regression suites.

Runner verification was performed from outside the repository, with spaces
in the results path. An all-target build-only run linked the four
executables. Two timer runs completed with separate manifests and median
batch costs of 22.198 and 22.230 ns/call. A full pool run completed 105
native JSON cases, verified pinning on guest CPU 0, and passed the existing
pool report validator. Invalid SPSC affinity exited 1, and a one-second
SPSC timeout exited 124. Both runs retained logs and incomplete status.
Valid and incomplete result manifests verified. Invalid parallelism and
choosing the historical archive as the results root were rejected before
a run directory was created. Full SPSC, full logger, the all-target
measurement sequence, and a build directory containing spaces were outside
this smoke verification. The WSL2 guest exposed CPUs 0–3 and no readable
guest governor or turbo controls.

## Deferred work

- **6.2 — SPSC references and round trip.** Add the distinct
  mutex + std::queue comparison and a true request/return measurement,
  with their own identities and archived evidence.
- **6.3 — Clock comparison.** Add steady_clock versus RDTSC, defining
  serialization, migration handling and the cycles-to-time methodology.
- **6.4 — Consolidated analysis.** Compare like-for-like measured workloads
  across the completed suite and document benefits, regressions and limits.
- **6.5 — Final verification and documentation.** Verify the added
  workloads and archives and close the Stage 6 README checklist.
