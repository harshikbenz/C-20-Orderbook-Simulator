"""Render the validated matrix as a GitHub table and an SVG comparison."""
import json
import sys
from pathlib import Path
from statistics import median

from benchmark import ENGINES, check


def metrics(case, name):
    row = case['engines'][name]
    rates = [case['count'] * 1000 / t for t in row['core_ns']]
    m = row['memory']
    latency = row['latency']
    return (median(rates), latency['service']['p99'], m['setup_bytes'] / case['depth'],
            min(rates), max(rates), latency['response']['p99'], m['rss_bytes'] / 2**20)


def plot(cases):
    yield '<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 990 910" font-family="sans-serif" font-size="13">'
    yield '<rect width="990" height="910" fill="#f7fafc"/>'
    colors = ['#566984', '#b4521e', '#007968']
    for i, name in enumerate(ENGINES):
        yield f'<text x="{170+i*135}" y="27" fill="{colors[i]}" font-weight="bold">■ {name}</text>'
    for col, title in enumerate(('Core · M commands/s', 'Service p99 · ns', 'Setup · bytes/order')):
        x = 170 + col * 270
        yield f'<text x="{x}" y="59" font-weight="bold">{title}</text>'
        scale = 185 / max(metrics(c, name)[col] for c in cases for name in ENGINES)
        for i, case in enumerate(cases):
            y = 80 + 69*i
            if not col:
                label = f"{case['depth']:,} · {case['mix']}"
                yield f'<text x="12" y="{y+28}">{label}</text>'
            for j, name in enumerate(ENGINES):
                v = metrics(case, name)[col]
                width = scale * v
                top = y + j*18
                yield f'<rect x="{x}" y="{top}" width="{width:.2f}" height="12" fill="{colors[j]}"/>'
                yield f'<text x="{x+width+5:.1f}" y="{top+11}">{v:.1f}</text>'
    yield '</svg>'


def main(folder):
    data = json.loads((folder / 'raw.json').read_text())
    cases = data['cases']
    check(len(cases) == 12 and {(c['depth'], c['mix']) for c in cases} ==
          {(d, m) for d in (100, 10000, 100000) for m in ('steady', 'cancel', 'sweep', 'burst')},
          'need a complete matrix')
    lines = ['# Three-engine comparison', '',
             f"{data['platform']} · {data['cores']} cores · {cases[0]['rate']:,} scheduled commands/s",
             '', '![Throughput, service latency and setup allocation](matrix.svg)', '',
             'Core rates in millions of commands/s. Brackets show the range of ten runs. '
             'Response includes queueing. RSS is the process peak, including trace generation.', '',
             '| Depth | Mix | Engine | Core [min–max] | Service p99 ns | Response p99 ns | Setup B/order | RSS MiB |',
             '|---:|---|---|---:|---:|---:|---:|---:|']
    for c in cases:
        for name in ENGINES:
            check(c['count'] == 1000000 and c['engines'][name]['verified'] and
                  len(c['engines'][name]['core_ns']) == 10 and c['rate'] == cases[0]['rate'],
                  'incomplete or inconsistent input')
            mid, service, setup, lo, hi, response, rss = metrics(c, name)
            lines.append(f"| {c['depth']:,} | {c['mix']} | {name} | {mid:.2f} [{lo:.2f}–{hi:.2f}] "
                         f"| {service:,} | {response:,} | {setup:.1f} | {rss:.1f} |")
    (folder / 'matrix.svg').write_text('\n'.join(plot(cases))+'\n')
    (folder / 'matrix.md').write_text('\n'.join(lines)+'\n')


if __name__ == '__main__':
    main(Path(sys.argv[1] if len(sys.argv) > 1 else 'results'))
