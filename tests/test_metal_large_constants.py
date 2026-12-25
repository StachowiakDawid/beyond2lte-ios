#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause
"""`constant` buffers past the 64 KiB of a Mali uniform buffer
(constants_by_address in userspace/metal/air/air_metal.c; the poles of the
Astronomy wallpaper's planets were missing): right on softpipe read by
address and as uniform buffers, and on the Mali read by address where the
reach is not known and as uniform buffers where it is small.
Needs macOS with a GPU and scripts/build-metal.py --target host (another set:
B2L_METAL_SET)."""
from pathlib import Path
import os, re, subprocess, sys, tempfile
ROOT = Path(__file__).resolve().parents[1]
SET = Path(os.environ.get('B2L_METAL_SET', ROOT / 'out/metal/host/b2l-metal'))
LIB = SET / 'libhakiosair.dylib'
if sys.platform != 'darwin' or not LIB.exists():
    raise SystemExit('SKIPPED: needs macOS and scripts/build-metal.py --target host')
with tempfile.TemporaryDirectory() as tmp:
    test = Path(tmp) / 'test'
    subprocess.run(['clang', '-Wno-everything', '-fobjc-arc', '-I', ROOT / 'userspace/metal/air', '-framework', 'Metal',
                    '-framework', 'Foundation', ROOT / 'tests/metal/large_constant_test.m', '-o', test], check=True)

    def run(**env):
        done = subprocess.run([test, LIB, ROOT / 'tests/metal/large_constant.metal'], capture_output=True, text=True,
                              errors='replace', timeout=120, stdin=subprocess.DEVNULL,
                              env=dict(os.environ, MESA_SHADER_CACHE_DISABLE='true', **env))
        if done.returncode == 77:
            raise SystemExit(done.stdout.strip())
        said = done.stdout + done.stderr
        assert done.returncode == 0 and 'PASS' in said, (env, done.returncode, said[-1500:])
        return said

    for way in '01':
        run(RWA_SOFTWARE='1', B2L_METAL_BY_ADDRESS=way)
    mali = dict(RWA_SOFTWARE='0', B2L_METAL_FAKE='1', BIFROST_MESA_DEBUG='shaders')
    loads = lambda said: (len(re.findall(r'LOAD\.i\d+\.ubo', said)), len(re.findall(r'LOAD\.i\d+(?!\.ubo)\b', said)))
    off, on = loads(run(**mali, B2L_METAL_BY_ADDRESS='0')), loads(run(**mali))
    print('loads (uniform buffer, address): off', off, 'on', on)
    assert off[1] == 0 and on[1] > 0 and 0 < on[0] < off[0]
print('metal large constant buffer tests passed')
