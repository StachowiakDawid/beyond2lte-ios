#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause
"""The kernel side of offering the GLES compositor library to backboardd.

Runs the real code of b2l_gles_seed.h: the large-payload writer (prefix resume
across chunk boundaries, refusal of foreign or corrupt files, read-back before
success, nothing written when only verifying), and the per-start decision
(off without b2l_gles=1, off without a library, first backboardd of a boot
only unless b2l_gles_retry=1).
"""
from pathlib import Path
import subprocess, tempfile
ROOT = Path(__file__).resolve().parents[1]
HEADER = ROOT / 'xnu-overlay/bsd/kern/b2l_gles_seed.h'
text = HEADER.read_text()
a = text.index('const char *\nb2l_gles_exec_setting(void)')
b = text.index('#endif /* !B2L_GLES_SEED_TEST */')
decision = text[a:b]
WRITER = r'''
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include <errno.h>
#include <sys/types.h>
#include <stdio.h>
typedef char *caddr_t; typedef int vfs_context_t;
enum vtype { VREG, VDIR };
struct node { unsigned char data[5000]; off_t bytes; unsigned owner, mode, links; int type; };
typedef struct node *vnode_t;
struct vnode_attr { unsigned va_uid, va_mode, va_nlink; off_t va_data_size; };
static bool root_type(vnode_t vp, enum vtype t) { return vp && vp->type == (int)t; }
#define VATTR_INIT(p) memset(p, 0, sizeof(*(p)))
#define VATTR_WANTED(p, x) ((void)0)
#define VATTR_IS_SUPPORTED(p, x) 1
#define UIO_READ 0
#define UIO_WRITE 1
#define UIO_SYSSPACE 0
#define MNT_WAIT 1
static int fail_write, fail_read, fail_sync, writes, reads, syncs, largest;
static int vnode_getattr(vnode_t p, struct vnode_attr *v, int ctx) { (void)ctx; *v = (struct vnode_attr){ p->owner, p->mode, p->links, p->bytes }; return 0; }
static int kauth_cred_get(void) { return 0; } static int current_proc(void) { return 0; }
static int vn_rdwr(int op, vnode_t p, caddr_t data, int n, off_t at, int space, int flags, int cred, int *resid, int proc) {
 (void)space; (void)cred; (void)proc; assert(!flags && n > 0 && at >= 0 && (size_t)(at + n) <= sizeof(p->data)); *resid = 0;
 if (n > largest) largest = n;
 if (op == UIO_READ) { reads++; if (fail_read && reads == fail_read) return EIO; assert(at + n <= p->bytes); memcpy(data, p->data + at, n); return 0; }
 writes++; assert(at == p->bytes);
 if (fail_write && writes == fail_write) { int partial = n / 2; memcpy(p->data + at, data, partial); p->bytes = at + partial; return EIO; }
 memcpy(p->data + at, data, n); p->bytes = at + n; return 0;
}
static int VNOP_FSYNC(vnode_t p, int flags, int ctx) { (void)p; (void)flags; (void)ctx; syncs++; return fail_sync ? EIO : 0; }
#define B2L_GLES_SEED_TEST 1
#define B2L_GLES_WRITE_CHUNK 1000u
#define B2L_GLES_READ_CHUNK 300u
#include "b2l_gles_seed.h"
static unsigned char payload[4321], scratch[B2L_GLES_READ_CHUNK + 8]; static struct node n;
static void reset(void) { memset(&n, 0, sizeof n); n.type = VREG; n.mode = 0755; n.links = 1; fail_write = fail_read = fail_sync = writes = reads = syncs = largest = 0;
 memset(scratch, 0x5a, sizeof scratch); }
#define SYNC(writing) b2l_gles_sync_payload(&n, payload, sizeof payload, writing, scratch, 0)
int main(void) {
 for (size_t i = 0; i < sizeof payload; i++) payload[i] = (unsigned char)(i * 37 + 13);
 /* Any prefix already there is kept and the rest written, in chunks. */
 size_t prefixes[] = { 0, 1, 299, 300, 301, 999, 1000, 1001, 4320, sizeof payload };
 for (unsigned i = 0; i < sizeof prefixes / sizeof prefixes[0]; i++) {
  reset(); n.bytes = (off_t)prefixes[i]; memcpy(n.data, payload, prefixes[i]);
  assert(!SYNC(true) && n.bytes == sizeof payload && !memcmp(n.data, payload, sizeof payload) && syncs == 1);
  assert(writes == (int)((sizeof payload - prefixes[i] + 999) / 1000) && largest <= 1000);
  for (unsigned k = B2L_GLES_READ_CHUNK; k < sizeof scratch; k++) assert(scratch[k] == 0x5a);
 }
 /* A failed write leaves a prefix that the next run completes. */
 reset(); fail_write = 3; assert(SYNC(true) == EIO && n.bytes == 2500 && !syncs);
 fail_write = 0; assert(!SYNC(true) && !memcmp(n.data, payload, sizeof payload));
 /* Files that are not ours to extend: nothing is written. */
 for (unsigned fault = 0; fault < 9; fault++) {
  reset(); n.bytes = 700; memcpy(n.data, payload, 700);
  switch (fault) { case 0: n.owner = 501; break; case 1: n.mode = 0777; break; case 2: n.links = 2; break;
   case 3: n.type = VDIR; break; case 4: n.bytes = -1; break; case 5: n.bytes = 4999; break;
   case 6: n.data[0] ^= 1; break; case 7: n.data[699] ^= 1; break; case 8: fail_read = 2; break; }
  assert(SYNC(true) && !writes && !syncs);
 }
 /* Not durable, not done. A wrong byte found on read-back is an error. */
 reset(); fail_sync = 1; assert(SYNC(true) == EIO);
 /* Verifying only: exact size, exact bytes, two links allowed, no writes. */
 reset(); n.bytes = sizeof payload; n.links = 2; memcpy(n.data, payload, sizeof payload);
 assert(!SYNC(false) && !writes && !syncs);
 n.data[4000] ^= 1; assert(SYNC(false) == EIO && !writes);
 n.data[4000] ^= 1; n.bytes--; assert(SYNC(false) == EINVAL);
 n.bytes++; n.links = 3; assert(SYNC(false) == EINVAL);
 /* Bounds. */
 reset(); assert(b2l_gles_sync_payload(&n, payload, 0, true, scratch, 0) == EINVAL);
 assert(b2l_gles_sync_payload(&n, payload, B2L_GLES_PAYLOAD_LIMIT + 1, true, scratch, 0) == EINVAL);
 puts("PASS");
 return 0;
}
'''
DECISION = r'''
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
static int arg_gles = -1, arg_retry = -1, lines;
static int PE_parse_boot_argn(const char *name, void *value, int size) {
 int v = !strcmp(name, "b2l_gles") ? arg_gles : !strcmp(name, "b2l_gles_retry") ? arg_retry : (assert(0), -1);
 assert(size == 4); if (v < 0) return 0; *(uint32_t *)value = (uint32_t)v; return 1;
}
static int32_t OSIncrementAtomic(int32_t *v) { return (*v)++; }
#define printf(...) (lines++)
static int b2l_gles_ready; static int32_t b2l_gles_given;
static const char b2l_gles_setting[] = "DYLD_INSERT_LIBRARIES=a:b";
''' + decision + r'''
#undef printf
int main(void) {
 /* Off by default, with or without a library. */
 assert(!b2l_gles_exec_setting());
 b2l_gles_ready = 1; assert(!b2l_gles_exec_setting());
 arg_gles = 0; assert(!b2l_gles_exec_setting());
 arg_gles = 2; assert(!b2l_gles_exec_setting());
 /* On, but nothing to load. */
 arg_gles = 1; b2l_gles_ready = 0; assert(!b2l_gles_exec_setting());
 /* None of that counted as a start. */
 assert(b2l_gles_given == 0 && lines == 0);
 /* The first backboardd gets it; later ones in the same boot do not. */
 b2l_gles_ready = 1;
 assert(b2l_gles_exec_setting() == b2l_gles_setting && lines == 1);
 assert(!b2l_gles_exec_setting() && lines == 2);
 assert(!b2l_gles_exec_setting() && !b2l_gles_exec_setting() && lines == 2);
 /* Unless retries are asked for, which a plan can do at any time. */
 arg_retry = 1; assert(b2l_gles_exec_setting() == b2l_gles_setting);
 arg_retry = 0; assert(!b2l_gles_exec_setting());
 /* Switched off again mid-boot. */
 arg_gles = 0; arg_retry = 1; assert(!b2l_gles_exec_setting());
 puts("PASS");
 return 0;
}
'''
with tempfile.TemporaryDirectory() as tmp:
    for name, code in (('writer', WRITER), ('decision', DECISION)):
        src = Path(tmp) / (name + '.c')
        src.write_text(code)
        exe = Path(tmp) / name
        subprocess.run(['clang', '-std=gnu11', '-g', '-Wall', '-Wextra', '-Werror', '-fsanitize=address,undefined',
                        '-I', str(HEADER.parent), str(src), '-o', str(exe)], check=True)
        run = subprocess.run([str(exe)], capture_output=True, text=True, timeout=60)
        assert run.returncode == 0 and run.stdout.strip() == 'PASS', name + run.stdout + run.stderr[-1500:]
seed = (ROOT / 'xnu-overlay/bsd/kern/b2l_userspace_seed.h').read_text()
# Published only after the translator's library, which it is loaded beside.
assert 'if(!error)b2l_gles_publish(ctx);' in seed[seed.index('static void b2l_gpu_ui_publish'):]
assert seed.index('#include "b2l_gles_seed.h"') > seed.index('#include "b2l_gpu_payload.h"')
print('gles seed tests passed')
