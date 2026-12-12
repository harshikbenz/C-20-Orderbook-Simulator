"""Generate a self-contained, command-by-command HTML view of a small event trace."""
import argparse
import csv
from collections import defaultdict
from html import escape
from itertools import groupby, islice
from pathlib import Path

STYLE = """
body{font:16px system-ui;background:#101c2b;color:#ebf3fc;margin:5vh auto;padding:0 4%;max-width:960px}
header,nav,.book{display:flex;gap:1rem;align-items:center;justify-content:space-between}
h1{letter-spacing:-.05em}small,aside{color:#a3b8d0}a{color:#92dfff;padding:.5rem}
section{display:none}section:target,body:not(:has(section:target)) section:first-of-type{display:block}
nav,article{background:#192b40;border-radius:12px;padding:1rem}
.book{align-items:stretch;margin:1rem 0;flex-wrap:wrap}article{flex:1;min-width:240px}
h3{color:#67dfc1}article+article h3{color:#ffaf90}
p,li{font:15px/1.7 ui-monospace,monospace;overflow-wrap:anywhere}
li::marker{color:#8da4be}b{color:#ffda87}nav{position:sticky;top:0}
"""


def frames(source):
    if source.readline().rstrip() != '#lob-events,v1':
        raise ValueError('expected lob-events v1')
    orders = {}
    expected = 1
    for seq, (cmd, rows) in enumerate(groupby(csv.DictReader(source), lambda r: int(r['cmd_seq'])), 1):
        if cmd != seq:
            raise ValueError('command sequence gap')
        lines = []
        for r in rows:
            if int(r['event_seq']) != expected:
                raise ValueError('event sequence gap')
            expected += 1
            kind, oid = r['type'], int(r['order_id'])
            price, qty = int(r['price']), int(r['qty'])
            label = f'{kind} #{oid}'
            if kind == 'RESTED':
                if oid in orders or r['side'] not in ('B', 'S'):
                    raise ValueError('invalid resting order')
                orders[oid] = (r['side'], price, int(r['leaves']))
                label += f" · {r['side']} {qty} @ {price}"
            elif kind in ('CANCELLED', 'REPLACED'):
                del orders[oid]
            elif kind in ('TRADE', 'REDUCED'):
                trade = kind == 'TRADE'
                maker = int(r['other_order_id']) if trade else oid
                side, tick, old = orders[maker]
                left = int(r['other_leaves'] if trade else r['leaves'])
                if old - qty != left or left < 0 or tick != price:
                    raise ValueError('inconsistent leaves or price')
                if left:
                    orders[maker] = (side, tick, left)
                else:
                    del orders[maker]
                label += (f' × maker #{maker}' if trade else '') + f' · {qty} @ {price} · {left} left'
            elif kind in ('EXPIRED', 'REJECT'):
                label = f"{kind} · client {r['cl_id']} · {r['reject'] or r['reason']}"
            elif kind != 'ACK':
                raise ValueError('unknown event')
            lines.append(escape(label))
        levels = defaultdict(list)
        for oid, (side, price, qty) in orders.items():
            levels[side, price].append((oid, qty))
        yield lines, levels


def render(source, limit):
    history = list(islice(frames(source), limit + 1))
    if not history:
        raise ValueError('empty trace')
    total = min(limit, len(history))
    note = ' · showing first commands only' if len(history) > limit else ''
    yield f"""<!doctype html><meta charset="utf-8"><meta name="viewport" content="width=device-width">
<title>Order book replay</title><style>{STYLE}</style><header><h1>Order book replay</h1>
<small>AFTER EACH COMMAND</small></header><aside>Best 8 levels · price in ticks · FIFO from left to right{note}</aside>"""
    for i, (lines, levels) in enumerate(history[:total], 1):
        yield f"""<section id="c{i}"><nav><a href="#c{max(1,i-1)}">← Back</a>
        <strong>Command {i} / {total}</strong><a href="#c{min(total,i+1)}">Next →</a></nav><div class="book">"""
        for side, name in [('B', 'Bids'), ('S', 'Asks')]:
            yield f'<article><h3>{name}</h3>'
            prices = sorted((p for s, p in levels if s == side), reverse=side == 'B')
            if not prices:
                yield '<aside>Empty</aside>'
            for p in prices[:8]:
                queue = levels[side, p]
                qty = sum(q for _, q in queue)
                labels = ' → '.join(f'#{oid} × {q}' for oid, q in queue[:10])
                if len(queue) > 10:
                    labels += f' + {len(queue)-10} more'
                yield f'<p><b>{p}</b> · {qty} lots<br>{labels}</p>'
            yield '</article>'
        yield '</div><h2>Events</h2><ol>' + ''.join(f'<li>{s}</li>' for s in lines) + '</ol>'
        yield '</section>'


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('events', type=Path)
    parser.add_argument('output', type=Path)
    parser.add_argument('--limit', type=int, default=200)
    args = parser.parse_args()
    if not 1 <= args.limit <= 1000 or args.events.resolve() == args.output.resolve():
        parser.error('use a distinct output and a limit in 1..1000')
    with args.events.open() as stream:
        args.output.write_text('\n'.join(render(stream, args.limit)), encoding='utf-8')
