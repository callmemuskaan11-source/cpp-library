"""Verify the frozen Stage 3–5 evidence and regenerate its summaries."""

import argparse
import csv
import hashlib
import json
import math
from pathlib import Path
import re
import statistics
import subprocess
import sys
import tempfile

ARCHIVE = Path(__file__).resolve().parent


def verify_hashes():
    entries = [line.split() for line in (ARCHIVE / "SHA256SUMS").read_text().splitlines()]
    expected = {path.name for prefix in ("spsc", "pool", "logger")
                for path in ARCHIVE.glob(f"{prefix}_*") if path.is_file()}
    assert len(entries) == len(expected) == 13
    assert {name for _, name in entries} == expected
    for digest, name in entries:
        assert hashlib.sha256((ARCHIVE / name).read_bytes()).hexdigest() == digest, name


def verify_spsc():
    data = json.loads((ARCHIVE / "spsc_runs.json").read_text())
    context = data["context"]
    assert context["warmup_elements_per_run"] == "100000"
    assert context["capacity"] == "1024" and context["named_runs_per_queue_and_workload"] == "5"
    assert (context["producer_cpu"], context["consumer_cpu"]) == ("0", "2")
    queues = ("Mutex", "V1", "V2", "V3")
    expected_keys = {(queue, run) for queue in queues for run in range(1, 6)}
    indexed = {"throughput": {}, "latency": {}}
    for row in data["benchmarks"]:
        match = re.fullmatch(r"(Throughput|Latency)/(Mutex|V[123])/run_([1-5])"
                             r"/iterations:1/repeats:1/manual_time", row["name"])
        assert match, row["name"]
        category, queue, run = match.groups()
        key = queue, int(run)
        category = category.lower()
        assert key not in indexed[category]
        assert row["run_type"] == "iteration" and not row.get("error_occurred")
        assert row["pinned_workers"] == 2 and row["iterations"] == row["repetitions"] == 1
        assert row["time_unit"] == "ms" and math.isclose(row["real_time"] / 1000, row["elapsed_s"])
        if category == "throughput":
            assert row["elements"] == 10_000_000
            assert math.isclose(row["elements_per_s"], row["elements"] / row["elapsed_s"])
            assert math.isclose(row["amortized_ns"], row["elapsed_s"] * 1e9 / row["elements"])
        else:
            assert row["elements"] == row["samples"] == 1_000_000
            quantiles = [row[field] for field in ("min_ns", "p50_ns", "p90_ns",
                                                "p99_ns", "p999_ns", "max_ns")]
            assert quantiles == sorted(quantiles)
            assert row["min_ns"] <= row["mean_ns"] <= row["max_ns"]
        indexed[category][key] = row

    for category, runs in indexed.items():
        assert set(runs) == expected_keys
        with (ARCHIVE / f"spsc_{category}.csv").open(newline="") as stream:
            seen = set()
            for row in csv.DictReader(stream):
                key = row.pop("queue"), int(row.pop("run"))
                assert key not in seen
                seen.add(key)
                assert all(float(value) == runs[key][field] for field, value in row.items())
        assert seen == expected_keys

    print("SPSC medians (M elements/s, amortized ns/element, one-way p99 ns)")
    for queue in queues:
        throughput = [indexed["throughput"][queue, run] for run in range(1, 6)]
        latency = [indexed["latency"][queue, run] for run in range(1, 6)]
        med = statistics.median
        print(queue, f"{med(row['elements_per_s'] for row in throughput) / 1e6:.3f}",
              f"{med(row['amortized_ns'] for row in throughput):.2f}",
              f"{med(row['p99_ns'] for row in latency):.0f}")


def verify_pool_timer():
    log = (ARCHIVE / "pool_timer.txt").read_text()
    assert log.startswith("Batched timer calls (1000000 calls per run)\n")
    rows = re.findall(r"^Run (\d+): (\d+) ns total, ([\d.]+) ns/call$", log, re.M)
    assert [int(index) for index, _, _ in rows] == list(range(1, 21))
    values = [int(total) / 1_000_000 for _, total, _ in rows]
    assert all(f"{value:.3f}" == shown for value, (_, _, shown) in zip(values, rows))
    for label, summary in (("Min", min), ("Median", statistics.median),
                           ("Mean", statistics.mean), ("Max", max)):
        assert f"{label}: {summary(values):.3f}\n" in log
    assert "Consecutive timestamp differences (1000000 samples)" in log


def main():
    global ARCHIVE
    parser = argparse.ArgumentParser(description="Verify archived LowLat benchmark evidence.")
    parser.add_argument("--archive", type=Path, default=ARCHIVE, help="archive root")
    mode = parser.add_mutually_exclusive_group()
    mode.add_argument("--historical-only", action="store_true", help="verify only Stages 3–5")
    mode.add_argument("--full", action="store_true", help="also verify all restored Stage 6.3 raw samples")
    parser.add_argument("--raw", type=Path, help="restored raw sample path (requires --full)")
    args = parser.parse_args()
    if args.raw and not args.full:
        parser.error("--raw requires --full")
    if not args.historical_only:
        summary = ARCHIVE.parents[1] / "scripts" / "benchmark_summary.py"
        command = [sys.executable, str(summary), "--archive", str(args.archive), "--verify-only"]
        if args.full:
            command.append("--full")
        if args.raw:
            command.extend(("--raw", str(args.raw)))
        return subprocess.run(command).returncode

    # The caller may select a byte-identical copy of the historical archive.
    if (args.archive / "SHA256SUMS").read_bytes() != (ARCHIVE / "SHA256SUMS").read_bytes():
        parser.exit(1, "Historical manifest differs from the checked-in inventory\n")
    ARCHIVE = args.archive
    verify_hashes()
    verify_spsc()
    verify_pool_timer()
    with tempfile.TemporaryDirectory(prefix="lowlat-verify-pool-") as temporary:
        subprocess.run([sys.executable, str(ARCHIVE / "pool_report.py"),
                        "--output-dir", temporary], check=True)
        for name in ("pool_latency.csv", "pool_throughput.csv"):
            assert (Path(temporary) / name).read_bytes() == (ARCHIVE / name).read_bytes(), name
    subprocess.run([sys.executable, str(ARCHIVE / "logger_report.py")], check=True)
    print("Verified 13 hashes and matched all available summaries to the archived raw evidence.")


if __name__ == "__main__":
    sys.exit(main())
