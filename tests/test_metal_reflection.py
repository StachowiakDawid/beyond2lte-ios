#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause
"""A pipeline's reflection (air_reflect.c and the driver's B2LReflected), which
Metal's compiler answers on a Mac and nothing did on the phone: every binding,
struct member, array and pointer of tests/metal/reflection.metal as Metal has
it. Needs macOS with a GPU and scripts/build-metal.py --target host (another
set: B2L_METAL_SET)."""
from pathlib import Path
import difflib, os, subprocess, sys, tempfile
ROOT = Path(__file__).resolve().parents[1]
SET = Path(os.environ.get('B2L_METAL_SET', ROOT / 'out/metal/host/b2l-metal'))
LIB = SET / 'libhakiosair.dylib'
if sys.platform != 'darwin' or not LIB.exists():
    raise SystemExit('SKIPPED: needs macOS and scripts/build-metal.py --target host')
source = (ROOT / 'userspace/metal/scion/hakiosmetal_air.m').read_text()


def cut(start, end):
    at = source.index(start)
    return source[at:source.index(end, at)]


with tempfile.TemporaryDirectory() as tmp:
    tmp = Path(tmp)
    (tmp / 'reflection.inc').write_text(
        cut('/* B2L: the bindings of one stage of a pipeline', "/* Metal's buffer table for one stage") +
        'static struct { struct rwa_reflection *(*module_reflection)(const void *, size_t, const char *, char *, size_t);'
        ' void (*reflection_free)(struct rwa_reflection *); } mesa;\n' +
        cut('@interface B2LReflected : NSObject', '/* end of pipeline reflection */'))
    subprocess.run(['clang', '-Wno-everything', '-fno-objc-arc', '-I', tmp, '-framework', 'Metal', '-framework',
                    'Foundation', ROOT / 'tests/metal/reflection_test.m', '-o', tmp / 'test'], check=True)
    said = {}
    for mode in 'metal', 'ours':
        done = subprocess.run([tmp / 'test', LIB, mode, ROOT / 'tests/metal/reflection.metal'], capture_output=True,
                              text=True, timeout=120, stdin=subprocess.DEVNULL)
        if done.returncode == 77:
            raise SystemExit(done.stdout.strip())
        assert done.returncode == 0, (mode, done.returncode, done.stdout[-1500:], done.stderr[-1500:])
        said[mode] = done.stdout.splitlines()
    wrong = [l for l in difflib.unified_diff(said['metal'], said['ours'], 'metal', 'ours', lineterm='', n=2)]
    assert not wrong, '\n'.join(wrong[:60])
    assert len(said['ours']) > 250 and not any('wrong' in l for l in said['ours']), len(said['ours'])
print(f'metal reflection tests passed: {len(said["ours"])} lines as Metal has them')
