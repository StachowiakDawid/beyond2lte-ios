#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause
"""Run the actual key-image cache directory seeding against a small in-memory tree."""
from pathlib import Path
import subprocess, tempfile
ROOT = Path(__file__).resolve().parents[1]
s = (ROOT / 'xnu-overlay/bsd/kern/b2l_userspace_seed.h').read_text()
a = s.index('static int b2l_user_directory('); b = s.index('static int b2l_gpu_ui_ready;')
actual = s[a:b]
assert 'b2l_keyboard_cache_directories(ctx);' in s[s.index('static void b2l_userspace_before_init'):]
PRE = r'''
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <sys/types.h>
enum vtype { VREG, VDIR };
struct node { char path[128]; int type, uid, gid, mode, used, foreign, synced; };
typedef struct node *vnode_t; typedef int vfs_context_t;
static struct node nodes[16];
static struct node *find(const char *p, size_t n) {
 for (unsigned i = 0; i < 16; i++) if (nodes[i].used && strlen(nodes[i].path) == n && !strncmp(nodes[i].path, p, n)) return &nodes[i];
 return NULL;
}
static struct node *add(const char *p, int type, int uid, int mode) {
 for (unsigned i = 0; i < 16; i++) if (!nodes[i].used) {
  nodes[i] = (struct node){ .type = type, .uid = uid, .gid = uid, .mode = mode, .used = 1 };
  strcpy(nodes[i].path, p); return &nodes[i]; }
 assert(0); return NULL;
}
struct nameidata { vnode_t ni_dvp, ni_vp; int ni_flag; const char *path;
 struct { int cn_flags; const char *cn_nameptr; int cn_namelen, cn_hash; } ni_cnd; };
#define CREATE 1
#define OP_MKDIR 2
#define LOCKPARENT 4
#define UIO_SYSSPACE 0
#define NAMEI_NOFOLLOW_ANY 8
#define WILLBEDIR 16
#define MNT_WAIT 1
#define VNODE_UPDATE_NAME 1
#define VNODE_UPDATE_PARENT 2
#undef CAST_USER_ADDR_T
#define CAST_USER_ADDR_T(p) (p)
#define NDINIT(nd,op,aud,fl,seg,p,ctx) do { memset(nd, 0, sizeof(*(nd))); (nd)->path = (p); (void)(ctx); } while (0)
static int lookups, dones, mkdirs, puts_, fail_mkdir, fail_sync;
static int namei(struct nameidata *nd) {
 lookups++;
 assert((nd->ni_flag & NAMEI_NOFOLLOW_ANY) && (nd->ni_cnd.cn_flags & WILLBEDIR));
 const char *slash = strrchr(nd->path, '/');
 nd->ni_dvp = find(nd->path, (size_t)(slash - nd->path));
 if (!nd->ni_dvp) return ENOENT;
 nd->ni_vp = find(nd->path, strlen(nd->path));
 nd->ni_cnd.cn_nameptr = slash + 1; nd->ni_cnd.cn_namelen = (int)strlen(slash + 1);
 return 0;
}
static void lookup_done(struct nameidata *nd) { (void)nd; dones++; }
static bool root_type(vnode_t vp, enum vtype t) { return vp && vp->type == (int)t && !vp->foreign; }
struct vnode_attr { int va_type, va_mode, va_uid, va_gid; };
#define VATTR_INIT(a) memset(a, 0, sizeof(*(a)))
#define VATTR_SET(a,f,v) ((a)->f = (v))
static int vn_mkdir(vnode_t dvp, vnode_t *vpp, struct nameidata *nd, struct vnode_attr *va, vfs_context_t ctx) {
 (void)ctx; assert(dvp == nd->ni_dvp && !nd->ni_vp && va->va_type == VDIR); mkdirs++;
 if (fail_mkdir) return EIO;
 struct node *n = add(nd->path, VDIR, va->va_uid, va->va_mode); n->gid = va->va_gid; *vpp = n; return 0;
}
static void vnode_update_identity(vnode_t vp, vnode_t dvp, const char *name, int len, int hash, int flags) {
 (void)hash; assert(vp && dvp && name && len > 0 && flags == 3);
}
static int VNOP_FSYNC(vnode_t vp, int how, vfs_context_t ctx) { (void)how; (void)ctx; if (fail_sync) return EIO; vp->synced++; return 0; }
static void vnode_put(vnode_t vp) { assert(vp); puts_++; }
static char line[256];
#define printf(...) snprintf(line, sizeof(line), __VA_ARGS__)
'''
POST = r'''
#undef printf
#define KB "/private/var/mobile/Library/Caches/com.apple.keyboards"
static void reset(int caches) {
 memset(nodes, 0, sizeof(nodes)); lookups = dones = mkdirs = puts_ = fail_mkdir = fail_sync = 0; line[0] = 0;
 add("/private/var/mobile/Library", VDIR, 501, 0755);
 if (caches) add("/private/var/mobile/Library/Caches", VDIR, 501, 0755);
}
int main(void) {
 /* Fresh root: both levels are made for mobile, synced, and every lookup is finished. */
 reset(1); b2l_keyboard_cache_directories(0);
 struct node *k = find(KB, strlen(KB)), *i = find(KB "/images", strlen(KB "/images"));
 assert(k && i && k->type == VDIR && i->type == VDIR);
 assert(k->uid == 501 && k->gid == 501 && k->mode == 0755 && i->uid == 501 && i->gid == 501 && i->mode == 0755);
 assert(mkdirs == 2 && lookups == 2 && dones == 2 && puts_ == 2 && k->synced >= 1 && i->synced == 1);
 assert(strstr(line, "keyboards=0 images=0"));
 /* Second boot: nothing is made or changed. */
 lookups = dones = mkdirs = 0; k->uid = 0; k->mode = 0700; b2l_keyboard_cache_directories(0);
 assert(!mkdirs && lookups == 2 && dones == 2 && k->uid == 0 && k->mode == 0700);
 /* Only the inner level missing. */
 reset(1); add(KB, VDIR, 501, 0755); b2l_keyboard_cache_directories(0);
 assert(mkdirs == 1 && find(KB "/images", strlen(KB "/images"))->uid == 501);
 /* No Caches directory: one failed lookup, nothing made, inner level not tried. */
 reset(0); b2l_keyboard_cache_directories(0);
 assert(!mkdirs && lookups == 1 && dones == 0 && !find(KB, strlen(KB)));
 /* A file in the way, a parent on another volume, and I/O errors are left alone. */
 reset(1); add(KB, VREG, 501, 0644); b2l_keyboard_cache_directories(0);
 assert(!mkdirs && lookups == 1 && dones == 1 && find(KB, strlen(KB))->type == VREG);
 reset(1); find("/private/var/mobile/Library/Caches", 34)->foreign = 1; b2l_keyboard_cache_directories(0);
 assert(!mkdirs && lookups == 1 && dones == 1);
 reset(1); fail_mkdir = 1; b2l_keyboard_cache_directories(0); assert(mkdirs == 1 && lookups == 1 && dones == 1 && !puts_);
 reset(1); fail_sync = 1; b2l_keyboard_cache_directories(0); assert(mkdirs == 1 && lookups == 1 && dones == 1 && puts_ == 1);
 puts("Keyboard cache directories: made for mobile when absent, existing ones untouched, missing parent/file/foreign volume/I-O errors contained PASS");
 return 0;
}
'''
with tempfile.TemporaryDirectory(prefix='b2l-kbd-dirs-') as td:
    d = Path(td); (d / 't.c').write_text(PRE + actual + POST)
    subprocess.run(['clang', '-std=c11', '-Wall', '-Wextra', '-Werror', '-fsanitize=address,undefined', str(d / 't.c'), '-o', str(d / 't')], check=True)
    subprocess.run([str(d / 't')], check=True)
