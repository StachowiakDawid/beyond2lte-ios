#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause
"""What stitchable functions take and return (air_reflect.c and the driver's
-arguments), which Metal's compiler answers on a Mac and nothing did on the
phone: every type against Metal's own answer, then +[CIKernel
kernelsWithString:], which crashes without it (SBRendererService), must give
the same kernels as on an untouched Mac. Needs macOS with a GPU and
scripts/build-metal.py --target host (another set: B2L_METAL_SET)."""
from pathlib import Path
import os, re, subprocess, sys, tempfile
ROOT = Path(__file__).resolve().parents[1]
SET = Path(os.environ.get('B2L_METAL_SET', ROOT / 'out/metal/host/b2l-metal'))
LIB = SET / 'libhakiosair.dylib'
if sys.platform != 'darwin' or not LIB.exists():
    raise SystemExit('SKIPPED: needs macOS and scripts/build-metal.py --target host')
source = (ROOT / 'userspace/metal/scion/hakiosmetal_air.m').read_text()


def cut(start, end):
    at = source.index(start)
    return source[at:source.index(end, at)]


def run(*command, crash=False):
    done = subprocess.run([str(c) for c in command], capture_output=True, text=True, timeout=120, stdin=subprocess.DEVNULL)
    if done.returncode == 77:
        raise SystemExit(done.stdout.strip())
    assert (done.returncode < 0) if crash else done.returncode == 0, (done.returncode, done.stdout[-1500:], done.stderr[-1500:])
    return done.stdout


with tempfile.TemporaryDirectory() as tmp:
    tmp = Path(tmp)
    (tmp / 'signature.inc').write_text(
        cut('/* B2L: what a stitchable function takes and returns', "/* Metal's buffer table for one stage") +
        'static struct { int (*module_signature)(const void *, size_t, const char *, struct rwa_signature *,'
        ' char *, size_t); } mesa;\n' +
        cut('@interface B2LSignatureType', '/* Installed once per process, from ensure_spi'))
    build = ['clang', '-Wno-everything', '-I', tmp, '-I', ROOT / 'userspace/metal/air', '-framework', 'Metal',
             '-framework', 'Foundation', '-framework', 'CoreImage']
    subprocess.run(build + ['-fobjc-arc', ROOT / 'tests/metal/signature_test.m', '-o', tmp / 'types'], check=True)
    subprocess.run(build + ['-fno-objc-arc', ROOT / 'tests/metal/signature_objects_test.m', '-o', tmp / 'objects'], check=True)

    count = re.search(r'(\d+) functions, (\d+) values compared, 1 refused, 0 wrong',
                      run(tmp / 'types', LIB, ROOT / 'tests/metal/signature.metal'))
    assert count and int(count[1]) == 5 and int(count[2]) > 150, count
    without = run(tmp / 'objects', LIB, 'off', crash=True)
    assert without.startswith('f: 0 arguments') and 'kernels' not in without, without
    ours, metal = (''.join(l for l in run(tmp / 'objects', LIB, mode).splitlines(True) if not l.startswith('B2L'))
                   for mode in ('on', 'metal'))
    assert ours == metal and 'f: 2 arguments, returns 6; again the same objects: 1; bindings: 2' in ours, (ours, metal)
    assert '3 kernels:' in ours, ours
print(f'metal signature tests passed: {count[2]} values as Metal has them, 3 Core Image kernels')
