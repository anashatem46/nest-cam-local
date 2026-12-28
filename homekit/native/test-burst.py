"""Extract aggregate counters only. Optional args: Step 2 and IDR supervisor logs."""
from pathlib import Path
import re
import subprocess as sp
import sys
import tempfile

# rx, generated PLC, total sent, sent real (unknown on Step 2), stale real,
# max dequeue gap, max packets/turn, max RTSP callback, max pacer lateness
SUMMARY = [(537, 15, 536, None, None, 642, 18, 128, 95),
           (1488, 105, 1040, 952, 536, 677, 47, 56, 392),
           (1138, 62, 661, 613, 525, 692, 39, 31, 164),
           (1527, 90, 1144, 1069, 458, 748, 44, 28, 220),
           (581, 38, 399, 376, 205, 863, 47, 25, 303)]


def parse(path):
    session = None
    for line in Path(path).read_text(errors='replace').splitlines():
        if '[hap] talkback(' in line:
            session = re.search(r'rx=(\d+) dec=\d+ plc=(\d+) ok=(\d+)(?:\(real=(\d+))?', line)
        elif session and '[hap] talkback-diag(' in line:
            gap = re.search(r'dt\(\d+/\d+/(\d+)', line)[1]
        elif session and '[hap] talkback-ring(' in line:
            stale, tlat, cb, burst = re.search(
                r'stale=\d+(?:\(r=(\d+))?.*tlat=(\d+)ms.*rtsp=(\d+)ms.*burst=(\d+)', line).groups()
            yield tuple(int(x) if x is not None else None
                        for x in (*session.groups(), stale, gap, burst, cb, tlat))
            session = None


if len(sys.argv) > 1:
    assert len(sys.argv) == 3
    assert [list(parse(p)) for p in sys.argv[1:]] == [SUMMARY[:1], SUMMARY[1:]]
rx, _, _, real, stale, *_ = map(sum, zip(*SUMMARY[1:]))
assert rx == real + stale
print(f'Four recorded sessions: original {real}/{rx}, stale {stale} ({100*stale/rx:.1f}%)', flush=True)
with tempfile.TemporaryDirectory() as tmp:
    exe = Path(tmp) / 'replay'
    sp.run(['clang', '-std=c11', '-Wall', '-Wextra', '-Werror', '-O1',
            '-fsanitize=address,undefined', '-fno-sanitize-recover=all',
            'test-burst.c', 'talk_pacer.c', '-o', exe], check=True, cwd=Path(__file__).parent)
    sp.run([exe, *(str(x) for row in SUMMARY for x in row[5:7])], check=True)
