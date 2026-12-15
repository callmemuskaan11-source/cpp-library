# Reproduce LowLat benchmarks

The [inventory](benchmark_inventory.md) maps the implemented workloads to
the original Stage 6 requirements. Measurements in this directory are frozen
Stage 3–5 evidence. New measurements go to a fresh, timestamped directory
under a separate results root.

## Build and run

Use Bash, a C++17 GCC or Clang toolchain, CMake 3.16 or newer, Unix Make,
Git, Python 3, and the Linux utilities `flock`, `timeout`, `realpath`, and
`sha256sum`. CMake fetches GoogleTest v1.15.2 and Google Benchmark v1.9.1
on a clean configuration. A previously populated dependency cache can be
reused. Tools such as `lscpu`, `ldd`, and `dpkg-query` add metadata when
available.

Run these commands from the repository root.

```bash
lowlat/scripts/run_benchmarks.sh --help
lowlat/scripts/run_benchmarks.sh --build-only --jobs 3 all
lowlat/scripts/run_benchmarks.sh --results-dir "$PWD/fresh results" --timeout 15 timer
lowlat/scripts/run_benchmarks.sh --timeout 120 timer_stage63
lowlat/scripts/run_benchmarks.sh --timeout 600 spsc
lowlat/scripts/run_benchmarks.sh --timeout 600 spsc_stage62
lowlat/scripts/run_benchmarks.sh --timeout 180 pool
lowlat/scripts/run_benchmarks.sh --timeout 900 logger
lowlat/scripts/run_benchmarks.sh --jobs 3 --timeout 900 all
```

Use `--build-dir PATH` to select a single-configuration Unix Makefiles
build tree, and `--results-dir PATH` to select the parent of the unique run
directories. Relative option paths resolve from the caller's directory.
The runner can itself be called by absolute path from any directory. A
shared build directory is locked for cooperating runner invocations.
Use a dedicated Release tree if you need to retain a separate sanitizer build.

The runner explicitly configures Release, C++17, benchmarks enabled, and
`LOWLAT_SANITIZE=`. It waits for every selected target to link and checks
the actual compile and link commands for strict warnings, Release
optimization, and sanitizer flags before running. It does not run CTest.
The native commands also work with a manual build.

```bash
repo=$PWD
build="$repo/build-benchmarks"
results=$(mktemp -d)
cmake -S "$repo/lowlat" -B "$build" -G 'Unix Makefiles' \
  -DCMAKE_BUILD_TYPE=Release -DCMAKE_CXX_STANDARD=17 \
  -DLOWLAT_BUILD_BENCHMARKS=ON -DLOWLAT_SANITIZE=
cmake --build "$build" --parallel 3 --target bench_timer bench_spsc bench_pool bench_logger

timeout 15s "$build/benchmarks/bench_timer" > "$results/timer.txt"
LOWLAT_PRODUCER_CPU=0 LOWLAT_CONSUMER_CPU=2 timeout 600s \
  "$build/benchmarks/bench_spsc" --benchmark_min_warmup_time=0 \
  --benchmark_out="$results/spsc.json" --benchmark_out_format=json
LOWLAT_POOL_CPU=2 timeout 180s \
  "$build/benchmarks/bench_pool" --benchmark_min_warmup_time=0 \
  --benchmark_out="$results/pool.json" --benchmark_out_format=json
timeout 900s "$build/benchmarks/bench_logger" "$results/logger"
```

Run the last four commands individually as needed. The manual CPU numbers
are the historical guest assignments and must be available before use.
`bench_timer` takes no options and prints text. SPSC and pool use native
Google Benchmark JSON options, with the framework warm-up disabled because
the workloads already implement their own warm-up. The logger takes one
output prefix and writes `-throughput.csv`, `-latency.csv`, and
`-timer.txt`. It has no reduced-workload CLI. The runner preserves all
native outputs and does not synthesize logger JSON. The archived
`logger_runs.json` combines the archived CSVs and environment.

### Stage 6.2 SPSC comparison

Use `spsc_stage62` for the five-strategy throughput and one-request-in-flight
round-trip comparison. The existing `spsc` and `all` selections retain the
legacy four-strategy throughput and one-way measurements. Both SPSC
selections build the same `bench_spsc` target and preserve the benchmark's
affinity variables.

The Stage 6.2 runner selects `LOWLAT_SPSC_MODE=stage62`, captures
`spsc_stage62_runs.json`, and runs the report validator before marking the
directory complete. The report produces individual-run throughput and
round-trip CSVs, timer text, and a summary in `spsc_report.stdout.log`. To
validate them again, run
`python3 lowlat/scripts/spsc_stage62_report.py "$run" --verify`.
The original Stage 3 evidence stays separate.

For functional verification of the ping-pong harness, build the SPSC target
in a separate sanitizer tree and use its reduced workload. It performs a
forced-expiration cancellation check and then five actual ping-pong runs,
one per queue strategy, with 1,000 warm-up and 10,000 measured requests each.
Do not interpret instrumented smoke timings as Release performance evidence.

```bash
cmake -S lowlat -B build-spsc-smoke-asan -DCMAKE_BUILD_TYPE=Debug \
  -DCMAKE_CXX_STANDARD=17 -DLOWLAT_BUILD_BENCHMARKS=ON \
  -DLOWLAT_SANITIZE=address,undefined
cmake --build build-spsc-smoke-asan --target bench_spsc --parallel 2
ASAN_OPTIONS=detect_leaks=1 UBSAN_OPTIONS=halt_on_error=1 LOWLAT_SPSC_MODE=smoke \
  timeout 90s build-spsc-smoke-asan/benchmarks/bench_spsc \
  --benchmark_min_warmup_time=0 --benchmark_out=/tmp/spsc-smoke-asan.json \
  --benchmark_out_format=json
```

Use a separate Debug build with Clang 18 and `LOWLAT_SANITIZE=thread` for
the TSan smoke check. Set `TSAN_OPTIONS=halt_on_error=1:exitcode=66` and
`LOWLAT_SPSC_MODE=smoke` when running it. Both workloads preserve one
producer and one consumer for each direction of the exchange.

### Stage 6.3 timer comparison

`timer_stage63` is opt-in; `timer` and `all` keep their original workload
and interface. The experimental benchmark pins and verifies one eligible
Linux CPU, then checks CPUID and Linux user-mode TSC permission. Its
ordered sequences require Intel LFENCE semantics. An unsupported run
writes capability metadata and returns 77. Supported raw-tick runs retain
their data even when calibration is unstable. Check `calibration_status`
in `timer_stage63_environment.txt` and `calibrated_conversion_available`
in the JSON before interpreting any converted duration.

The runner archives native CSVs, a little-endian 64-bit sample stream,
an index giving offsets in samples, and an optimized disassembly.
`timer_stage63_overhead.csv` is steady-reference batch timing.
`timer_stage63_gaps.csv` describes gaps or empty measured intervals in
the method's native units. The pre/post calibration CSVs record empirical
rate samples and reference endpoint widths. Controlled intervals retain
the requested duration, actual reference interval, and corresponding
ticks. Neither a requested sleep nor a reference interval is a core
cycle count. The report verifier reads every sample, reconstructs
the histogram statistics, checks the batch and calibration arithmetic,
and writes `timer_stage63_runs.json`. Results validated against a
frequency meeting the pre/post spread limit would also include estimates
in nanoseconds. An unstable rate keeps those fields out of the report.

```bash
lowlat/scripts/run_benchmarks.sh --build-dir /tmp/lowlat-57-release \
  --results-dir /tmp/lowlat-stage63 --jobs 3 --timeout 120 timer_stage63
run=/tmp/lowlat-stage63/fresh-20261215T094459Z-c9KdKpxd
python3 lowlat/scripts/timer_stage63_report.py "$run" --verify
(cd "$run" && sha256sum --check SHA256SUMS)
```

For a new execution, use the fresh directory printed by the runner. The
full six-method run writes approximately 240 MB of raw samples. The raw
RDTSC loop is a counter-read diagnostic with a compiler barrier only.
The ordered reads and empty brackets are separate workloads. The
benchmark neither changes the production Timer nor assumes that guest
affinity or CPUID flags establish a stable TSC rate.

## Affinity and measurement conditions

SPSC auto-selects two guest CPUs, preferring distinct cores where topology is
known. Set `LOWLAT_PRODUCER_CPU` and `LOWLAT_CONSUMER_CPU` together to
specify CPUs, or set `LOWLAT_PIN=off` with those variables unset. The JSON
context records the selection policy and each measured row has a
`pinned_workers` count. The pool selects an available CPU by default.
Set `LOWLAT_POOL_CPU=2` for the historical assignment or
`LOWLAT_POOL_CPU=off` to disable it. Its JSON context reports whether
pinning was verified. The logger selects from the inherited mask, reserves
one CPU for the async worker, and verifies per-thread pinning. Measured
assignments are in its throughput CSV. The standalone timer inherits
the caller's affinity and does not verify pinning itself. If doing a
timer-only manual run on a known available CPU, use
`taskset -c 2 "$build/benchmarks/bench_timer"`. The runner never applies a
suite-wide CPU mask.

Guest affinity limits placement within the guest. It cannot reserve host
cores or control WSL2 host scheduling. Four or eight logger producers can
oversubscribe their assigned CPUs and the worker adds another runnable
thread. CPU-frequency and turbo controls are read only where visible. A
missing control or a guest-reported frequency is insufficient evidence of
the host's turbo or frequency state. Avoid competing workloads when
collecting measurements. Set an absolute `TMPDIR` if the logger's
temporary-file filesystem must be controlled.

| Executable | Warm-up and measured repetitions |
|---|---|
| `bench_timer` | 100,000 calls, then 20 batches of one million and one million consecutive-read gaps. |
| `bench_spsc` | 100,000 transfers per named run, then five runs per queue and workload. |
| `bench_pool` | At least 100,000 warm-up pairs per run, rounded for batches, then five runs per strategy and workload. |
| `bench_logger` | 100,000 attempted warm-up calls per producer, then five runs per configuration with alternating strategy order. |

Throughput divides completed operations by wall time. An amortized cost
derived from it does not describe the latency of an individual operation.
SPSC's archived latency is one-way from successful push attempt to
successful pop. Logger accepted counts describe successful enqueue for
async and buffered stream submission for sync. Delivered throughput
includes final shutdown and verifies records after close. Attempted
throughput includes rejected calls, so it is especially easy to
misinterpret under overload. Stream flush does not imply physical storage
durability.

Percentiles are medians of individual run statistics where stated. Timer
zero gaps mean equal timestamps. Short latencies can be near a clock tick,
and per-call timing can perturb the workload. None of the published values
subtracts estimated timer cost.

## Output and verification

Every runner invocation that reaches setup creates a new `fresh-…`
directory with the files below.

| File | Content |
|---|---|
| `status.txt` | Selection, build-only flag, completion, final stage, exit code. |
| `commands.sh` | Shell-quoted commands and their working directories. Affinity requests are in the environment file. |
| `exit-status.tsv` | Exit codes for each attempted configure, build, and benchmark. |
| `*.stdout.log`, `*.stderr.log` | Separate streams, including failure and timeout diagnostics. |
| `environment.txt` | UTC timestamp, Git provenance, CPU topology and eligible CPUs, OS/kernel, WSL detection, requested affinity, build settings, runtime linkage, and visible frequency controls. |
| `compile_commands.json`, `compiler-and-link.txt` | Full compilation database, selected compile and link commands, and compiler version. |
| Native benchmark outputs | SPSC/pool JSON, logger CSV and timer check, or standalone timer stdout as listed above. |
| `SHA256SUMS` | Hashes of files successfully produced, excluding the manifest itself. |

A `result=complete` build-only run has no measurements. A measurement
run is complete only if every selected executable returns successfully.
On a nonzero exit, the runner stops and preserves the logs, any partial
native outputs, and an incomplete status. A timeout normally exits 124,
or 137 if forced termination is required. An uncatchable interruption can
leave a directory without a status file or manifest. Treat either absence
as incomplete. Partial outputs are diagnostic material and should stay
out of summaries. The runner never promotes results to the historical
archive.

These commands validate the archive and recompute its statistics.

```bash
(cd lowlat/docs/benchmarks && sha256sum --check SHA256SUMS)
python3 lowlat/docs/benchmarks/verify_evidence.py
python3 lowlat/docs/benchmarks/pool_report.py
python3 lowlat/docs/benchmarks/logger_report.py
```

The archive verifier checks SPSC CSV rows against the native JSON, prints
its throughput and one-way latency summary, regenerates the pool CSVs in
a temporary directory and compares them byte-for-byte, and calls the
archived logger's CSV/JSON equality verifier. For a complete fresh pool
run, use `python3 lowlat/docs/benchmarks/pool_report.py --raw "$run/pool.json"`.
For fresh SPSC or logger data, group named runs by workload, strategy,
producer count and capacity as applicable, and take the median of each
metric within its group. Keep logger `accepted`, `attempted`, and `full`
histograms separate and use rows with `producer=-1` for the aggregate
distribution. The following regenerates selected fresh metrics with no
changes to the artifacts.

```bash
python3 - "$run" <<'PY'
import csv, json, statistics, sys
from collections import defaultdict
from pathlib import Path

path = Path(sys.argv[1])
assert "result=complete\n" in (path / "status.txt").read_text()
assert "build_only=0\n" in (path / "status.txt").read_text()
groups = defaultdict(list)
if (path / "spsc.json").exists():
    for row in json.loads((path / "spsc.json").read_text())["benchmarks"]:
        kind, queue, *_ = row["name"].split("/")
        metric = "elements_per_s" if kind == "Throughput" else "p99_ns"
        groups[kind, queue, metric].append(row[metric])
if (path / "logger-latency.csv").exists():
    with (path / "logger-latency.csv").open(newline="") as stream:
        for row in csv.DictReader(stream):
            if row["producer"] == "-1" and int(row["count"]):
                key = tuple(row[field] for field in
                            ("workload", "strategy", "producers", "capacity", "distribution"))
                groups[(*key, "p99_ns")].append(float(row["p99_ns"]))
    with (path / "logger-throughput.csv").open(newline="") as stream:
        for row in csv.DictReader(stream):
            key = tuple(row[field] for field in ("workload", "strategy", "producers", "capacity"))
            groups[(*key, "delivered_per_s")].append(float(row["delivered_per_s"]))
for key, values in sorted(groups.items()):
    print(*key, "runs", len(values), "median", statistics.median(values))
PY
```

Set `run` to the fresh run directory printed by the runner. For a fresh
manifest, use `(cd "$run" && sha256sum --check SHA256SUMS)`.

## Stage 6 archive verification

The [Stage 6.2 archive](stage62/) retains all files from the successful
source run, with its original checksum list named `SOURCE_SHA256SUMS`.
The [Stage 6.3 archive](stage63/) retains its successful summaries,
calibrations, native tick distributions, raw sample index, disassembly,
metadata, commands, and logs. Selected failed-attempt diagnostics are
labeled separately and excluded from aggregates.

Each archive's `SHA256SUMS` covers its repository files and excludes
itself. The unchanged manifest in this directory covers the original 13
Stage 3–5 files. The original Stage 6.3 manifest includes the external
`timer_stage63_raw.u64` file. `RAW_ASSET_SHA256SUMS` covers its separate
gzip asset. Run these commands from the repository root:

```bash
python3 lowlat/docs/benchmarks/verify_evidence.py --historical-only
(cd lowlat/docs/benchmarks/stage62 && sha256sum --check SOURCE_SHA256SUMS)
python3 lowlat/scripts/spsc_stage62_report.py lowlat/docs/benchmarks/stage62 --verify
(cd lowlat/docs/benchmarks/stage63 && sha256sum --check SHA256SUMS)
python3 lowlat/scripts/timer_stage63_report.py lowlat/docs/benchmarks/stage63 --verify --summary-only
python3 lowlat/docs/benchmarks/verify_evidence.py
summary=$(mktemp)
python3 lowlat/scripts/benchmark_summary.py > "$summary"
cmp lowlat/docs/benchmarks/benchmark_summary.md "$summary"
```

Summary verification validates inventories, arithmetic, native units,
calibration rejection, and matching CSV and JSON summaries. It does not
recompute distributions from raw samples. Default verification exits 0
when all repository-resident checks pass. `--full` adds original raw-data
checksum and sample-distribution verification and fails when required
samples are missing. An invalid or missing input exits nonzero. Optional
`--stage62` and `--stage63` on the summary generator accept exact copies of
the original run directories. Default paths use the repository archives.

### Restore and verify the raw TSC data

The locally prepared asset is named `lowlat-stage63-timer-raw.u64.gz`.
Its original stream is 240,000,000 bytes; reproducible gzip compression
with `gzip -n -9` produced 2,465,987 bytes. The raw stream contains
30,000,000 little-endian uint64 values. TSC groups remain in ticks because
calibration drift exceeded the permitted threshold. Set `asset_dir` to
the directory containing the verified local or subsequently downloaded
gzip file. Full verification uses Python 3 and the same report verifier
as summary verification. Extraction also requires gzip and GNU
coreutils.

```bash
repo=$PWD
archive="$repo/lowlat/docs/benchmarks/stage63"
restored=$(mktemp -d)
(cd "$asset_dir" && sha256sum --check "$archive/RAW_ASSET_SHA256SUMS")
gzip -dc -- "$asset_dir/lowlat-stage63-timer-raw.u64.gz" > "$restored/timer_stage63_raw.u64"
awk '/timer_stage63_raw[.]u64$/ {print $1 "  timer_stage63_raw.u64"}' \
  "$archive/SOURCE_SHA256SUMS" > "$restored/RAW_SHA256SUMS"
(cd "$restored" && sha256sum --check RAW_SHA256SUMS)
python3 lowlat/docs/benchmarks/verify_evidence.py --full --raw "$restored/timer_stage63_raw.u64"
```

To check the original complete source-run manifest with GNU sha256sum,
copy the archive contents into the restoration directory, alongside the
raw file, then verify the manifest there. The original checksums use
source-run filenames and do not cover the added archive metadata.

```bash
cp -p "$archive"/. "$restored"/
(cd "$restored" && sha256sum --check SOURCE_SHA256SUMS)
```

### Publish the optional external asset

Publication remains **PENDING**. Keep the existing backup and the verified
local gzip file. When ready, select or create the intended GitHub release
manually and attach that file under its exact filename. For a release that
already exists, the equivalent authenticated GitHub CLI commands are:

```bash
tag=YOUR_EXISTING_RELEASE_TAG
gh release upload "$tag" "$asset_dir/lowlat-stage63-timer-raw.u64.gz" \
  --repo callmemuskaan11-source/cpp-library
download=$(mktemp -d)
gh release download "$tag" --pattern 'lowlat-stage63-timer-raw.u64.gz' \
  --dir "$download" --repo callmemuskaan11-source/cpp-library
(cd "$download" && sha256sum --check "$archive/RAW_ASSET_SHA256SUMS")
```

Then use the downloaded directory as `asset_dir` and repeat the complete
restoration check. Update the inventory with the actual verified release
asset location only after publication and download verification. Keep both
compressed and uncompressed raw files outside regular Git storage.

Use the [build and run commands above](#build-and-run) to collect new
measurements. Different CPUs, host scheduling, virtualization, runtime
libraries, and affinity can change measured values. The archive verifies
the captured run; reproducing the methodology does not require matching
its measured times.
