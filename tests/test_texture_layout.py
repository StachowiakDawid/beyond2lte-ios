#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause
"""The Metal driver's texture layout (userspace/metal/scion/b2l_texture_layout.h): .atx snapshots are written and read
through it. Sizes, round trips, bounds (ASan), the mark at the end."""
from pathlib import Path
import subprocess, tempfile
ROOT = Path(__file__).resolve().parents[1]
PROGRAM = r'''
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include "b2l_texture_layout.h"
static void round_trip(unsigned format, unsigned plain, size_t w, size_t h, size_t levels, size_t slices) {
	struct b2l_txlay l;
	assert(b2l_txlay_make(&l, format, plain, w, h, levels, slices));
	uint8_t *mem = calloc(1, l.size);
	for (int pass = 0; pass < 2; pass++) for (size_t s = 0; s < slices; s++) for (size_t v = 0; v < levels; v++) {
		size_t lw = b2l_txlay_dim(w, v), lh = b2l_txlay_dim(h, v), n = (lw + l.bw - 1) / l.bw * l.bytes, rows = (lh + l.bh - 1) / l.bh;
		size_t row = n + 8;             /* a caller's own stride; the last row has no padding */
		uint8_t *a = malloc(row * rows - 8), *b = calloc(1, row * rows - 8);
		for (size_t i = 0; i < row * rows - 8; i++) a[i] = (uint8_t)(i * 31 + s * 7 + v * 101 + i / 253);
		if (pass == 0) assert(b2l_txlay_copy(&l, mem, s, v, 0, 0, lw, lh, a, row, true));
		assert(b2l_txlay_copy(&l, mem, s, v, 0, 0, lw, lh, b, row, false));
		for (size_t y = 0; y < rows; y++) assert(!memcmp(a + y * row, b + y * row, n));
		free(a); free(b);
	}
	assert(!b2l_txlay_finished(&l, mem, l.size));
	b2l_txlay_finish(&l, mem);
	assert(b2l_txlay_finished(&l, mem, l.size) && b2l_txlay_finished(&l, mem, l.size + 999) && !b2l_txlay_finished(&l, mem, l.size - 1));
	uint8_t px[256];                /* the mark did not land in the picture */
	size_t v = levels - 1, lw = b2l_txlay_dim(w, v), lh = b2l_txlay_dim(h, v);
	assert(b2l_txlay_copy(&l, mem, slices - 1, v, (lw - 1) / l.bw * l.bw, (lh - 1) / l.bh * l.bh, 1, 1, px, 0, false));
	size_t n = (lw + l.bw - 1) / l.bw * l.bytes, rows = (lh + l.bh - 1) / l.bh, at = (rows - 1) * (n + 8) + n - l.bytes;
	for (size_t i = 0; i < l.bytes; i++) assert(px[i] == (uint8_t)((at + i) * 31 + (slices - 1) * 7 + v * 101 + (at + i) / 253));
	free(mem);
}
int main(void) {
	struct b2l_txlay l;
	/* the snapshot ImageIO could not read: it needs 4181760 bytes of blocks */
	assert(b2l_txlay_make(&l, 204, 0, 1440, 2904, 1, 1) && l.size == 4181760 + 16 && l.row[0] == 5760 && l.rows[0] == 726);
	assert(b2l_txlay_make(&l, 212, 0, 1440, 2904, 1, 1) && l.size >= 1045440 + 16);
	round_trip(204, 0, 1440, 2904, 1, 1); round_trip(212, 0, 1440, 2904, 1, 1); round_trip(186, 0, 87, 87, 7, 1);
	round_trip(194, 0, 13, 5, 4, 6); round_trip(80, 4, 33, 17, 6, 2); round_trip(115, 8, 1, 1, 1, 1); round_trip(218, 0, 25, 25, 1, 1);
	/* refused */
	assert(!b2l_txlay_make(&l, 191, 0, 8, 8, 1, 1) && !b2l_txlay_make(&l, 130, 4, 8, 8, 1, 1) && !b2l_txlay_make(&l, 80, 0, 8, 8, 1, 1));
	assert(!b2l_txlay_make(&l, 80, 4, 0, 8, 1, 1) && !b2l_txlay_make(&l, 80, 4, 8, 8, 5, 1) && b2l_txlay_make(&l, 80, 4, 8, 8, 4, 1));
	assert(!b2l_txlay_make(&l, 80, 4, 20000, 8, 1, 1) && !b2l_txlay_make(&l, 80, 4, 8, 8, 16, 1) && !b2l_txlay_make(&l, 80, 4, 8, 8, 1, 0));
	uint8_t mem[4096], out[4096];
	assert(b2l_txlay_make(&l, 204, 0, 10, 10, 1, 1) && l.size <= sizeof mem);
	assert(b2l_txlay_copy(&l, mem, 0, 0, 0, 0, 10, 10, out, 48, false) && b2l_txlay_copy(&l, mem, 0, 0, 0, 0, 12, 12, out, 48, false));
	assert(!b2l_txlay_copy(&l, mem, 0, 0, 0, 0, 13, 10, out, 64, false) && !b2l_txlay_copy(&l, mem, 0, 0, 2, 0, 4, 4, out, 64, false));
	assert(!b2l_txlay_copy(&l, mem, 0, 0, 0, 0, 10, 10, out, 47, false) && !b2l_txlay_copy(&l, mem, 1, 0, 0, 0, 4, 4, out, 64, false));
	assert(!b2l_txlay_copy(&l, mem, 0, 1, 0, 0, 4, 4, out, 64, false) && !b2l_txlay_copy(&l, mem, 0, 0, 12, 0, 4, 4, out, 64, false));
	assert(!b2l_txlay_copy(&l, mem, 0, 0, 0, 0, (size_t)-1, 4, out, 64, false) && !b2l_txlay_copy(&l, NULL, 0, 0, 0, 0, 4, 4, out, 64, false));
	puts("texture layout tests passed"); return 0;
}
'''
with tempfile.TemporaryDirectory() as tmp:
    (Path(tmp) / 't.c').write_text(PROGRAM)
    subprocess.run(['clang', '-Wall', '-Wextra', '-Werror', '-Wno-sign-compare', '-g', '-fsanitize=address,undefined', '-I',
                    ROOT / 'userspace/metal/scion', Path(tmp) / 't.c', '-o', Path(tmp) / 't'], check=True)
    subprocess.run([Path(tmp) / 't'], check=True)
