#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""What the card did during the start of iOS, from a log with B2L SD TRACE lines.

usage: sd-trace.py LOG [--until MS] [--from MS] [--top N]
LOG comes from pull-b2l-log.py. Prints the transfers by kind and size, what was
read more than once, how long a read takes before its first byte, and what
fixed read sizes would have cost for the same page-ins. Reads LOG only."""
import argparse
from collections import Counter
from pathlib import Path
import re

LINE = re.compile(r'B2L SD TRACE (\d+):((?:[prmaw][0-9a-f]+,[0-9a-f]+,[0-9a-f]+,[0-9a-f]+ ?)+)')
NAMES = {'p': 'page-in', 'r': 'file read', 'm': 'metadata', 'a': 'read-ahead', 'w': 'write'}
UNIT = 32            # blocks in 16 KiB, a page
MIB = 1 << 20


def parse(text):
    """[(kind, block, blocks, ms, us)], and the numbers of missing entries."""
    out, missing, expect = [], 0, 0
    ms = 0
    for match in LINE.finditer(text):
        first = int(match[1])
        if first < expect:
            raise ValueError(f'entry {first} after {expect}: more than one boot in this log?')
        missing += first - expect
        entries = match[2].split()
        for entry in entries:
            block, blocks, delta, time = (int(x, 16) for x in entry[1:].split(','))
            ms += delta
            out.append((entry[0], block, blocks, ms, time * 10))
        expect = first + len(entries)
    end = re.search(r'B2L SD TRACE begin: entries=(\d+) lost=(\d+)', text)
    if end:
        missing += int(end[1]) - expect + int(end[2])
    return out, missing


def repeats(trace):
    """Per kind: bytes read again. A write makes its blocks new. Also how often each
    page was read. In pages, so a part of a page read after another part counts
    only from the second time on that the same blocks are asked for."""
    seen, again, times = {}, Counter(), Counter()
    for kind, block, blocks, _, _ in trace:
        for unit in range(block // UNIT, (block + blocks - 1) // UNIT + 1):
            low, high = max(block, unit * UNIT) - unit * UNIT, min(block + blocks, (unit + 1) * UNIT) - unit * UNIT
            mask = (1 << high) - (1 << low)
            old = seen.get(unit, 0)
            if kind == 'w':
                seen[unit] = old & ~mask
                continue
            again[kind] += bin(old & mask).count('1') * 512
            times[unit] += 1
            seen[unit] = old | mask
    return again, times


def fit(trace):
    """Least squares over reads: us = start + blocks * per_block."""
    points = [(b, us) for k, _, b, _, us in trace if k != 'w']
    n = len(points)
    if n < 2:
        return 0.0, 0.0
    mx, my = sum(p[0] for p in points) / n, sum(p[1] for p in points) / n
    var = sum((p[0] - mx) ** 2 for p in points)
    slope = sum((p[0] - mx) * (p[1] - my) for p in points) / var if var else 0.0
    return my - slope * mx, slope


def aligned(trace, kib):
    """Distinct aligned chunks of this size the page-ins touch."""
    size, chunks = kib * 2, set()
    for kind, block, blocks, _, _ in trace:
        if kind == 'p':
            chunks.update(range(block // size, (block + blocks - 1) // size + 1))
    return len(chunks)


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument('log', type=Path)
    p.add_argument('--from', dest='start', type=int, default=0, metavar='MS')
    p.add_argument('--until', type=int, default=1 << 40, metavar='MS')
    p.add_argument('--top', type=int, default=8)
    a = p.parse_args()
    trace, missing = parse(a.log.read_text(errors='replace'))
    if not trace:
        raise SystemExit('no B2L SD TRACE lines (they are written from three minutes after power-on)')
    trace = [t for t in trace if a.start <= t[3] < a.until]
    if not trace:
        raise SystemExit('nothing in that time')
    print(f'{len(trace)} transfers, {trace[0][3]} to {trace[-1][3]} ms' + (f'; {missing} MISSING' if missing else ''))
    again, times = repeats(trace)
    for kind, name in NAMES.items():
        own = [t for t in trace if t[0] == kind]
        if not own:
            continue
        size, us = sum(t[2] for t in own) * 512, sum(t[4] for t in own)
        text = f'{name:10} {len(own):7} {size / MIB:8.1f} MiB {us / 1e6:6.1f} s  {size / 1024 / len(own):6.1f} KiB {us / 1000 / len(own):5.2f} ms each'
        if kind != 'w':
            text += f'; read before {again[kind] / MIB:.1f} MiB ({100 * again[kind] / size:.0f} %)'
        print(text)
    reads = sum(t[2] for t in trace if t[0] != 'w') * 512
    if reads:
        print(f'all reads  {reads / MIB:.1f} MiB, again {sum(again.values()) / MIB:.1f} MiB')
        print('pages by how often read:', ', '.join(f'{k}x {v}' for k, v in sorted(Counter(times.values()).items())[:10]))
        most = times.most_common(a.top)
        print('most read pages (first block: times):', ', '.join(f'{u * UNIT}: {n}' for u, n in most if n > 1) or 'none')
    start, slope = fit(trace)
    if slope > 0:
        print(f'a read costs about {start / 1000:.2f} ms and then {512 / slope:.0f} MB/s')
        if any(t[0] == 'p' for t in trace):
            print('the same page-ins as aligned reads of a fixed size:')
            for kib in (32, 64, 128, 256, 512):
                n = aligned(trace, kib)
                print(f'  {kib:4} KiB {n:7} reads {n * kib / 1024:8.1f} MiB {n * (start + slope * kib * 2) / 1e6:6.1f} s')


if __name__ == '__main__':
    main()
