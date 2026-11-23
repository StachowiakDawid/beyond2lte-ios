#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Run the actual b2l_ufs_core.c read path with and without batching on a synthetic disk."""
from pathlib import Path
import subprocess, tempfile
ROOT = Path(__file__).resolve().parents[1]
DEV = ROOT / 'xnu-overlay/bsd/dev'
disk = (DEV / 'b2l_ufs_disk.c').read_text()
enable = disk[disk.index('static void\nb2l_enable_read_batch(struct b2l_disk *d)'):disk.index('/* Whole-disk node, GPT and root probe')]
# Off unless asked for, and switched on only by a clean check.
assert 'enabled != 1' in enable and enable.count('d->reader.read_batch_bytes = ') == 1
assert enable.index('if (!error) {') < enable.index('d->reader.read_batch_bytes = B2L_UFS_MAX_IO_BYTES;')
assert disk.index('b2l_enable_read_batch(d);') < disk.index('b2l_probe_selected(d);\n\tlck_mtx_unlock')
TEST = r'''
#include <assert.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "b2l_ufs_core.h"
#define BS 4096u
#define BLOCKS 96u
static unsigned char disk[BLOCKS * BS], scratch[BS];
static unsigned commands, largest, short_device, fail_at;
static int rd(uint64_t lba, uint32_t blocks, void *out) {
 commands++; if (blocks > largest) largest = blocks;
 assert(blocks >= 1 && lba < BLOCKS && blocks <= BLOCKS - lba && blocks <= B2L_UFS_MAX_IO_BYTES / BS);
 if (fail_at && commands == fail_at) return EIO;
 /* A device that completes only the first block of a longer transfer. */
 uint32_t real = short_device && blocks > 1 ? 1 : blocks;
 memcpy(out, disk + lba * BS, (size_t)real * BS);
 memset((unsigned char *)out + (size_t)real * BS, 0, (size_t)(blocks - real) * BS);
 return 0;
}
static struct b2l_ufs_reader r = { BLOCKS, BS, rd, scratch, NULL, 0, 0, 0, 0 };
static unsigned read_all(uint64_t off, size_t n, unsigned char *out) {
 size_t done = 0; commands = largest = 0;
 assert(b2l_ufs_read_bytes(&r, off, n, out, &done) == 0 && done == n);
 return commands;
}
int main(void) {
 srand(11);
 for (size_t i = 0; i < sizeof(disk); i++) disk[i] = (unsigned char)(rand() | 1);
 assert(r.read_batch_bytes == 0);
 /* Batching off: one block per command, exactly as before. */
 unsigned char *a = malloc(40 * BS), *b = malloc(40 * BS);
 assert(read_all(0, 40 * BS, a) == 40 && largest == 1 && !memcmp(a, disk, 40 * BS));
 /* On: 64 KiB commands, same bytes. */
 r.read_batch_bytes = B2L_UFS_MAX_IO_BYTES;
 assert(read_all(0, 40 * BS, b) == 3 && largest == 16 && !memcmp(a, b, 40 * BS));
 assert(read_all(5 * BS, BS, b) == 1 && largest == 1 && !memcmp(b, disk + 5 * BS, BS));
 /* A smaller limit is respected; a limit below one block means off. */
 r.read_batch_bytes = 3 * BS + 100; assert(read_all(0, 9 * BS, b) == 3 && largest == 3);
 r.read_batch_bytes = BS - 1; assert(read_all(0, 4 * BS, b) == 4 && largest == 1);
 r.read_batch_bytes = 1u << 30; assert(read_all(0, 40 * BS, b) == 3 && largest == 16);   /* capped at 64 KiB */
 free(a); free(b);
 /* Any offset and length: identical bytes both ways, never more commands, and
  * nothing written past the caller's exact-size buffer (ASan). */
 for (unsigned round = 0; round < 4000; round++) {
  uint64_t off = (uint64_t)rand() % (BLOCKS * BS);
  size_t n = (size_t)rand() % (20 * BS + 7); if (n > BLOCKS * BS - off) n = BLOCKS * BS - off;
  unsigned char *x = malloc(n ? n : 1), *y = malloc(n ? n : 1);
  r.read_batch_bytes = 0; unsigned single = read_all(off, n, x);
  r.read_batch_bytes = B2L_UFS_MAX_IO_BYTES; unsigned batched = read_all(off, n, y);
  assert(!memcmp(x, y, n) && !memcmp(x, disk + off, n) && batched <= single);
  if (n >= 4 * BS) assert(batched < single);
  free(x); free(y);
 }
 /* A failed command stops the read and reports only what was completed. */
 { unsigned char *x = malloc(40 * BS); size_t done = 0; commands = 0; fail_at = 2;
   assert(b2l_ufs_read_bytes(&r, 0, 40 * BS, x, &done) == EIO && done == 16 * BS); fail_at = 0; free(x); }

 /* The device check. */
 static unsigned char probe[B2L_UFS_MAX_IO_BYTES];
 r.read_batch_bytes = 0;
 commands = 0; assert(b2l_ufs_read_batch_check(&r, 8, 16, probe) == 0 && commands == 17);
 assert(b2l_ufs_read_batch_check(&r, 8, 1, probe) == EINVAL && b2l_ufs_read_batch_check(&r, 8, 17, probe) == EINVAL);
 assert(b2l_ufs_read_batch_check(&r, BLOCKS - 4, 16, probe) == EINVAL && b2l_ufs_read_batch_check(&r, 8, 16, NULL) == EINVAL);
 /* Only the first block arrives: caught on populated blocks... */
 short_device = 1; assert(b2l_ufs_read_batch_check(&r, 8, 16, probe) == EIO);
 /* ...and an empty region, where that device would look fine, proves nothing. */
 memset(disk + 8 * BS, 0, 16 * BS);
 assert(b2l_ufs_read_batch_check(&r, 8, 16, probe) == EAGAIN);
 short_device = 0; assert(b2l_ufs_read_batch_check(&r, 8, 16, probe) == EAGAIN);
 /* Half populated but an empty last block is still not enough; a populated last block is. */
 for (unsigned i = 0; i < 15; i++) disk[(8 + i) * BS + 9] = 1;
 assert(b2l_ufs_read_batch_check(&r, 8, 16, probe) == EAGAIN);
 disk[23 * BS + 4095] = 7; assert(b2l_ufs_read_batch_check(&r, 8, 16, probe) == 0);
 memset(disk + 8 * BS, 0, 7 * BS); disk[8 * BS] = 0; assert(b2l_ufs_read_batch_check(&r, 8, 16, probe) == 0);   /* 9 of 16 */
 memset(disk + 15 * BS, 0, 2 * BS); assert(b2l_ufs_read_batch_check(&r, 8, 16, probe) == EAGAIN);              /* 7 of 16 */
 /* Read errors in either phase are returned as they are. */
 commands = 0; fail_at = 1; assert(b2l_ufs_read_batch_check(&r, 40, 16, probe) == EIO);
 commands = 0; fail_at = 5; assert(b2l_ufs_read_batch_check(&r, 40, 16, probe) == EIO); fail_at = 0;
 puts("UFS batched reads: off by default, same bytes in fewer commands, 64 KiB cap, device check catches short transfers and refuses empty regions PASS");
 return 0;
}
'''
with tempfile.TemporaryDirectory(prefix='b2l-ufs-batch-') as td:
    d = Path(td); (d / 't.c').write_text(TEST)
    subprocess.run(['clang', '-std=c11', '-Wall', '-Wextra', '-Werror', '-fsanitize=address,undefined', '-DB2L_UFS_HOST_TEST', '-I', str(DEV),
                    str(d / 't.c'), str(DEV / 'b2l_ufs_core.c'), '-o', str(d / 't')], check=True)
    subprocess.run([str(d / 't')], check=True)
