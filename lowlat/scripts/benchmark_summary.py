#!/usr/bin/env python3
"""Validate LowLat benchmark evidence and print reproducible Markdown tables."""

import argparse
from collections import defaultdict
import csv
import hashlib
import json
from pathlib import Path
import re
from statistics import median
import subprocess
import sys

SCRIPTS = Path(__file__).resolve().parent
ARCHIVE = SCRIPTS.parent / "docs" / "benchmarks"
QUEUE_ORDER = ("V1", "V2", "V3", "MutexRing", "MutexStdQueue")
POOL_ORDER = ("immediate_u64", "batch16_u64", "batch128_u64", "batch1024_u64",
              "immediate_64byte")
CLOCK_ORDER = ("steady_clock", "raw_rdtsc", "ordered_rdtsc", "ordered_rdtscp",
               "steady_bracket", "tsc_bracket")
LATENCY = ("min_ns", "mean_ns", "p50_ns", "p90_ns", "p99_ns", "p999_ns", "max_ns")


def read_csv(path):
    with path.open(newline="") as source:
        return list(csv.DictReader(source))


def read_json(path):
    return json.loads(path.read_text())


RAW_NAME = "timer_stage63_raw.u64"


def manifest_entries(path):
    entries = {}
    for line in path.read_text().splitlines():
        match = re.fullmatch(r"([a-f0-9]{64}) [ *](.+)", line)
        if not match:
            raise ValueError(f"Invalid manifest entry in {path}: {line}")
        digest, name = match.groups()
        if Path(name).name != name.removeprefix("./") or Path(name).name in entries:
            raise ValueError(f"Unexpected manifest path or duplicate: {name}")
        entries[Path(name).name] = digest
    if not entries:
        raise ValueError(f"Empty manifest: {path}")
    return entries


def verify_hash(path, expected):
    if path.is_symlink() or not path.is_file():
        raise ValueError(f"Missing or non-regular evidence: {path}")
    with path.open("rb") as stream:
        checksum = hashlib.sha256()
        for block in iter(lambda: stream.read(1024 * 1024), b""):
            checksum.update(block)
    if checksum.hexdigest() != expected:
        raise ValueError(f"Checksum mismatch: {path}")


def verify_manifest(directory, *, selection=None, raw=None, permanent=False):
    entries = manifest_entries(directory / "SHA256SUMS")
    for name, digest in entries.items():
        verify_hash(directory / name, digest)
    if selection is None:
        return

    actual = {p.name for p in directory.iterdir() if p.name != "SHA256SUMS"}
    if entries.keys() != actual:
        raise ValueError(f"Manifest does not cover every output in {directory}")
    status = dict(line.split("=", 1) for line in (directory / "status.txt").read_text().splitlines())
    if any(status.get(key) != value for key, value in
           {"kind": "fresh", "build_only": "0", "result": "complete", "selection": selection,
            "stage": "done", "exit_code": "0"}.items()):
        raise ValueError(f"Incomplete or incorrect measurement in {directory}")

    source_path = directory / "SOURCE_SHA256SUMS"
    if permanent and not source_path.is_file():
        raise ValueError(f"Missing original run manifest in {directory}")
    if permanent and selection == "timer_stage63":
        asset_entries = manifest_entries(directory / "RAW_ASSET_SHA256SUMS")
        if asset_entries.keys() != {"lowlat-stage63-timer-raw.u64.gz"}:
            raise ValueError(f"Invalid external asset manifest in {directory}")
    if source_path.is_file():
        source = manifest_entries(source_path)
        external = {RAW_NAME} if selection == "timer_stage63" and RAW_NAME not in entries else set()
        if any(entries.get(name) != digest for name, digest in source.items() if name not in external):
            raise ValueError(f"Archived files differ from the original run manifest in {directory}")
        # Failed attempts have separate inventories. Only the copied subset
        # is verified, and those files never feed the completed run reports.
        for name in entries:
            if name.startswith("rejected-") and name.endswith("-SOURCE_SHA256SUMS"):
                prefix = name.removesuffix("SOURCE_SHA256SUMS")
                rejected = manifest_entries(directory / name)
                for copied, digest in entries.items():
                    if copied.startswith(prefix) and copied != name:
                        if rejected.get(copied.removeprefix(prefix)) != digest:
                            raise ValueError(f"Rejected-run file differs from source: {copied}")
    else:
        source = entries
    if selection == "timer_stage63":
        if RAW_NAME not in source:
            raise ValueError("Original timer run manifest is missing the raw sample checksum")
        if raw is not None:
            verify_hash(raw, source[RAW_NAME])
            if raw.stat().st_size != 240_000_000:
                raise ValueError("Expected 240,000,000 raw bytes (30,000,000 uint64 samples)")


def validate(archive, stage62, stage63, *, full=False, raw=None):
    # The checked-in manifest anchors the historical archive, including
    # its executable report scripts. Alternate archive paths must match it.
    if (archive / "SHA256SUMS").read_bytes() != (ARCHIVE / "SHA256SUMS").read_bytes():
        raise ValueError("Historical manifest differs from the checked-in inventory")
    verify_manifest(archive)
    verify_manifest(stage62, selection="spsc_stage62",
                    permanent=stage62.resolve() == (archive / "stage62").resolve())
    if full:
        raw = raw if raw is not None else stage63 / RAW_NAME
        if not raw.is_file():
            raise ValueError("Full verification requires the restored timer_stage63_raw.u64; supply --raw PATH")
    verify_manifest(stage63, selection="timer_stage63", raw=raw,
                    permanent=stage63.resolve() == (archive / "stage63").resolve())
    timer_mode = ("--raw", raw) if full else ("--summary-only",)
    commands = ((ARCHIVE / "verify_evidence.py", "--historical-only", "--archive", archive),
                (SCRIPTS / "spsc_stage62_report.py", stage62, "--verify"),
                (SCRIPTS / "timer_stage63_report.py", stage63, "--verify", *timer_mode))
    for script, *options in commands:
        result = subprocess.run([sys.executable, "-B", str(script), *map(str, options)],
                                capture_output=True, text=True)
        if result.returncode:
            raise ValueError(f"{script.name} rejected evidence:\n{result.stderr.strip()}")
    timer = read_json(stage63 / "timer_stage63_runs.json")
    if (len(timer["overhead_batches"]) != 120 or len(timer["distributions"]) != 30
            or sum(int(row["samples"]) for row in timer["distributions"]) != 30_000_000
            or timer["calibrated_conversion_available"] is not False):
        raise ValueError("Stage 6.3 closeout requires 120 batches, 30 million samples and rejected calibration")


def groups(rows, *fields):
    grouped = defaultdict(list)
    for row in rows:
        grouped[tuple(row[field] for field in fields)].append(row)
    return grouped


def typical(rows, field):
    return median(float(row[field]) for row in rows)


def ratio(baseline, candidate, *, higher):
    numerator, denominator = (candidate, baseline) if higher else (baseline, candidate)
    return f"{numerator / denominator:.3f}×" if denominator else "—"


def table(columns, rows):
    yield "| " + " | ".join(columns) + " |"
    yield "| " + " | ".join("---" for _ in columns) + " |"
    for row in rows:
        yield "| " + " | ".join(map(str, row)) + " |"
    yield ""


def formatted(row, fields):
    return [f"{row[key]:,.2f}" if key in ("mean_ns", "mean") else f"{row[key]:,.0f}" for key in fields]


def render(archive, stage62, stage63):
    spsc = groups(read_csv(stage62 / "spsc_stage62_throughput.csv"), "queue")
    ping = groups(read_csv(stage62 / "spsc_stage62_roundtrip.csv"), "queue")
    old_rate = groups(read_csv(archive / "spsc_throughput.csv"), "queue")
    old_gap = groups(read_csv(archive / "spsc_latency.csv"), "queue")
    pool = groups(read_csv(archive / "pool_throughput.csv"), "workload", "strategy")
    pool_gap = groups(read_csv(archive / "pool_latency.csv"), "metric", "strategy")
    logger = read_json(archive / "logger_runs.json")
    logger_rates = groups(logger["runs"], "workload", "producers", "capacity", "strategy")
    logger_gap = groups((row for row in logger["latency"] if row["producer"] == -1 and row["count"]),
                        "workload", "producers", "capacity", "strategy", "distribution")
    tsc = read_json(stage63 / "timer_stage63_runs.json")
    clocks = groups(tsc["overhead_batches"], "method")

    yield "# LowLat benchmark summary"
    yield ""
    yield "Generated by `lowlat/scripts/benchmark_summary.py` after manifest and workload verification."
    yield "Percentiles below are medians of per-run statistics. Each run has equal weight."
    yield "Throughput ratios are candidate ÷ baseline. Duration and latency ratios are baseline ÷ candidate."
    yield "A ratio below 1× favors the baseline. A dash denotes an unavailable ratio."
    yield ""
    yield r"""## Reproduce

```bash
summary=$(mktemp)
python3 lowlat/scripts/benchmark_summary.py > "$summary"
cmp "$summary" lowlat/docs/benchmarks/benchmark_summary.md
```

The default inputs are the repository-resident Stage 6.2 and Stage 6.3
archives. Use `--stage62` and `--stage63` to select a verified original run
or an exact backup. `--archive` can select a copy of the historical archive
with the same checksum inventory. Summary verification does not require the
external raw samples. Use `--full --raw PATH` to verify restored samples too.

## Cross-component comparison

Each row compares a matched workload. Timer ratios compare measured batch
costs; the clock operations have different ordering and time-unit semantics.
"""

    rows = []

    def headline(workload, baseline, candidate, unit, before, after, higher, limitation):
        direction = "—" if higher is None else ("candidate ÷ baseline" if higher else "baseline ÷ candidate")
        speedup = "—" if higher is None else ratio(before, after, higher=higher)
        rows.append((workload, baseline, candidate, unit, f"{before:,.3f}", f"{after:,.3f}",
                     direction, speedup, limitation))

    headline("Stage 6.2 SPSC throughput", "Mutex + std::queue", "V3", "M elements/s",
             typical(spsc[("MutexStdQueue",)], "elements_per_s") / 1e6,
             typical(spsc[("V3",)], "elements_per_s") / 1e6, True, "Streaming, capacity 1,024")
    for field, name in (("p50_ns", "p50"), ("p99_ns", "p99"), ("p999_ns", "p99.9")):
        headline(f"Stage 6.2 SPSC round-trip {name}", "Mutex + std::queue", "V3", "ns",
                 typical(ping[("MutexStdQueue",)], field), typical(ping[("V3",)], field),
                 False, "One request in flight, request plus reply")
    for field, name, unit, scale, higher in (
        ("amortized_ns", "cost", "ns/pair", 1, False),
        ("pairs_per_s", "throughput", "M pairs/s", 1e6, True),
    ):
        headline(f"Stage 4 immediate uint64_t create/destroy {name}", "new/delete", "MemoryPool",
                 unit, typical(pool[("immediate_u64", "NewDelete")], field) / scale,
                 typical(pool[("immediate_u64", "Pool")], field) / scale,
                 higher, "Amortized streaming cost or rate")
    for field, name in (("p50_ns", "p50"), ("p99_ns", "p99"), ("p999_ns", "p99.9")):
        headline(f"Stage 5 controlled single-producer successful-call {name}", "Sync", "Async", "ns",
                 typical(logger_gap[("controlled_latency", 1, 0, "sync", "accepted")], field),
                 typical(logger_gap[("controlled_latency", 1, 1024, "async", "accepted")], field),
                 False, "Enqueue versus buffered submission; zero drops")
    for workload, count, label in (
        ("controlled_latency", 1, "controlled latency, 1 producer"),
        ("controlled_throughput", 1, "controlled throughput, 1 producer"),
        ("throughput", 1, "unrestricted throughput, 1 producer"),
        ("throughput", 2, "unrestricted throughput, 2 producers"),
        ("throughput", 4, "unrestricted throughput, 4 producers"),
        ("throughput", 8, "unrestricted throughput, 8 producers"),
    ):
        sync = logger_rates[(workload, count, 0, "sync")]
        async_rows = logger_rates[(workload, count, 1024, "async")]
        headline(f"Stage 5 delivered, {label}", "Sync", "Async", "M records/s",
                 typical(sync, "delivered_per_s") / 1e6, typical(async_rows, "delivered_per_s") / 1e6,
                 True, f"Through final shutdown; {typical(async_rows, 'drop_pct'):.2f}% async drops")
        if workload == "throughput" and count == 1:
            headline("Stage 5 unrestricted full-drop rate, 1 producer", "Sync", "Async", "%",
                     typical(sync, "drop_pct"), typical(async_rows, "drop_pct"), None,
                     "Full rejections per attempt")
    for clock in ("raw_rdtsc", "ordered_rdtsc", "ordered_rdtscp", "tsc_bracket"):
        baseline = "steady_bracket" if clock == "tsc_bracket" else "steady_clock"
        headline("Stage 6.3 batch overhead", baseline, clock, "ns/op",
                 typical(clocks[(baseline,)], "ns_per_operation"),
                 typical(clocks[(clock,)], "ns_per_operation"), False,
                 "Reference-timed pair" if baseline == "steady_bracket" else
                 "Reference-timed read; ordering semantics differ")
    yield from table(("Workload", "Baseline", "Candidate", "Unit", "Baseline value", "Candidate value",
                      "Ratio direction", "Ratio", "Limitation"), rows)

    yield "## SPSC"
    yield ""
    yield "Stage 6.2 verified 250 million transfers and 25 million request/reply exchanges across five strategies."
    yield "Each strategy has five runs per workload. Rates count one transfer or one complete exchange."
    yield ""
    rows = []
    for name in QUEUE_ORDER:
        values = [float(row["elements_per_s"]) for row in spsc[(name,)]]
        rows.append((name, *(f"{value/1e6:.3f}" for value in (min(values), median(values), max(values))),
                     f"{typical(spsc[(name,)], 'amortized_ns'):.3f}",
                     *(ratio(typical(spsc[(ref,)], "elements_per_s"), median(values), higher=True)
                       for ref in ("MutexStdQueue", "V1", "MutexRing"))))
    yield from table(("Queue", "Min M/s", "Median M/s", "Max M/s", "Amortized ns/element",
                      "vs std::queue", "vs V1", "vs mutex ring"), rows)
    yield "Round-trip durations in ns. Ratios divide mutex + std::queue latency by candidate latency."
    yield ""
    yield from table(("Queue", "Min", "Mean", "p50", "p90", "p99", "p99.9", "Median max",
                      "M round trips/s", "p50 ratio", "p99 ratio", "p99.9 ratio"),
                     [(name, *formatted({k: typical(ping[(name,)], k) for k in LATENCY}, LATENCY),
                       f"{typical(ping[(name,)], 'roundtrips_per_s') / 1e6:.3f}",
                       *(ratio(typical(ping[("MutexStdQueue",)], metric),
                               typical(ping[(name,)], metric), higher=False)
                         for metric in ("p50_ns", "p99_ns", "p999_ns"))) for name in QUEUE_ORDER])
    yield "Stage 3 historical results are from a separate run with four strategies and **one-way** latency."
    yield ""
    yield from table(("Queue", "Median M transfers/s", "One-way p99, ns"),
                     [(name, f"{typical(old_rate[(name,)], 'elements_per_s') / 1e6:.3f}",
                       f"{typical(old_gap[(name,)], 'p99_ns'):,.0f}") for name in ("V1", "V2", "V3", "Mutex")])

    yield "## Memory pool — Stage 4 historical"
    yield ""
    yield "Each throughput operation is a create/destroy pair. The amortized cost is elapsed time divided by pairs."
    yield "Both ratio columns divide the strategy's throughput by the named baseline."
    yield ""
    rows = []
    for workload in POOL_ORDER:
        for strategy in ("Pool", "NewDelete", "StdAllocator"):
            selected = pool[(workload, strategy)]
            rates = [float(row["pairs_per_s"]) for row in selected]
            rows.append((workload, strategy,
                         *(f"{value / 1e6:.3f}" for value in (min(rates), median(rates), max(rates))),
                         f"{typical(selected, 'amortized_ns'):.2f}",
                         *(ratio(typical(pool[(workload, ref)], "pairs_per_s"), median(rates), higher=True)
                           for ref in ("NewDelete", "StdAllocator"))))
    yield from table(("Workload", "Strategy", "Min M pairs/s", "Median M pairs/s", "Max M pairs/s",
                      "Amortized ns/pair", "vs new/delete", "vs std::allocator"), rows)
    yield "Measured operation intervals in ns. Allocate and deallocate include construction and destruction respectively."
    yield ""
    yield from table(("Interval", "Strategy", "Min", "Mean", "p50", "p90", "p99", "p99.9", "Median max"),
                     [(metric, strategy, *formatted({k: typical(rows, k) for k in LATENCY}, LATENCY))
                      for (metric, strategy), rows in sorted(pool_gap.items())])

    yield "## Asynchronous logger — Stage 5 historical"
    yield ""
    yield (f"{len(logger['runs'])} successful runs, {sum(row['attempts'] for row in logger['runs']):,} measured attempts, "
           f"and {sum(row['delivered'] for row in logger['runs']):,} verified deliveries.")
    yield "The `latency` workloads include instrumentation. The `throughput` workloads omit per-call instrumentation."
    yield "The controlled workloads flush between bounded 256-attempt bursts. Capacity zero denotes the synchronous reference."
    yield ""
    yield from table(("Workload", "Producers", "Capacity", "Strategy", "Attempted M/s", "Accepted M/s",
                      "Delivered M/s", "Full %", "Shutdown ms"),
                     [(*key, *(f"{typical(rows, field) / 1e6:.3f}" for field in
                               ("attempts_per_s", "accepted_per_s", "delivered_per_s")),
                       f"{typical(rows, 'drop_pct'):.2f}", f"{typical(rows, 'shutdown_ns') / 1e6:.3f}")
                      for key, rows in sorted(logger_rates.items())])
    yield "Controlled single-producer successful-call medians in ns. Ratios divide sync by async."
    yield ""
    async_gap = logger_gap[("controlled_latency", 1, 1024, "async", "accepted")]
    sync_gap = logger_gap[("controlled_latency", 1, 0, "sync", "accepted")]
    yield from table(("Statistic", "Async", "Sync", "Sync ÷ async"),
                     [(name, f"{typical(async_gap, key):,.2f}", f"{typical(sync_gap, key):,.2f}",
                       ratio(typical(sync_gap, key), typical(async_gap, key), higher=False))
                      for name, key in zip(("Mean", "p50", "p90", "p99", "p99.9"), LATENCY[1:-1])])
    yield "Run-aggregate call distributions in ns. Full and accepted observations use separate histograms."
    yield ""
    yield from table(("Workload", "Producers", "Capacity", "Strategy", "Distribution", "Samples", "Min",
                      "Mean", "p50", "p90", "p99", "p99.9", "Median max"),
                     [(*key, f"{typical(rows, 'count'):,.0f}",
                       *formatted({k: typical(rows, k) for k in LATENCY}, LATENCY))
                      for key, rows in sorted(logger_gap.items())])

    yield "## Timer — Stage 6.3 fresh"
    yield ""
    yield (f"{len(tsc['overhead_batches'])} overhead batches and "
           f"{sum(int(row['samples']) for row in tsc['distributions']):,} gap or empty-bracket samples.")
    yield "Batch averages use steady-clock reference nanoseconds regardless of which instruction is measured."
    yield ""
    rows = []
    for name in CLOCK_ORDER:
        values = [float(row["ns_per_operation"]) for row in clocks[(name,)]]
        summary = tsc["overhead_summary"][name]
        rows.append((name, *(f"{value:.3f}" for value in
                            (min(values), median(values), summary["mean"], max(values),
                             summary["operations_per_second"] / 1e6))))
    yield from table(("Operation", "Min ns/op", "Median ns/op", "Mean ns/op", "Max ns/op", "Median M ops/s"), rows)
    yield "Native gap/bracket statistics retain their original units."
    yield ""
    gap_groups = groups(tsc["distributions"], "method", "unit")
    metrics = ("min", "mean", "p50", "p90", "p99", "p999", "max", "zeros", "min_positive")
    yield from table(("Operation", "Unit", "Min", "Mean", "p50", "p90", "p99", "p99.9", "Median max",
                      "Zeros", "Min positive"),
                     [(*key, *formatted({k: typical(rows, k) for k in metrics}, metrics))
                      for key, rows in gap_groups.items()])
    yield f"Pre-run apparent median: {tsc['median_hz']/1e9:.9f} GHz."
    yield f"Post-run apparent median: {typical(tsc['post_calibration_samples'], 'hz')/1e9:.9f} GHz."
    yield f"Combined spread: {tsc['combined_variation_percent']:.6f}% against a 0.5% limit."
    if not tsc["calibrated_conversion_available"]:
        yield "Calibrated TSC durations are **BLOCKED** for this run. No tick-to-nanosecond conversion is used here."
    yield ""
    yield "## Evidence"
    yield ""
    yield "- Stage 3: [raw](spsc_runs.json), [throughput](spsc_throughput.csv), [one-way latency](spsc_latency.csv)."
    yield "- Stage 4: [raw](pool_runs.json), [throughput](pool_throughput.csv), [latency](pool_latency.csv)."
    yield "- Stage 5: [raw and metadata](logger_runs.json), [throughput](logger_throughput.csv), [latency](logger_latency.csv)."
    yield "- Stage 6.2: `spsc_stage62_runs.json`, `spsc_stage62_throughput.csv`, `spsc_stage62_roundtrip.csv`."
    yield "- Stage 6.3: `timer_stage63_runs.json`, overhead/gap/calibration CSVs, interval CSV and raw indexed samples."
    yield "- Directory locations, limitations, and archival status are in the [benchmark inventory](benchmark_inventory.md)."


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--archive", type=Path, default=ARCHIVE, help="verified Stage 3–5 archive")
    parser.add_argument("--stage62", type=Path, help="Stage 6.2 archive, fresh run, or exact backup")
    parser.add_argument("--stage63", type=Path, help="Stage 6.3 archive, fresh run, or exact backup")
    parser.add_argument("--verify-only", action="store_true", help="check the archives without printing tables")
    parser.add_argument("--full", action="store_true", help="also verify all raw Stage 6.3 samples")
    parser.add_argument("--raw", type=Path, help="path to restored uint64 samples (requires --full)")
    args = parser.parse_args()
    if args.raw and not args.full:
        parser.error("--raw requires --full")
    stage62 = args.stage62 or args.archive / "stage62"
    stage63 = args.stage63 or args.archive / "stage63"
    try:
        validate(args.archive, stage62, stage63, full=args.full, raw=args.raw)
        scope = ("FULL: original raw checksum and all 30,000,000 samples verified."
                 if args.full else "SUMMARY ONLY: raw Stage 6.3 samples were not verified.")
        print(f"Stage 3–6 evidence verified. {scope}", file=sys.stderr)
        if args.verify_only:
            return
        summary = "\n".join(render(args.archive, stage62, stage63))
    except (OSError, ValueError, KeyError, TypeError, ArithmeticError) as error:
        parser.exit(1, f"benchmark_summary: {error}\n")
    print(summary)


if __name__ == "__main__":
    main()
