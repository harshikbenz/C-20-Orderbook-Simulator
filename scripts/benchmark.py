"""Collect one raw record per validated case. Run from the repository root."""
import argparse
import json
import os
import platform
import subprocess
from pathlib import Path

ENGINES = ('reference', 'pooled', 'ladder')


def check(condition, message):
    if not condition:
        raise ValueError(message)


def collect(build, mix, depth, count, rate):
    def command(binary, engine, mode):
        return [build / binary, mix, str(depth), str(count), engine, mode, str(rate)]

    data = {name: {'core_ns': [], 'latency': {}} for name in ENGINES}
    audit = state = None
    for binary, engine, mode in [('lob_bench', 'all', 'matrix')] + [
            ('lob_memory', name, 'core') for name in ENGINES]:
        output = subprocess.check_output(command(binary, engine, mode), text=True)
        for line in output.splitlines():
            key, *fields = line.split()
            if key == 'engine':
                row = data[fields[0]]
                continue
            values = list(map(int, fields))
            if key == 'audit':
                audit = audit or values
                check(audit == values, 'different commands or events')
                row['verified'] = True
            elif key == 'state':
                state = state or values
                check(state == values, 'different final state')
            elif key == 'core':
                check(values[1] == audit[2] + 2 * depth, 'wrong event count')
                if binary == 'lob_bench':
                    row['core_ns'].append(values[0])
            elif key == 'memory':
                row['memory'] = dict(zip(('setup_calls', 'setup_bytes', 'hot_calls', 'rss_bytes'), values))
            else:
                check(sum(values[5:]) == values[0], 'invalid histogram')
                row['latency'][key] = dict(zip(('n', 'p50', 'p95', 'p99', 'max'), values))
                row['latency'][key]['bins'] = values[5:]
    for name, row in data.items():
        check(row['verified'] and len(row['core_ns']) == 11, 'incomplete trials')
        row['warmup_ns'] = row['core_ns'].pop(0)
        check(row['latency']['service']['n'] == row['latency']['response']['n'] == count, 'missing samples')
        if name != 'reference':
            check(row['memory']['hot_calls'] == 0, 'unexpected allocation')
    return dict(mix=mix, depth=depth, count=count, rate=rate, engines=data,
                workload=hex(audit[0]), events=hex(audit[1]), state=hex(state[0]),
                event_count=audit[2], rejects=0, drops=0)


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument('--build', type=Path, default=Path('build/release'))
    parser.add_argument('--smoke', action='store_true')
    parser.add_argument('--rate', type=int, default=4000000)
    parser.add_argument('--out', type=Path, default=Path('results/raw.json'))
    args = parser.parse_args()
    args.out.parent.mkdir(parents=True, exist_ok=True)
    result = dict(platform=platform.platform(), cores=os.cpu_count(), seed=42, generator=1,
                  cases=[])
    for depth in ([100] if args.smoke else [100, 10000, 100000]):
        for mix in ('steady', 'cancel', 'sweep', 'burst'):
            print(depth, mix, flush=True)
            case = collect(args.build, mix, depth, 200 if args.smoke else 1000000, args.rate)
            result['cases'].append(case)
            args.out.write_text(json.dumps(result, separators=(',', ':'))+'\n')


if __name__ == '__main__':
    main()
