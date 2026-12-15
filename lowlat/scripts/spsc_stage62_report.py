#!/usr/bin/env python3
"""Validate native Stage 6.2 results and derive CSVs, timer notes, and medians."""

import argparse
import csv
import json
import math
from pathlib import Path
from statistics import median

QUEUES = ("V1", "V2", "V3", "MutexRing", "MutexStdQueue")
METRICS = ("min_ns", "mean_ns", "p50_ns", "p90_ns", "p99_ns", "p999_ns", "max_ns")
NATIVE_SUFFIX = "/iterations:1/repeats:1/manual_time"


def require(condition, message):
    if not condition:
        raise ValueError(message)


def validate(directory):
    raw = json.loads((directory / "spsc_stage62_runs.json").read_text())
    context = raw["context"]
    required = {
        "suite": "stage62", "capacity": "1024", "stage62_repetitions": "5",
        "warmup_elements_per_run": "100000", "throughput_elements_per_run": "10000000",
        "throughput_payload_bytes": "8", "roundtrip_payload_bytes": "8",
        "roundtrip_warmup": "100000", "roundtrips_per_run": "1000000",
        "roundtrip_in_flight": "1",
    }
    require(all(context.get(k) == v for k, v in required.items()), "Invalid workload metadata")
    require(context["library_build_type"] == "release", "Expected Release benchmark library")
    expected = ["TimerSanity"]
    for run in range(1, 6):
        rotated = QUEUES[run - 1:] + QUEUES[:run - 1]
        for queue in rotated:
            expected.extend((f"Stage62Throughput/{queue}/run_{run}", f"RoundTrip/{queue}/run_{run}"))
    rows = raw["benchmarks"]
    require([row["name"] for row in rows] == [name + NATIVE_SUFFIX for name in expected],
            "Missing, repeated, or out-of-order benchmark records")
    for row in rows:
        require(not row.get("error_occurred") and row["run_type"] == "iteration"
                and row["iterations"] == row["repetitions"] == 1
                and row["time_unit"] == "ms", f"Failed or unexpected run: {row['name']}")
    pinned = int(context["producer_cpu"]) >= 0
    require(pinned == (int(context["consumer_cpu"]) >= 0), "Inconsistent CPU assignments")
    timer = rows[0]
    require(timer["samples"] == 1_000_000 and 0 <= timer["zero_samples"] < timer["samples"]
            and timer["cpu"] == int(context["producer_cpu"])
            and timer["pinned_workers"] == int(pinned)
            and 0 < timer["min_positive_ns"]
            and 0 <= timer["p50_ns"] <= timer["p99_ns"] <= timer["p999_ns"]
            and math.isclose(timer["real_time"] * 1e6 / timer["samples"],
                             timer["batched_average_ns"]), "Invalid timer samples")
    throughput, roundtrip = [], []
    for name, row in zip(expected[1:], rows[1:]):
        kind, queue, run = name.split("/")
        seconds = row["elapsed_s"]
        require(seconds > 0 and math.isclose(seconds, row["real_time"] / 1000)
                and row["pinned_workers"] == 2 * int(pinned)
                and row["full_retries"] >= 0 and row["empty_retries"] >= 0, name)
        item = dict(queue=queue, run=int(run[4:]), elapsed_s=seconds,
                    full_retries=int(row["full_retries"]), empty_retries=int(row["empty_retries"]),
                    pinned_workers=int(row["pinned_workers"]))
        if kind == "Stage62Throughput":
            require(row["elements"] == 10_000_000
                    and math.isclose(row["elements_per_s"], row["elements"] / seconds)
                    and math.isclose(row["amortized_ns"], seconds * 1e9 / row["elements"]), name)
            throughput.append({**item, **{k: row[k] for k in
                                         ("elements", "elements_per_s", "amortized_ns")}})
        else:
            ordered = [row[k] for k in METRICS if k != "mean_ns"]
            require(row["samples"] == 1_000_000 and 0 <= ordered[0]
                    and ordered == sorted(ordered) and ordered[0] <= row["mean_ns"] <= ordered[-1]
                    and math.isclose(row["roundtrips_per_s"], row["samples"] / seconds), name)
            roundtrip.append({**item, **{k: row[k] for k in ("samples", "roundtrips_per_s", *METRICS)}})
    return context, timer, throughput, roundtrip


def report(directory, write):
    context, timer, throughput, roundtrip = validate(directory)
    timer_fields = ("cpu", "pinned_workers", "samples", "batched_average_ns",
                    "zero_samples", "min_positive_ns", "p50_ns", "p99_ns", "p999_ns")
    timer_text = "".join(f"{key}={timer[key]}\n" for key in timer_fields)
    if write:
        for name, rows in (("throughput", throughput), ("roundtrip", roundtrip)):
            with (directory / f"spsc_stage62_{name}.csv").open("x", newline="") as stream:
                writer = csv.DictWriter(stream, fieldnames=list(rows[0]))
                writer.writeheader()
                writer.writerows(rows)
        with (directory / "spsc_stage62_timer.txt").open("x") as stream:
            stream.write(timer_text)
    else:
        for name, rows in (("throughput", throughput), ("roundtrip", roundtrip)):
            with (directory / f"spsc_stage62_{name}.csv").open(newline="") as stream:
                actual = list(csv.DictReader(stream))
            require(actual == [{key: str(value) for key, value in row.items()} for row in rows],
                    f"CSV disagrees with raw data: {name}")
        require((directory / "spsc_stage62_timer.txt").read_text() == timer_text, "Timer notes differ")

    print("Validated 25 throughput runs, 25 round-trip runs and timer calibration.")
    print("Affinity", context["affinity_policy"], context["producer_cpu"], context["consumer_cpu"])
    print(timer_text, end="")
    rates = {q: [r["elements_per_s"] for r in throughput if r["queue"] == q] for q in QUEUES}
    print("Queue | bytes | align | min/median/max M/s | ns/element | vs StdQueue/V1/MutexRing")
    for queue, values in rates.items():
        typical = median(values)
        print(queue, context[queue + "_bytes"], context[queue + "_align"],
              *(f"{v / 1e6:.3f}" for v in (min(values), typical, max(values))),
              f"{1e9 / typical:.3f}",
              *(f"{typical / median(rates[q]):.3f}" for q in ("MutexStdQueue", "V1", "MutexRing")))
    print("Mutex bytes", context["mutex_bytes"], "std::queue underlying container bytes",
          context["std_queue_container_bytes"])
    print("Queue | median min/mean/p50/p90/p99/p99.9/max ns | median M round trips/s | std::queue ratios")
    latency = {q: {key: median(r[key] for r in roundtrip if r["queue"] == q)
                   for key in (*METRICS, "roundtrips_per_s")} for q in QUEUES}
    for queue, values in latency.items():
        ratios = [f"{latency['MutexStdQueue'][key] / values[key]:.3f}" if values[key] else "n/a"
                  for key in ("p50_ns", "p90_ns", "p99_ns", "p999_ns")]
        print(queue, *(f"{values[key]:.2f}" for key in METRICS),
              f"{values['roundtrips_per_s'] / 1e6:.3f}", *ratios)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("run_dir", type=Path)
    parser.add_argument("--verify", action="store_true", help="check existing output without writing")
    args = parser.parse_args()
    report(args.run_dir, not args.verify)
