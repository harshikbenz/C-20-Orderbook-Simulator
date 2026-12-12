"""Measure full replay and count sorted-array shifts on exported cancel traces."""
import argparse
import bisect
import csv
import json
import subprocess
import tempfile
import time
from collections import Counter
from pathlib import Path

from benchmark import ENGINES, check


def shifts(stream, depth):
    """On single-sided asks, every better price moves when a level changes."""
    levels, orders, counts = [], {}, Counter()
    changes = moved = 0
    for row in csv.DictReader(stream):
        cid = int(row['cl_id'])
        if row['cmd'] == 'NEW':
            price = int(row['price'])
            orders[cid] = price
            counts[price] += 1
            if counts[price] != 1:
                continue
            index = bisect.bisect_left(levels, price)
            levels.insert(index, price)
        else:
            check(row['cmd'] == 'CXL', 'expected cancel')
            price = orders.pop(cid)
            counts[price] -= 1
            if counts[price]:
                continue
            index = bisect.bisect_left(levels, price)
            levels.pop(index)
        if int(row['seq']) > depth:
            changes += 1
            moved += index
    check(len(orders) == depth, 'unbalanced trace')
    return dict(level_changes=changes, shifted_entries=moved)


def replay(build, folder, trace):
    times = {name: [] for name in ENGINES}
    expected = None
    for i in range(11):
        for name in ENGINES[i % 3:] + ENGINES[:i % 3]:
            with tempfile.TemporaryDirectory(dir=folder) as tmp:
                cmd = [build / 'lob_replay', trace, '--engine', name, '--journal',
                       Path(tmp) / 'journal.csv', '--snapshot-dir', tmp]
                start = time.perf_counter_ns()
                out = subprocess.check_output(cmd, text=True)
                times[name].append(time.perf_counter_ns() - start)
                fields = dict(line.split(maxsplit=1) for line in out.splitlines())
                signature = [fields[k] for k in ('commands_hash', 'events_hash', 'state_hash')]
                expected = expected or signature
                check(signature == expected and fields['rejects'] == '0', 'replay mismatch')
                check(any(Path(tmp).glob('snapshot-*10100.csv')), 'snapshot missing')
    return dict(commands=10100, hashes=expected, ns_including_warmup=times)


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument('--build', type=Path, default=Path('build/release'))
    parser.add_argument('--out', type=Path, default=Path('results/profile.json'))
    args = parser.parse_args()
    args.out.parent.mkdir(parents=True, exist_ok=True)
    profile = {}
    with tempfile.TemporaryDirectory(dir=args.out.parent) as folder:
        trace = Path(folder) / 'commands.csv'
        for mix, depth in [('steady', 100), ('cancel', 100), ('cancel', 10000), ('cancel', 100000)]:
            count = 10000 if mix == 'steady' else 1000000
            with trace.open('w') as out:
                subprocess.run([args.build / 'lob_bench', mix, str(depth), str(count),
                                'all', 'export', '4000000'], stdout=out, check=True)
            if mix == 'steady':
                profile['replay'] = replay(args.build, folder, trace)
            else:
                with trace.open() as stream:
                    next(stream)
                    next(stream)
                    profile[str(depth)] = shifts(stream, depth)
    args.out.write_text(json.dumps(profile, indent=2)+'\n')


if __name__ == '__main__':
    main()
