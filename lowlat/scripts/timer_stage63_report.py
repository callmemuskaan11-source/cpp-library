#!/usr/bin/env python3
"""Validate Stage 6.3 evidence and regenerate its summary from raw samples."""

import argparse
from array import array
from collections import Counter, defaultdict
from contextlib import nullcontext
import csv
from fractions import Fraction
import json
import math
from pathlib import Path
from statistics import mean, median
import sys


def require(condition, message):
    if not condition:
        raise ValueError(message)


def close(actual, expected):
    require(math.isclose(float(actual), float(expected), rel_tol=1e-12, abs_tol=1e-12),
            f"{actual} != {expected}")


def rotation(methods, count):
    return [(method, number + 1) for number in range(count)
            for method in methods[number % len(methods):] + methods[:number % len(methods)]]


def distribution(counts):
    n = sum(counts.values())
    first, last = min(counts), max(counts)
    ranks = [n * rank // 1000 for rank in (500, 900, 990, 999)]
    quantiles = []
    total = 0
    for value, count in sorted(counts.items()):
        total += count
        while len(quantiles) < len(ranks) and total >= ranks[len(quantiles)]:
            shift = max(0, value.bit_length() - 8)
            quantiles.append(max(first, (value >> shift) << shift))
    return dict(samples=n, min=first, mean=sum(k * v for k, v in counts.items()) / n,
                **dict(zip(("p50", "p90", "p99", "p999"), quantiles)),
                max=last, zeros=counts.get(0, 0), min_positive=min((k for k in counts if k), default=0))


def report(directory, raw_path=None, *, summary_only=False):
    def rows(suffix):
        with (directory / f"timer_stage63_{suffix}.csv").open(newline="") as stream:
            return list(csv.DictReader(stream))

    caps = dict(line.split("=", 1) for line in
                (directory / "timer_stage63_environment.txt").read_text().splitlines())
    require(all(caps[key] == "1" for key in ("x86", "intel", "rdtsc", "sse2", "linux_user_tsc_allowed")),
            "TSC capability validation failed")
    def calibration_samples(suffix):
        samples = rows(suffix)
        require([int(row["sample"]) for row in samples] == list(range(1, 6)), "Calibration inventory")
        frequencies = []
        for row in samples:
            ref, ticks = int(row["reference_ns"]), int(row["ticks"])
            require(ref >= 100_000_000 and ticks > 0 and all(
                0 <= int(row[key]) <= ref / 1000 for key in ("first_span_ns", "last_span_ns")),
                "Invalid calibration sample")
            hz = Fraction(ticks * 10**9, ref)
            close(row["hz"], hz)
            frequencies.append(hz)
        return samples, frequencies

    calibration, frequencies = calibration_samples("calibration")
    post_calibration, post = calibration_samples("calibration_post")
    nominal = median(frequencies)
    close(caps["median_calibrated_hz"], nominal)
    variation = (max(frequencies) - min(frequencies)) / nominal * 100
    combined = (max(frequencies + post) - min(frequencies + post)) / nominal * 100
    close(caps["pre_post_relative_spread"], combined / 100)
    stable = combined <= Fraction(1, 2)
    require(caps["calibration_status"] == ("stable" if stable else "unstable"),
            "Calibration status mismatch")
    # Exact half-up rounding of ticks * 1e9 / median empirical frequency.
    ns_per_tick = Fraction(10**9, 1) / nominal
    def converted(ticks):
        return (2 * ticks * ns_per_tick.numerator + ns_per_tick.denominator) // (2 * ns_per_tick.denominator)

    intervals = rows("intervals")
    require([int(row["requested_ns"]) for row in intervals] ==
            [interval for interval in (100_000, 1_000_000, 20_000_000, 100_000_000) for _ in range(3)],
            "Missing controlled intervals")
    for row in intervals:
        ref, ticks = (int(row[key]) for key in ("reference_ns", "ticks"))
        require(ref > 0 and ticks > 0, "Invalid controlled interval")
        if stable:
            estimate = converted(ticks)
            error = abs(ref - estimate)
            row.update(estimated_ns=estimate, absolute_difference_ns=error,
                       relative_difference=error / ref)

    methods = ["steady_clock", "raw_rdtsc", "ordered_rdtsc", "steady_bracket"]
    if caps["rdtscp"] == "1":
        methods += ["ordered_rdtscp", "tsc_bracket"]
    overhead = rows("overhead")
    require([(r["method"], int(r["batch"])) for r in overhead] == rotation(methods, 20),
            "Unexpected overhead inventory or batch order")
    overhead_groups = defaultdict(list)
    for row in overhead:
        n, elapsed = int(row["operations"]), int(row["reference_ns"])
        require(n == 1_000_000 and elapsed > 0, "Invalid overhead count or interval")
        close(row["ns_per_operation"], elapsed / n)
        close(row["operations_per_second"], n * 1e9 / elapsed)
        overhead_groups[row["method"]].append(elapsed / n)

    index, gaps = rows("raw_index"), rows("gaps")
    keyed = {(r["method"], int(r["repetition"]), r["unit"]): r for r in gaps}
    require(len(keyed) == len(gaps), "Repeated summary records")
    require([(r["method"], int(r["repetition"])) for r in index] == rotation(methods, 5),
            "Unexpected sample inventory or repetition order")
    require(not (summary_only and stable), "Calibrated summaries require full raw verification")
    groups = defaultdict(list)
    source = raw_path if raw_path is not None else directory / "timer_stage63_raw.u64"
    with (nullcontext() if summary_only else source.open("rb")) as stream:
        for position, row in enumerate(index):
            method, run, unit = row["method"], int(row["repetition"]), row["unit"]
            is_ticks = not method.startswith("steady")
            require(unit == ("ticks" if is_ticks else "ns"), "Unexpected raw sample units")
            require(int(row["first_sample"]) == position * 1_000_000 and int(row["samples"]) == 1_000_000,
                    "Raw index mismatch")
            saved = keyed.pop((method, run, unit))
            require(saved["kind"] == ("bracket" if method.endswith("_bracket") else "consecutive"),
                    "Invalid sample kind")
            fields = ("samples", "min", "mean", "p50", "p90", "p99", "p999", "max",
                      "zeros", "min_positive")
            observed = {key: float(saved[key]) if key == "mean" else int(saved[key])
                        for key in fields}
            if summary_only:
                expected = observed
                bounds = [observed[key] for key in ("min", "p50", "p90", "p99", "p999", "max")]
                zeros = observed["zeros"]
                positive = observed["min_positive"]
                require(observed["samples"] == 1_000_000
                        and 0 <= bounds[0] <= bounds[-1] < 2**63
                        and bounds == sorted(bounds)
                        and bounds[0] <= observed["mean"] <= bounds[-1]
                        and 0 <= zeros <= observed["samples"]
                        and (bounds[0] == 0) == (zeros > 0)
                        and (0 < positive <= bounds[-1] if zeros < observed["samples"]
                             else positive == bounds[-1] == 0)
                        and (zeros != 0 or positive == bounds[0]),
                        f"Invalid summary statistics for {method}/{run}/{unit}")
            else:
                values = array("Q")
                values.fromfile(stream, 1_000_000)
                if sys.byteorder != "little":
                    values.byteswap()
                raw_counts = Counter(values)
                require(max(raw_counts) < 2**63, "Invalid raw sample")
                expected = distribution(raw_counts)
                for key, value in expected.items():
                    if key == "mean":
                        close(observed[key], value)
                    else:
                        require(observed[key] == value, f"Gap mismatch for {method}/{run}/{unit}/{key}")
            groups[method, unit].append(expected)
            if is_ticks and stable:
                counts = Counter()
                for ticks, count in raw_counts.items():
                    counts[converted(ticks)] += count
                groups[method, "calibrated_ns"].append(distribution(counts))
        require((summary_only or not stream.read(1)) and not keyed, "Extra raw or derived samples")

    print("SUMMARY ONLY: raw samples were not verified." if summary_only
          else "FULL: raw samples were verified.")
    print("Calibration Hz:", *(f"{float(h):.3f}" for h in frequencies))
    print(f"Min / median / max Hz: {float(min(frequencies)):.3f} / {float(nominal):.3f} / "
          f"{float(max(frequencies)):.3f}; spread {float(variation):.6f}%")
    print("Post-run calibration Hz:", *(f"{float(h):.3f}" for h in post))
    print(f"Combined spread: {float(combined):.6f}%")
    print("Tick conversion:", "accepted" if stable else "withheld (spread exceeds 0.5 percent)")
    overhead_summary = {}
    print("Operation | min / median / mean / max ns/op | median M/s")
    for method in methods:
        values = overhead_groups[method]
        typical = median(values)
        overhead_summary[method] = dict(min=min(values), median=typical, mean=mean(values),
                                        max=max(values), operations_per_second=1e9/typical)
        print(method, *(f"{v:.3f}" for v in (min(values), typical, mean(values), max(values), 1000/typical)))
    print("Method | units | samples/min/mean/p50/p90/p99/p99.9/max/zeros/min-positive (run medians)")
    gaps_summary = []
    for (method, unit), values in groups.items():
        summary = {key: median(r[key] for r in values) for key in values[0]}
        gaps_summary.append(dict(method=method, unit=unit, **summary))
        print(method, unit, *(f"{v:.3f}" if isinstance(v, float) else str(v) for v in summary.values()))

    return dict(capabilities=caps, calibration_samples=calibration, median_hz=float(nominal),
                post_calibration_samples=post_calibration, combined_variation_percent=float(combined),
                variation_percent=float(variation), calibrated_conversion_available=stable, overhead_batches=overhead,
                overhead_summary=overhead_summary, distributions=gaps,
                median_distributions=gaps_summary, controlled_intervals=intervals)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("directory", type=Path)
    parser.add_argument("--verify", action="store_true")
    raw_mode = parser.add_mutually_exclusive_group()
    raw_mode.add_argument("--summary-only", action="store_true",
                          help="verify saved non-calibrated summaries without raw samples")
    raw_mode.add_argument("--raw", type=Path, help="read the restored raw sample file at this path")
    args = parser.parse_args()
    if args.summary_only and not args.verify:
        parser.error("--summary-only requires --verify")
    try:
        results = report(args.directory, args.raw, summary_only=args.summary_only)
    except (OSError, ValueError, KeyError, EOFError) as error:
        parser.exit(1, f"timer_stage63_report: {error}\n")
    path = args.directory / "timer_stage63_runs.json"
    if args.verify:
        require(results == json.loads(path.read_text()), "Saved summary differs from raw measurements")
    else:
        with path.open("x") as stream:
            json.dump(results, stream, indent=2)
            stream.write("\n")
