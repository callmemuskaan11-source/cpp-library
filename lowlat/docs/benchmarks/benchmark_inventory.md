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
| steady_clock versus rdtsc overhead | COMPLETE | Stage 6.3 measured batched overhead against the same steady-clock reference. Tick-to-nanosecond gap and bracket conversion is **BLOCKED** on this guest by pre/post calibration drift. |
| Release optimization | COMPLETE | The archived build flags are documented, and the runner checks the fresh compile and link commands. |
| Thread pinning | COMPLETE | Historical measurements used verified benchmark-specific affinities for SPSC, pool and logger, and an explicit CPU mask for the Stage 1 timer run. The timer executable itself inherits its mask. |
| Disable turbo and frequency scaling if possible | BLOCKED | WSL2 guest controls available to this run do not establish or control host turbo and governor settings. The runner observes visible settings without changing them. |
| Warm-up and multiple measured iterations | COMPLETE | Every executable has a native warm-up and repeated workload. The wrapper leaves that methodology intact. |
| Median and tail percentiles | COMPLETE | Archived latency distributions include tail percentiles. The timer's batch statistics and timestamp-gap percentiles describe different quantities. |
| CPU model, compiler version, and flags with every result | PARTIALLY COMPLETE | Historical context is split between native outputs, the design notes, and logger JSON. The old standalone timer emits no environment metadata. Fresh runs capture the available common metadata alongside native results. |
| Reproduce statistical summaries from archived evidence | COMPLETE | The Stage 3–5 archives retain named runs, and CSV/JSON agreement and report regeneration are checked. The Stage 1 timer summary in design notes has no standalone per-run archive in this directory. |
| Consolidated explanation of why each optimization helped or did not | COMPLETE | The [generated summary](benchmark_summary.md) and Stage 6 design notes analyze the verified workloads and limits. |
| Repository-resident Stage 6 evidence | COMPLETE | Successful run summaries, metadata, logs, and manifests are archived in [stage62](stage62/) and [stage63](stage63/). |
| External Stage 6.3 raw asset publication | PENDING | Lossless gzip asset prepared and restoration verified locally. |
| Stage 6 final closeout | COMPLETE | Mandatory comparisons and analysis verified. Publication of the additional raw asset remains pending. |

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
This fresh evidence is now preserved separately in [stage62](stage62/).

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
the GCC branch fixture. Hosted CI later passed for this commit. [Step 6.2 TSan run](https://github.com/callmemuskaan11-source/cpp-library/actions/runs/49507120720)

## Stage 6.3 steady_clock versus TSC

The opt-in `timer_stage63` runner selection builds `bench_timer_stage63`.
The original `timer` selection retains its existing executable and workload.
See the [reproduction guide](README.md#stage-63-timer-comparison) for argv and
artifact details.

The measured guest was Ubuntu 24.04.5 LTS under Microsoft WSL2 kernel
6.18.58.1 on an Intel Core i7-5600U, with two guest cores and four logical CPUs.
The benchmark restricted and verified its affinity to logical CPU 0. CPUID reported RDTSC, RDTSCP, SSE2 and a hypervisor, but no invariant
TSC bit or usable frequency values from leaves 0x15 or 0x16. Linux exposed
`tsc`, `rdtscp`, `constant_tsc` and `tsc_known_freq`; it did not expose
`nonstop_tsc` in the captured flags. These Linux labels are distinct from
architectural CPUID bits. Linux `PR_GET_TSC` allowed user reads, and the
observed RDTSCP auxiliary value was 0 on CPU 0. Linux programs TSC_AUX with
CPU identity information, potentially including a node field. The benchmark
checks equality with the initial reading and verifies the actual CPU
separately; it does not interpret AUX as a universal CPU number. Guest
affinity does not reserve a physical core on the host. The guest clocksource
observed during investigation was `hyperv_clocksource_tsc_page`.

Plain RDTSC reads a virtualized timestamp counter without serializing the
pipeline. An asm memory clobber limits compiler motion; hardware still may
execute independent instructions around the raw read. On Intel the ordered
read and bracket start use LFENCE/RDTSC/LFENCE, which orders prior instruction
execution and loads at the read and keeps later execution behind it. RDTSCP
waits for preceding instructions and loads before reading ticks and AUX;
the benchmark adds a following LFENCE to hold later execution. Neither
sequence claims global visibility of earlier stores. The helper uses these
Intel semantics only after capability and Linux permission checks. Builds
on other architectures or unsupported configurations avoid executing the
instructions. Disassembly confirmed the raw read, both fenced sequences,
and the start/end instruction pairing in the benchmark loops without
additional allocation or locking on the timestamp path.

The benchmark warmed every selected operation with 100,000 iterations. It
used 20 batches of one million calls with rotating execution order. All
batches used steady_clock outside the measured loop and shared an
anti-elimination compiler barrier. The bracket rows describe one complete
start/end pair per operation. Each gap or bracket distribution has five runs
of one million samples. Collection stores raw gaps into a preallocated
vector, then computes histogram statistics outside the collection loop.
Consequently consecutive gaps include timestamp fences where applicable,
between-read loop work and the sample store. Exact counts, means, extrema,
zeros and smallest positive gaps accompany LowLat histogram percentiles.

| Method | Batch min / median / mean / max ns/op | Median M ops/s | Gap units | Median p50 / p90 / p99 / p99.9 | Zeros / smallest positive |
|---|---:|---:|---|---:|---:|
| steady_clock | 20.305 / 20.858 / 23.321 / 52.686 | 47.944 | ns | 0 / 93 / 93 / 93 | 777,224 / 92 |
| Raw RDTSC | 7.181 / 7.413 / 7.690 / 10.114 | 134.905 | ticks | 20 / 21 / 32 / 246 | 0 / 18 |
| Ordered RDTSC | 13.351 / 13.801 / 14.183 / 17.564 | 72.460 | ticks | 40 / 50 / 55 / 288 | 0 / 33 |
| Ordered RDTSCP | 16.625 / 17.074 / 17.229 / 18.211 | 58.570 | ticks | 46 / 53 / 59 / 290 | 0 / 39 |
| Empty steady_clock bracket | 40.238 / 42.076 / 43.495 / 56.911 | 23.766 | ns | 0 / 93 / 93 / 93 | 780,004 / 92 |
| Empty ordered TSC bracket | 31.488 / 32.272 / 32.700 / 37.414 | 30.987 | ticks | 46 / 49 / 56 / 62 | 0 / 36 |

The table uses medians of per-run gap statistics. The median steady-bracket batch cost was 1.30× the TSC-bracket cost. This measures the cost of executing the full bracket
pair in the loop, while the histogram measures the interval between its
timestamp values. Raw RDTSC has fewer instructions and fewer ordering
constraints than the fenced variants. The smaller raw batch cost therefore
cannot be used as the cost of an ordered microbenchmark. The TSC observed
nonzero native increments while most consecutive steady_clock reads tied.
The effective resolution in common nanosecond units was not established.
A zero gap means equal readings and no timer overhead has been subtracted.

Calibration used five 120 ms requested intervals before measurement and
five afterward. Each TSC timestamp was bracketed by steady-clock calls;
the reference endpoint is their midpoint, and both endpoint widths and
actual reference intervals are preserved. The run rejects nonpositive
intervals and wide endpoints. This produces an empirical rate relative to
the guest reference, not a core execution-cycle count or an independent
physical clock. The pre-run frequencies were approximately 2.740180065,
2.740179069, 2.740178640, 2.740180625, and 2.740181082 GHz. The post-run
frequencies were approximately 2.802851891, 2.802854301, 2.802854117,
2.802852606, and 2.802855076 GHz. Each block was tightly grouped, yet their
combined spread was 2.287311%, above the 0.5% criterion. Two earlier attempts
were preserved separately. The first failed pre-calibration at a roughly
2.94% spread, and the next failed the pre/post comparison at 0.617330%.

No single frequency was accepted for converting the completed run's
distributions. The summary retains raw ticks and independent steady-clock
batch costs. Controlled intervals also retain observed steady durations
and corresponding tick differences. The three 100-microsecond requests
actually measured 295–384 microseconds, and the three 100-millisecond
requests measured roughly 100.22–100.28 milliseconds. Two of the latter
had about 274.7 million ticks and the third about 280.8 million. Conversion,
absolute error and relative error are withheld. Sleep requests are not
ground truth. With stable calibration the verifier rounds each sample to
the nearest integer nanosecond, ties upward, and derives a new histogram
from those rounded values. Clock-source and scheduler effects inside the
VM were not isolated. The production steady_clock implementation continues
to provide the portable time API. This work supplies no new logger
latency measurement.

Fresh evidence is at
`/tmp/lowlat-stage63/fresh-20261215T094459Z-c9KdKpxd`. It includes raw
little-endian uint64 samples and their index, CSVs for all calibration,
overhead, gap and controlled-interval results, a JSON report regenerated
from raw samples, compiler and environment metadata, disassembly, logs
and hashes. The runner completed the raw-tick and steady-reference
workload. Calibrated conversion is recorded separately as unavailable.
The two earlier failed runs remain in adjacent directories and are outside
the Release table. All historical and Stage 6.2 checksums were preserved.

Stage 6.3 adds five TSC helper tests. Fresh regression results were Release
214/214, Debug ASan+UBSan 220/220 with leak detection, and local Debug
Clang 18 TSan 201/201, with zero unexpected skips or sanitizer reports.
Both sanitizer builds had benchmarks disabled. All four existing
benchmark executables and the new Stage 6.3 target built. The CI verifier
expects 201 Clang and 220 GCC tests and requires the pinned-read test.
Both verifier branches accepted the expected inventory and rejected
missing and skipped cases. The GCC branch was exercised with the
ASan+UBSan inventory as a fixture. Hosted CI later passed for this commit.
[Step 6.3 TSan run](https://github.com/callmemuskaan11-source/cpp-library/actions/runs/49512544468)

## Stage 6.5 archive and verification

The [consolidated summary](benchmark_summary.md) regenerates from the
repository-resident [Stage 6.2 archive](stage62/) and
[Stage 6.3 archive](stage63/). Only its reproduction instructions changed
from Step 6.4. The numerical tables are identical. The original fresh
directories and backups had matching manifests and passed SHA-256
verification before archival. Source-run manifests are preserved as
`SOURCE_SHA256SUMS`. Each archive's `SHA256SUMS` covers the files committed
in that directory, excluding itself. The existing Stage 3–5 manifest still
covers the same 13 files.

Stage 6.3 also preserves selected diagnostics from the two rejected
calibration attempts under `rejected-1-*` and `rejected-2-*`. Their
original manifests describe the failed source directories, including files
outside the selected diagnostic subset. No failed-run data enters the
successful benchmark aggregates.

The original Stage 6.3 raw stream is 240,000,000 bytes (228.88 MiB).
Its lossless gzip asset, `lowlat-stage63-timer-raw.u64.gz`, is 2,465,987 bytes
(2.35 MiB). The original stream exceeds GitHub's 100 MiB regular-file limit.
The compressed asset is kept outside Git for separate publication. Its
digest is in [RAW_ASSET_SHA256SUMS](stage63/RAW_ASSET_SHA256SUMS), while the
extracted byte stream's digest is in [SOURCE_SHA256SUMS](stage63/SOURCE_SHA256SUMS).
Local decompression reproduced the original bytes and the full verifier
recomputed all 30 million raw sample statistics. **External upload is
pending.** [GitHub file size limits](https://docs.github.com/en/repositories/working-with-files/managing-large-files/about-large-files-on-github#file-size-limits)

From the repository root, run
`python3 lowlat/docs/benchmarks/verify_evidence.py` for repository-resident
checks. For full raw-data verification, first restore the sample stream
using the [archive guide](README.md#stage-6-archive-verification), then run
`python3 lowlat/docs/benchmarks/verify_evidence.py --full --raw "$restored/timer_stage63_raw.u64"`.
Summary verification explicitly leaves raw samples unverified. The full
mode requires their presence, original digest, and validated distributions.
Verification and table regeneration work from a copied repository and a
different working directory. Negative cases reject corrupt or missing
summary evidence, a missing raw stream in full mode, an incomplete run,
and a false calibration status.

The existing successful local inventories of 214 Release, 220 ASan+UBSan
and 201 Clang TSan tests were revalidated without rerunning the suites.
Production, benchmark, and test sources and CI configuration match the
verified source revisions. The GCC TSan fallback expects 220 tests.
The [final Stage 6 checklist](../design_notes.md#stage-65-closeout) records
the remaining environmental limits separately from external asset
publication.
