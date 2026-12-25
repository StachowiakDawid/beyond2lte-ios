#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""b2l_sd_trace.h and b2l_pagein_bytes of the driver, as they are, against
scripts/sd-trace.py: what the kernel writes is what the reader gets."""
import importlib.util
from pathlib import Path
import random
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
DEV = ROOT / 'xnu-overlay/bsd/dev'
spec = importlib.util.spec_from_file_location('sd_trace', ROOT / 'scripts/sd-trace.py')
reader = importlib.util.module_from_spec(spec)
spec.loader.exec_module(reader)
disk = (DEV / 'b2l_ufs_disk.c').read_text()
pagein = disk[disk.index('static unsigned\nb2l_pagein_bytes('):disk.index('static void\nb2l_pagein_size(void)')]
# UFS as the root keeps XNU's size; the trace never delays the system's start.
assert 'if (b2l_root_on_card()) b2l_pagein_size();' in disk
worker = disk[disk.index('b2l_sd_trace_worker(__unused'):disk.index('/* Boot argument b2l_sd_trace=1')]
assert worker.index('B2L_SD_TRACE_MS) IOSleep') < worker.index('.open = 0') < worker.index('b2l_sd_trace_line(')

random.seed(1)
entries, ms = [], 19000
for i in range(3000):
    ms += random.choice((0, 0, 1, 3, 70000 if i == 1500 else 2))
    size = random.choice((1, 8, 32, 96, 256, 1024))
    entries.append((random.choice('prmaw'), random.randrange(122138624), size, ms, 450 + 5 * size // 10 * 10 + random.randrange(0, 200, 10)))
entries += [('w', 0xffffffff, 0xffff, ms, 0xfffffff0 // 10 * 10), ('p', 0, 1, ms, 0)]
TEST = r'''
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define B_READ 1
#define B_ASYNC 2
#define B_CLUSTER 0x40
#define B_PAGEIO 0x80
#include "b2l_sd_trace.h"
PAGEIN
int main(void)
{
	struct b2l_sd_trace t = { .capacity = COUNT, .open = 1, .entry = malloc(COUNT * sizeof(struct b2l_sd_trace_entry)) };
	char kind, *line = malloc(1000); unsigned block, blocks, at = 0; unsigned long long ms, us; size_t n;
	while (scanf(" %c %u %u %llu %llu", &kind, &block, &blocks, &ms, &us) == 5) b2l_sd_trace_add(&t, kind, block, blocks, ms, us);
	assert(t.count == COUNT && !t.lost);
	b2l_sd_trace_add(&t, 'p', 1, 1, 1, 1); assert(t.count == COUNT && t.lost == 1);
	printf("noise B2L SD TRACE begin: entries=%u lost=0 until_ms=1\n", t.count);
	while ((n = b2l_sd_trace_line(&t, &at, line, 1000))) {
		assert(n < 1000 && line[n - 1] == '\n' && !memchr(line, 0, n));
		printf("half a line of somebody else "); fwrite(line, 1, n, stdout); puts("B2L CS: something");
	}
	assert(at == t.count);
	free(line); free(t.entry);
	/* The size asked for, or 0: too small, too big, no whole pages. */
	assert(b2l_pagein_bytes(128, 16384, 524288) == 131072 && b2l_pagein_bytes(32, 16384, 524288) == 32768);
	assert(b2l_pagein_bytes(16, 16384, 524288) == 16384 && b2l_pagein_bytes(512, 16384, 524288) == 524288);
	assert(!b2l_pagein_bytes(0, 16384, 524288) && !b2l_pagein_bytes(8, 4096, 524288) && !b2l_pagein_bytes(1024, 16384, 524288));
	assert(!b2l_pagein_bytes(100, 16384, 524288) && !b2l_pagein_bytes(512, 16384, 262144) && !b2l_pagein_bytes(4194432, 16384, 524288));
	return 0;
}
'''.replace('PAGEIN', pagein).replace('COUNT', str(len(entries)))
with tempfile.TemporaryDirectory(prefix='b2l-sd-trace-') as td:
    source, binary, log = Path(td) / 't.c', Path(td) / 't', Path(td) / 'log.txt'
    source.write_text(TEST)
    subprocess.run(['clang', '-std=gnu11', '-Wall', '-Wextra', '-Werror', '-Wno-unused-function', '-g',
                    '-fsanitize=address,undefined', '-I' + str(DEV), str(source), '-o', str(binary)], check=True)
    given = '\n'.join(' '.join(map(str, e)) for e in entries)
    text = subprocess.run([str(binary)], input=given, check=True, capture_output=True, text=True).stdout
    got, missing = reader.parse(text)
    assert got == entries and not missing
    # A line the log lost is reported, and the rest still read.
    lines = text.splitlines(True)
    cut = next(i for i, l in enumerate(lines) if 'TRACE' in l and i > 20)
    got, missing = reader.parse(''.join(lines[:cut] + lines[cut + 1:]))
    assert missing and len(got) + missing == len(entries)
    log.write_text(text)
    out = subprocess.run(['python3', str(ROOT / 'scripts/sd-trace.py'), str(log)], check=True, capture_output=True, text=True).stdout
    assert f'{len(entries)} transfers' in out and 'MISSING' not in out and '128 KiB' in out

# Repeats: the same blocks again, not their neighbours; a write makes them new.
T = lambda k, b, n: (k, b, n, 0, 0)
again, times = reader.repeats([T('p', 0, 64), T('p', 32, 64), T('a', 0, 8), T('r', 96, 8), T('r', 104, 8), T('w', 96, 8), T('r', 96, 16)])
assert again == {'p': 32 * 512, 'a': 8 * 512, 'r': 8 * 512} and times[1] == 2 and times[3] == 3
# 450 us and 5 us a block come back out.
start, slope = reader.fit([('p', 0, n, 0, 450 + 5 * n) for n in (32, 64, 128)] + [('w', 0, 1, 0, 99999)])
assert abs(start - 450) < 1e-6 and abs(slope - 5) < 1e-6
assert reader.aligned([T('p', 60, 8), T('p', 0, 1), T('r', 5000, 1)], 32) == 2 and reader.aligned([T('p', 60, 8)], 64) == 1
print('SD trace: kernel text, reader, repeats and page-in size tests passed')
