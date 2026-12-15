#!/usr/bin/env python3
"""Validate logger benchmark evidence and produce per-run JSON and median summaries."""
import csv
import json
import math
import statistics
from collections import defaultdict
from pathlib import Path

directory = Path(__file__).resolve().parent
preserved = json.loads((directory / "logger_runs.json").read_text())
group_fields = ("workload", "strategy", "producers", "capacity")
run_fields = (*group_fields, "repetition")
distributions = ("attempted", "accepted", "full")


def load(kind):
    with (directory / f"logger_{kind}.csv").open(newline="") as stream:
        for row in csv.DictReader(stream):
            yield {k: v if k in ("workload", "strategy", "distribution", "producer_cpus",
                                 "accepted_per_producer")
                   else float(v) if "." in v or "e" in v.lower() else int(v)
                   for k, v in row.items()}


def key(row, fields):
    return tuple(row[field] for field in fields)


def summary(groups, metrics, fields):
    return [{**dict(zip(fields, k)),
             **{m: statistics.median(row[m] for row in group) for m in metrics}}
            for k, group in sorted(groups.items()) if group]


def close(actual, expected):
    assert math.isclose(actual, expected, rel_tol=1e-10, abs_tol=1e-10)


runs, latency = list(load("throughput")), list(load("latency"))
index = {key(row, run_fields): row for row in runs}
assert len(runs) == len(index) == 130
assert len(latency) == 750
assert sum(row["attempts"] for row in runs) == 56_000_000
assert sum(row["delivered"] for row in runs) == 36_508_973
groups = defaultdict(list)
for row in runs:
    groups[key(row, group_fields)].append(row)
    n = row["producers"]
    accepted = list(map(int, row["accepted_per_producer"].split(":")))
    assert len(accepted) == len(row["producer_cpus"].split(":")) == n
    expected = 1_000_000 if row["workload"].endswith("latency") and n == 1 else 100_000
    assert row["attempts"] == expected * n
    assert all(0 <= count <= expected for count in accepted)
    assert sum(accepted) == row["accepted"] == row["delivered"]
    assert row["accepted"] + row["full"] == row["attempts"]
    assert row["warm_attempts"] == n * 100_000
    assert 0 <= row["warm_accepted"] <= row["warm_attempts"]
    assert row["delivery_ns"] >= row["submission_ns"] + row["shutdown_ns"] > 0
    assert row["burst"] == (256 if row["workload"].startswith("controlled") else 0)
    for rate, numerator, duration in (
        ("attempts_per_s", "attempts", "submission_ns"),
        ("accepted_per_s", "accepted", "submission_ns"),
        ("delivered_per_s", "delivered", "delivery_ns"),
    ):
        close(row[rate], 1e9 * row[numerator] / row[duration])
    close(row["drop_pct"], 100 * row["full"] / row["attempts"])
    if row["strategy"] == "sync":
        assert row["capacity"] == row["full"] == row["queue_bytes"] == 0
        assert row["worker_cpu"] == -1
    else:
        assert row["producer_state_bytes"] == row["queue_bytes"] + 128

expected_groups = {
    (workload, strategy, n, 1024 if strategy == "async" else 0)
    for workload, counts in (
        ("latency", [1, 2, 4, 8]), ("throughput", [1, 2, 4, 8]),
        ("controlled_latency", [1]), ("controlled_throughput", [1, 4]))
    for n in counts for strategy in ("async", "sync")
} | {("capacity", "async", 1, cap) for cap in (16, 128, 1024, 4096)}
assert set(groups) == expected_groups
assert all(sorted(row["repetition"] for row in rows) == list(range(1, 6))
           for rows in groups.values())

hist_groups, seen = defaultdict(list), set()
hist_metrics = ("count", "min_ns", "mean_ns", "p50_ns", "p90_ns", "p99_ns", "p999_ns", "max_ns")
for row in latency:
    k = key(row, run_fields)
    run = index[k]
    producer, dist = row["producer"], row["distribution"]
    assert -1 <= producer < run["producers"] and dist in distributions
    assert (*k, producer, dist) not in seen
    seen.add((*k, producer, dist))
    per_producer = list(map(int, run["accepted_per_producer"].split(":")))
    attempts = run["attempts"] if producer < 0 else run["attempts"] // run["producers"]
    accepted = run["accepted"] if producer < 0 else per_producer[producer]
    assert row["count"] == dict(attempted=attempts, accepted=accepted,
                                full=attempts - accepted)[dist]
    if row["count"]:
        values = [row[m] for m in hist_metrics if m not in ("count", "mean_ns")]
        assert values == sorted(values)
        assert row["min_ns"] <= row["mean_ns"] <= row["max_ns"]
        hist_groups[(*key(row, group_fields), producer, dist)].append(row)

for k, row in index.items():
    timed = row["workload"] in ("latency", "controlled_latency", "capacity")
    for producer in range(-1, row["producers"]):
        for dist in distributions:
            assert ((*k, producer, dist) in seen) == timed

rates = summary(groups, ("attempts", "accepted", "delivered", "full", "drop_pct",
                          "attempts_per_s", "accepted_per_s", "delivered_per_s", "shutdown_ns"),
                group_fields)
hists = summary(hist_groups, hist_metrics, (*group_fields, "producer", "distribution"))
rate_index = {key(row, group_fields): row for row in rates}
hist_index = {(*key(row, group_fields), row["producer"], row["distribution"]): row for row in hists}
ratios = []
for row in rates:
    workload, strategy, n, cap = key(row, group_fields)
    sync = (workload, "sync", n, 0)
    if strategy != "async" or sync not in rate_index:
        continue
    a = hist_index.get((workload, strategy, n, cap, -1, "accepted"))
    s = hist_index.get((*sync, -1, "accepted"))
    ratios.append(dict(workload=workload, producers=n,
                       delivered_async_over_sync=row["delivered_per_s"] / rate_index[sync]["delivered_per_s"],
                       latency_sync_over_async={m: s[m] / a[m] for m in hist_metrics[1:] if a[m]}
                       if a and s else {}))

data = dict(environment=preserved["environment"],
            timer=(directory / "logger_timer.txt").read_text(), runs=runs, latency=latency,
            median_per_run_throughput=rates, median_per_run_latency=hists, ratios=ratios)
if data != preserved:
    raise SystemExit("Recomputed evidence differs from logger_runs.json")
print("Verified 130 runs, 750 latency rows, 56,000,000 attempts, and 36,508,973 deliveries.")
for row in rates:
    print(*key(row, group_fields), *(round(row[m] / 1e6, 3) for m in
          ("attempts_per_s", "accepted_per_s", "delivered_per_s", "shutdown_ns")),
          round(row["drop_pct"], 2))
print("Aggregate latency")
for row in hists:
    if row["producer"] == -1:
        print(*key(row, group_fields), row["distribution"], *(round(row[m], 2) for m in hist_metrics))
print("Ratios")
for ratio in ratios:
    print(ratio)
