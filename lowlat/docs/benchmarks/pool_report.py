"""Validate raw Stage 4 measurements and print their aggregate tables."""

import argparse
import csv
import json
import math
import re
from collections import defaultdict
from pathlib import Path
from statistics import median

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument('--raw', type=Path, default=Path(__file__).with_name('pool_runs.json'))
parser.add_argument('--output-dir', type=Path, help='write regenerated CSV files to this directory')
args = parser.parse_args()
data = json.loads(args.raw.read_text())
results = data['benchmarks']
assert len(results) == 105
strategies = ('Pool', 'NewDelete', 'StdAllocator')
batches = {'immediate_u64': 1, 'batch16_u64': 16, 'batch128_u64': 128,
           'batch1024_u64': 1024, 'immediate_64byte': 1}
stats = ('min_ns', 'mean_ns', 'p50_ns', 'p90_ns', 'p99_ns', 'p999_ns', 'max_ns')
throughput = []
latency = []
seen = set()
for row in results:
    m = re.fullmatch(r'(Throughput|Latency)/([^/]+)/(Pool|NewDelete|StdAllocator)/run_([1-5])/.+', row['name'])
    category, workload, strategy, run = m.groups()
    key = category, workload, strategy, int(run)
    assert key not in seen
    seen.add(key)
    batch = batches[workload] if category == 'Throughput' else 1
    count = 1_000_000 // batch * batch
    warmup = (100_000 + batch - 1) // batch * batch
    assert row['batch'] == batch and row['measured_pairs'] == count and row['warmup_pairs'] == warmup
    assert row['created'] == row['destroyed'] == count and row['checksum'] == count * (count + 1) // 2
    assert row['iterations'] == row['repetitions'] == 1 and not row.get('error_occurred')
    assert row['payload_bytes'] == (64 if workload == 'immediate_64byte' else 8)
    assert row['payload_alignment'] == 8 and row['threads'] == 1
    assert row['time_unit'] == 'ms' and math.isclose(row['real_time'] / 1000, row['elapsed_s'])
    common = {field: row[field] for field in ['batch', 'payload_bytes', 'payload_alignment',
               'warmup_pairs', 'measured_pairs', 'created', 'destroyed', 'checksum', 'elapsed_s']}
    common.update(workload=workload, strategy=strategy, run=int(run))
    if category == 'Throughput':
        assert math.isclose(row['pairs_per_s'], count / row['elapsed_s'])
        assert math.isclose(row['amortized_ns'], row['elapsed_s'] * 1e9 / count)
        throughput.append(dict(common, pairs_per_s=row['pairs_per_s'], amortized_ns=row['amortized_ns']))
    else:
        assert workload in ('split_u64', 'pair_u64')
        metrics = ('allocate', 'deallocate') if workload == 'split_u64' else ('pair',)
        for metric in metrics:
            values = {field: row[f'{metric}_{field}'] for field in ('samples', *stats)}
            assert values['samples'] == 1_000_000
            assert values['min_ns'] <= values['mean_ns'] <= values['max_ns']
            quantiles = [values[field] for field in stats if field != 'mean_ns']
            assert quantiles == sorted(quantiles)
            latency.append(dict(common, metric=metric, **values))

assert len(throughput) == 75 and len(latency) == 45
if args.output_dir is not None:
    args.output_dir.mkdir(parents=True, exist_ok=True)
    for artifact, rows in [('throughput', throughput), ('latency', latency)]:
        first_fields = ['workload', 'strategy', 'run']
        fields = first_fields + [key for key in rows[0] if key not in first_fields]
        with (args.output_dir / f'pool_{artifact}.csv').open('w', newline='') as f:
            writer = csv.DictWriter(f, fields)
            writer.writeheader()
            writer.writerows(sorted(rows, key=lambda r: (r['workload'], r['strategy'], r['run'])))
print('ENV', {k: data['context'][k] for k in ('benchmark_affinity', 'pool_capacity', 'u64_pool_bytes', 'payload64_pool_bytes', 'library_version', 'library_build_type', 'load_avg')})
print('THROUGHPUT min, median, max M pairs/s, median ns/pair, vs NewDelete, vs StdAllocator')
for workload in batches:
    groups = {s: [r for r in throughput if (r['workload'], r['strategy']) == (workload, s)] for s in strategies}
    assert all(len(v) == 5 for v in groups.values())
    rates = {strategy: [r['pairs_per_s'] for r in rows] for strategy, rows in groups.items()}
    for strategy, values in rates.items():
        middle = median(values)
        print(workload, strategy, *(f'{v/1e6:.3f}' for v in (min(values), middle, max(values))),
              f'{1e9/middle:.2f}', f'{middle/median(rates["NewDelete"]):.3f}',
              f'{middle/median(rates["StdAllocator"]):.3f}')
print('LATENCY median of per-run min, mean, p50, p90, p99, p99.9, max (ns)')
for metric in ('allocate', 'deallocate', 'pair'):
    for strategy in strategies:
        rows = [r for r in latency if (r['metric'], r['strategy']) == (metric, strategy)]
        assert len(rows) == 5
        print(metric, strategy, *(f'{median(r[s] for r in rows):.2f}' for s in stats))
