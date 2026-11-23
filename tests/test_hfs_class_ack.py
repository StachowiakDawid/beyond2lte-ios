#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause
"""Stage the opt-in protection-class acknowledgement and run the staged code.

Always runs on a reduced hfs_vnops.c holding the revision-2 anchors; when a
staged tree is given (argv[1], or ./xnu) it also runs on the real file,
transformed in memory if it is still revision 2. Nothing is written.
"""
import importlib.util, pathlib, subprocess, sys, tempfile
ROOT = pathlib.Path(__file__).resolve().parents[1]
spec = importlib.util.spec_from_file_location('stage_hfs', ROOT / 'scripts/stage-hfs.py')
stage = importlib.util.module_from_spec(spec); spec.loader.exec_module(stage)

REDUCED = '''#include <sys/namei.h>
#include <sys/content_protection.h>

#if defined(ARM64_BOARD_CONFIG_B2L) && !CONFIG_PROTECT
static int hfs_b2l_unencrypted_setclass(struct vnode_attr *vap)
{
    if (!VATTR_IS_ACTIVE(vap, va_dataprotect_class)) return 0;
    if (vap->va_dataprotect_class != PROTECTION_CLASS_D) return ENOTSUP;
    VATTR_SET_SUPPORTED(vap, va_dataprotect_class);
    return 0;
}
#endif

int
hfs_vnop_setattr(struct vnop_setattr_args *ap)
{
#if defined(ARM64_BOARD_CONFIG_B2L) && !CONFIG_PROTECT
    int class_error = hfs_b2l_unencrypted_setclass(vap);
    if (class_error) return class_error;
#endif

\torig_ctime = VTOC(vp)->c_ctime;
}

int
hfs_makenode(struct vnode *dvp, struct vnode **vpp, struct componentname *cnp,
             struct vnode_attr *vap, vfs_context_t ctx)
{
#if CONFIG_PROTECT
\tint protected_mount = 0;\t
#endif

\tif ((error = hfs_lock(VTOC(dvp), HFS_EXCLUSIVE_LOCK, HFS_LOCK_DEFAULT)))
\t\treturn (error);
}
'''

FIXTURE = r'''
#include <assert.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#define PROTECTION_CLASS_D 4
#define PROTECTION_CLASS_MIN 1
#define PROTECTION_CLASS_MAX 7
struct vnode_attr { unsigned active, supported; uint32_t va_dataprotect_class; };
#define VATTR_IS_ACTIVE(v,a) ((v)->active)
#define VATTR_SET_SUPPORTED(v,a) ((v)->supported=1)
static int arg_present, parses; static uint32_t arg_value;
static int PE_parse_boot_argn(const char *name, void *out, int bytes) {
 assert(!strcmp(name, "b2l_hfs_class_ack") && bytes == 4); parses++;
 if (arg_present) memcpy(out, &arg_value, 4);
 return arg_present;
}
%(helpers)s
/* The staged call sites, as hfs_vnop_setattr and hfs_makenode use them. */
static int setattr_site(struct vnode_attr *vap) {
%(call)s
    return class_error;
}
static void create_site(struct vnode_attr *vap) {
%(create)s
}
int main(void) {
 for (int mode = 0; mode < 4; mode++) {            /* absent, 0, 1, 2 */
  arg_present = mode > 0; arg_value = mode == 3 ? 2 : (uint32_t)(mode == 2);
  int on = mode == 2;
  struct vnode_attr v = {0, 0, 2};
  /* Not asked: nothing is answered and the argument is not even read. */
  parses = 0; assert(setattr_site(&v) == 0 && !v.supported); create_site(&v); assert(!v.supported && !parses);
  for (uint32_t c = 0; c < 16; c++) {
   int real = c >= 1 && c <= 7;
   v = (struct vnode_attr){1, 0, c};
   int e = setattr_site(&v);
   /* Revision 2 answers survive: None is always taken, others only when on. */
   assert(e == ((c == 4 || (on && real)) ? 0 : ENOTSUP));
   assert(v.supported == (unsigned)(e == 0) && v.va_dataprotect_class == c);
   v = (struct vnode_attr){1, 0, c};
   create_site(&v);
   assert(v.supported == (unsigned)(on && real) && v.va_dataprotect_class == c);
  }
 }
 puts("ok");
 return 0;
}
'''


def run(text, label):
    staged = text if 'hfs_b2l_class_ack' in text else stage.class_acknowledgement(text)
    assert staged.count('#include <pexpert/pexpert.h>\n') >= 1
    a = staged.index('static int hfs_b2l_class_ack('); b = staged.index('\n#endif', a)
    c = staged.index('static int hfs_b2l_unencrypted_setclass('); d = staged.index('\n#endif', c)
    assert a < c
    call = next(l for l in staged.splitlines() if l.strip().startswith('int class_error ='))
    assert call.strip() == 'int class_error = hfs_b2l_class_ack(vap) ? 0 : hfs_b2l_unencrypted_setclass(vap);'
    maker = staged.index('\nhfs_makenode(struct vnode *dvp')
    create = staged.index('(void)hfs_b2l_class_ack(vap);', maker)
    # The create answer comes before the directory lock, i.e. before anything can exist.
    assert create < staged.index('hfs_lock(VTOC(dvp), HFS_EXCLUSIVE_LOCK, HFS_LOCK_DEFAULT)', maker)
    assert staged.count('hfs_b2l_class_ack(vap)') == 2
    program = FIXTURE % {'helpers': staged[a:b] + '\n' + staged[c:d], 'call': call,
                         'create': '\t(void)hfs_b2l_class_ack(vap);'}
    with tempfile.TemporaryDirectory(prefix='b2l-hfs-ack-') as td:
        p = pathlib.Path(td); (p / 't.c').write_text(program)
        subprocess.run(['clang', '-std=c11', '-Wall', '-Wextra', '-Werror', '-fsanitize=address,undefined',
                        str(p / 't.c'), '-o', str(p / 't')], check=True)
        subprocess.run([str(p / 't')], check=True, stdout=subprocess.DEVNULL)
    # Staging twice is refused rather than applied twice.
    try:
        stage.class_acknowledgement(staged)
    except SystemExit:
        pass
    else:
        raise AssertionError('second staging was not refused')
    return label


done = [run(REDUCED, 'reduced source')]
xnu = pathlib.Path(sys.argv[1]) if len(sys.argv) > 1 else ROOT / 'xnu'
real = xnu / 'bsd/b2l_hfs/upstream/core/hfs_vnops.c'
if real.is_file():
    done.append(run(real.read_text(), 'staged ' + stage.RELEASE))
for broken in (REDUCED.replace('int protected_mount = 0;\t\n', 'int protected_mount = 0;\n'),
               REDUCED.replace('    int class_error', '    int other_error')):
    try:
        stage.class_acknowledgement(broken)
    except SystemExit:
        continue
    raise AssertionError('changed source was not refused')
print('HFS class acknowledgement (%s): off by default, classes 1..7 only when b2l_hfs_class_ack=1, '
      'None and revision-2 refusals unchanged, create answered before the lock PASS' % ', '.join(done))
