# Stage 6 benchmark inventory

The audit began on `main` at `ec34aa90d37da3cfa92b4e38691930fddbe35b79`
with a clean working tree. That commit contains the finished Stage 5
documentation. The previous implementation and benchmark commit is
`7f61577`. Existing execution instructions are in the corresponding
[design notes](../design_notes.md). The [reproduction guide](README.md)
documents the unified wrapper and native commands.

## Original Stage 6 requirements

| Requirement from the repository README | Status | Current evidence or gap |
|---|---|---|
| SPSC throughput for V1, V2, V3 and a mutex baseline | COMPLETE | Stage 6.2 measured all five strategies, including the requested bounded `std::mutex` + `std::queue` reference and the existing mutex ring. |
| SPSC round-trip latency for V1, V2, V3 and the requested baseline | COMPLETE | Stage 6.2 times one initiating-thread request/response exchange through two queues. Historical Stage 3 latency is one-way. |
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

## Historical archive integrity and Step 6.1 verification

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
TSan. The sanitizer builds had benchmarks disabled. At Step 6.1 CI expected
192 Clang and 211 GCC TSan tests. Step 6.1 revalidated the existing artifacts and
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

## Stage 6.2 fresh SPSC comparison

The additional reference uses a default `std::queue<uint64_t>` backed by
`std::deque`, with one mutex and a logical capacity of 1,024. Lock acquisition
may block. Deque storage may allocate and release memory during use.
Its 120-byte inline footprint includes a 40-byte mutex and an 80-byte
container object. Dynamic storage and allocator overhead are additional.
The rings preallocate their slots inline.

The separate `spsc_stage62` runner selection preserves the historical
four-strategy workload and its archive. Capacity, payload, affinity, and
retry policy are common to all five strategies. A full or empty result is
retried, with a deadline check and yield every 256 failed operations.
Throughput checks each consumed sequence in a 10-million-transfer run
without per-element timestamps. Ping-pong uses two independent queues and
one outstanding request, checking the sequence both on the responder and on
the initiator before the end timestamp. Each run warms up with 100,000
operations. Warm-up and measured ping-pong sequences do not overlap.
The initiator records exactly one million samples per measured run.
The coordinator releases both workers per phase; either worker can request
cancellation, and both are joined on failure. The harness allocates no
memory in its timed loops. Five runs rotate strategy order.

| Queue | Min / median / max M transfers/s | Amortized ns/element | Median throughput / std::queue | Median p50 / p90 / p99 / p99.9 round trip, ns | Inline bytes / alignment |
|---|---:|---:|---:|---:|---:|
| V1 | 64.457 / 72.703 / 86.684 | 13.755 | 14.480× | 458 / 1,368 / 1,648 / 14,720 | 8,208 / 8 |
| V2 | 38.817 / 81.082 / 82.713 | 12.333 | 16.149× | 548 / 1,192 / 1,648 / 14,912 | 8,320 / 64 |
| V3 | 102.176 / 220.061 / 249.477 | 4.544 | 43.830× | 366 / 1,280 / 1,648 / 11,776 | 8,320 / 64 |
| Mutex ring | 5.115 / 5.632 / 5.871 | 177.571 | 1.122× | 1,736 / 2,960 / 4,736 / 50,944 | 8,248 / 8 |
| Mutex + std::queue | 3.442 / 5.021 / 5.349 | 199.172 | 1.000× | 1,712 / 2,992 / 4,672 / 46,848 | 120 / 8 |

Amortized throughput cost divides wall time by transfers. Round-trip
percentiles are medians of per-run histogram percentiles. They describe
complete request/reply exchanges and have no one-way conversion. V2
improved median throughput by 11.5% over V1 while increasing p50
round-trip latency. V3 improved median throughput by 2.71× over V2 and
reduced p50 and p99.9 latency. All three SPSC p99 medians were equal.
One outstanding request caps occupancy at one element per queue and limits
opportunities to amortize synchronization across a stream. Atomic
publication and cache-line movement can affect each leg, and each mutex
operation acquires a lock. WSL2 guest and host scheduling can widen tails.
This experiment does not isolate cache misses, coherence traffic, false
sharing, or allocation cost.

The Release run used GCC 13.3, CMake 3.28.3, Google Benchmark 1.9.1, glibc
2.39, and `-O3 -DNDEBUG -std=c++17 -Wall -Wextra -Wpedantic -Werror`
without sanitizers. The Ubuntu 24.04.5 LTS WSL2 guest ran kernel 6.18.58.1
on an Intel Core i7-5600U, with two guest cores and four logical CPUs.
Both measured threads verified affinity on different guest cores (CPUs 0
and 2). Guest affinity does not isolate host cores. The CPU 0 sanity check
measured a 21.116 ns batched call average and one million consecutive gaps,
with 782,700 zero gaps, 91 ns minimum positive gap, and p50/p99/p99.9 of
0/92/92 ns. Equal reads produce a zero gap. No overhead was subtracted.

Reproduce via `lowlat/scripts/run_benchmarks.sh --timeout 600 spsc_stage62`.
The completed fresh run is `/tmp/lowlat-stage62/fresh-20261215T090655Z-IjmoFXJn`.
It contains `spsc_stage62_runs.json`, `spsc_stage62_throughput.csv`,
`spsc_stage62_roundtrip.csv`, `spsc_stage62_timer.txt`, launch and execution
logs, environment metadata, and `SHA256SUMS`. The report script at
[lowlat/scripts/spsc_stage62_report.py](../../scripts/spsc_stage62_report.py)
checks the individual counts, rotated order, and raw-to-CSV agreement.
This fresh evidence has not been promoted to the historical archive.

Stage 6.2 adds four queue tests, including a one-million-element FIFO
stress case with a 120-second CTest timeout. Release passed 209/209,
Debug ASan+UBSan passed 215/215 with leak detection, and local Clang 18 TSan
passed 196/196. There were zero unexpected skips or sanitizer reports.
The six Debug pool death cases and 19 Clang allocation-test exclusions
are preserved. Separate ASan+UBSan and Clang TSan smoke builds each passed
the forced deadline check and all five 10,000-sample ping-pong workloads.
Their timings are outside the Release tables. The workflow verifier now
expects 196 Clang and 215 GCC cases and requires the new FIFO stress case.
Both verifier branches were checked, using the ASan+UBSan inventory as
the GCC branch fixture. Hosted CI for the update remains pending.

## Deferred work

- **6.3 — Clock comparison.** Add steady_clock versus RDTSC, defining
  serialization, migration handling and the cycles-to-time methodology.
- **6.4 — Consolidated analysis.** Compare like-for-like measured workloads
  across the completed suite and document benefits, regressions and limits.
- **6.5 — Final verification and documentation.** Verify the added
  workloads and archives and close the Stage 6 README checklist.
