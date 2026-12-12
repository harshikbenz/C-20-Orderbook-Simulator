"""Cross-check the exported command stream, benchmark gate and FIFO viewer."""
import io
import subprocess
import sys
from pathlib import Path

root = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(root / 'scripts'))
from benchmark import collect, check
from replay_viewer import frames, render

build = Path(sys.argv[1])
for mix in ('steady', 'cancel', 'sweep', 'burst'):
    case = collect(build, mix, 100, 200, 4000000)
    check(case['engines']['reference']['memory']['hot_calls'] > 0, 'allocation counter inactive')
    if mix == 'steady':
        check(case['workload'] == hex(int(subprocess.check_output(
            [build / 'lob_bench', mix, '100', '200', 'reference', 'audit', '4000000'],
            text=True).splitlines()[1].split()[1])), 'nondeterministic generator')
        path = Path.cwd() / 'phase5_trace.csv'
        try:
            path.write_bytes(subprocess.check_output(
                [build / 'lob_bench', mix, '100', '200', 'all', 'export', '4000000']))
            summary = subprocess.check_output([build / 'lob_replay', path], text=True)
            fields = dict(line.split(maxsplit=1) for line in summary.splitlines())
            check(int(fields['commands_hash'], 16) == int(case['workload'], 16), 'export mismatch')
            check(int(fields['state_hash'], 16) == int(case['state'], 16), 'replay mismatch')
        finally:
            path.unlink(missing_ok=True)

trace = (root / 'fixtures/expected_events.csv').read_text()
history = list(frames(io.StringIO(trace)))
check(len(history) == 7, 'wrong number of frames')
check(history[2][1]['S', 101] == [(2, 2)], 'partial fill')
check(history[5][1]['S', 101] == [(4, 3), (5, 2)], 'replace priority')
check(history[6][1]['S', 101] == [(5, 1)], 'wrong final maker')
check('showing first' in ''.join(render(io.StringIO(trace), 2)), 'silent truncation')
try:
    list(frames(io.StringIO(trace.replace('2,1,RESTED', '3,1,RESTED'))))
except ValueError:
    pass
else:
    raise AssertionError('sequence gap accepted')
