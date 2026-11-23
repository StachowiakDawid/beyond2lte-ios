#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause
"""The bounded RTC wait patch: listed, applies to the pinned source, and its limit logic.

The limit arithmetic is compiled from the patch's own added lines. With a
pinned XNU checkout (argv[1] or ./xnu) the patch is also applied to the
pristine file in a temporary directory; the checkout is not modified.
"""
import pathlib, re, subprocess, sys, tempfile
ROOT = pathlib.Path(__file__).resolve().parents[1]
patch = ROOT / 'patches/0069-b2l-rtc-wait.patch'
text = patch.read_text()
listed = re.findall(r'patches/(\d{4}-[0-9a-z.-]+\.patch)', (ROOT / 'scripts/prepare-xnu.sh').read_text())
assert listed[-1] == patch.name and listed == sorted(listed) and len(set(listed)) == len(listed)
added = [l[1:] for l in text.splitlines() if l.startswith('+') and not l.startswith('+++')]
body = '\n'.join(added)
a = body.index('\tuint32_t b2l_rtc_wait = 30;'); b = body.index('\tuint64_t b2l_rtc_begin')
PROGRAM = r'''
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
struct ts { unsigned tv_sec; int tv_nsec; };
static int present; static uint32_t value;
static int PE_parse_boot_argn(const char *n, void *out, int bytes) {
 assert(!strcmp(n, "b2l_rtc_wait") && bytes == 4); if (present) memcpy(out, &value, 4); return present;
}
static struct ts limit(void) {
 struct ts t; t.tv_sec = 30; t.tv_nsec = 0;
''' + body[a:b] + r'''
 return t;
}
int main(void) {
 struct ts t;
 present = 0; t = limit(); assert(t.tv_sec == 30 && t.tv_nsec == 0);          /* unchanged without the argument */
 present = 1;
 for (uint32_t v = 1; v < 30; v++) { value = v; t = limit(); assert(t.tv_sec == v && t.tv_nsec == 0); }
 value = 0; t = limit(); assert(t.tv_sec == 0 && t.tv_nsec == 1000000);       /* never a zero interval */
 value = 30; t = limit(); assert(t.tv_sec == 30 && t.tv_nsec == 0);
 value = 31; t = limit(); assert(t.tv_sec == 30);                             /* never longer than upstream */
 value = 0xffffffffu; t = limit(); assert(t.tv_sec == 30 && t.tv_nsec == 0);
 return 0;
}
'''
done = ['limit logic']
with tempfile.TemporaryDirectory(prefix='b2l-rtc-') as td:
    d = pathlib.Path(td); (d / 't.c').write_text(PROGRAM)
    subprocess.run(['clang', '-std=c11', '-Wall', '-Wextra', '-Werror', '-fsanitize=address,undefined', str(d / 't.c'), '-o', str(d / 't')], check=True)
    subprocess.run([str(d / 't')], check=True)
    xnu = pathlib.Path(sys.argv[1]) if len(sys.argv) > 1 else ROOT / 'xnu'
    name = 'iokit/Kernel/IOStartIOKit.cpp'
    shown = subprocess.run(['git', '-C', str(xnu), 'show', 'HEAD:' + name], capture_output=True) if (xnu / '.git').exists() else None
    if shown is not None and shown.returncode == 0:
        work = d / 'tree'; (work / 'iokit/Kernel').mkdir(parents=True); (work / name).write_bytes(shown.stdout)
        subprocess.run(['git', 'init', '-q', str(work)], check=True)
        subprocess.run(['git', '-C', str(work), 'apply', '--check', str(patch)], check=True)
        subprocess.run(['git', '-C', str(work), 'apply', str(patch)], check=True)
        out = (work / name).read_text()
        # The wait itself and the calendar initialization after it are untouched.
        assert out.count('IOService::resourceMatching("IORTC"), &t );') == 1 and 'clock_initialize_calendar();' in out
        assert out.index('b2l_rtc_begin = mach_absolute_time()') < out.index('resourceMatching("IORTC")') < out.index('B2L RTC: waited')
        done.append('applies to the pinned source')
print('RTC wait patch (%s): 30 s without the argument, 0..29 s with it, never longer PASS' % ', '.join(done))
