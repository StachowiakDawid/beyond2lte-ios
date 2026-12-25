#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause
"""The small screen picture of the ADB shell (common/test/b2l_shot.h): sizes, averages, colour order, parts."""
from pathlib import Path
import subprocess, tempfile
ROOT = Path(__file__).resolve().parents[1]
PROGRAM = r'''
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "b2l_shot.h"
int main(void) {
	uint32_t ow = 0, oh = 0;
	assert(b2l_shot_size(1440, 2904, 3, &ow, &oh) == 480 * 968 * 2 && ow == 480 && oh == 968);
	assert(!b2l_shot_size(1440, 2904, 0, &ow, &oh) && !b2l_shot_size(1440, 2904, 1, &ow, &oh) && !b2l_shot_size(1440, 2904, 9, &ow, &oh));
	assert(!b2l_shot_size(9000, 10, 2, &ow, &oh) && b2l_shot_size(1, 1, 2, &ow, &oh) == 0);
	/* 7x5 at a third: 2x1, the odd column and rows are left out. Exact allocations for ASan. */
	uint8_t *in = malloc(7 * 5 * 4), *out = malloc(4);
	memset(in, 255, 7 * 5 * 4);
	for (int y = 0; y < 3; y++) for (int x = 0; x < 6; x++) {
		uint8_t *p = in + (y * 7 + x) * 4;
		p[0] = x < 3 ? 0 : 248; p[1] = 0; p[2] = x < 3 ? 248 : (uint8_t)(y * 9); p[3] = 77; }
	assert(b2l_shot_size(7, 5, 3, &ow, &oh) == 4 && ow == 2 && oh == 1);
	b2l_shot_shrink(in, 7, 3, ow, oh, out);
	assert(out[0] == 0 && out[1] == 0xf8);                          /* red */
	assert((out[2] | out[3] << 8) == ((9 >> 3) << 11 | 248 >> 3));   /* blue, red averages 9 */
	uint8_t got[8] = { 0 };
	assert(b2l_shot_part(out, 4, 0, got, 3) == 3 && !memcmp(got, out, 3) && got[3] == 0);
	assert(b2l_shot_part(out, 4, 3, got, 8) == 1 && got[0] == out[3]);
	assert(!b2l_shot_part(out, 4, 4, got, 8) && !b2l_shot_part(out, 4, (size_t)-1, got, 8) && !b2l_shot_part(NULL, 0, 0, got, 8));
	free(in); free(out); puts("small screen picture tests passed"); return 0;
}
'''
with tempfile.TemporaryDirectory() as tmp:
    (Path(tmp) / 't.c').write_text(PROGRAM)
    subprocess.run(['clang', '-Wall', '-Wextra', '-Werror', '-fsanitize=address,undefined', '-I', ROOT / 'common/test', Path(tmp) / 't.c', '-o', Path(tmp) / 't'], check=True)
    subprocess.run([Path(tmp) / 't'], check=True)
