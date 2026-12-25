#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause
"""What VFX (the Weather wallpaper) leaves out: buffers compared with null, nil
members of a set, a 1D view of a 1D array, and Metal's packed float formats 92
and 93, whose layout is the Mac GPU's own; and a depth-only pipeline, without a
fragment function. Right on softpipe; compiled for the
Mali. Needs macOS with a GPU and scripts/build-metal.py --target host (another
set: B2L_METAL_SET)."""
from pathlib import Path
import os, subprocess, sys, tempfile
ROOT = Path(__file__).resolve().parents[1]
SET = Path(os.environ.get('B2L_METAL_SET', ROOT / 'out/metal/host/b2l-metal'))
LIB = SET / 'libhakiosair.dylib'
if sys.platform != 'darwin' or not LIB.exists():
    raise SystemExit('SKIPPED: needs macOS and scripts/build-metal.py --target host')
with tempfile.TemporaryDirectory() as tmp:
    test = Path(tmp) / 'test'
    subprocess.run(['clang', '-Wno-everything', '-fobjc-arc', '-I', ROOT / 'userspace/metal/air', '-framework', 'Metal',
                    '-framework', 'Foundation', ROOT / 'tests/metal/unbound_test.m', '-o', test], check=True)
    for env in dict(RWA_SOFTWARE='1'), dict(RWA_SOFTWARE='0', B2L_METAL_FAKE='1'):
        done = subprocess.run([test, LIB, ROOT / 'tests/metal/unbound.metal'], capture_output=True, text=True,
                              errors='replace', timeout=120, stdin=subprocess.DEVNULL,
                              env=dict(os.environ, MESA_SHADER_CACHE_DISABLE='true', **env))
        if done.returncode == 77:
            raise SystemExit(done.stdout.strip())
        said = done.stdout + done.stderr
        assert done.returncode == 0 and 'PASS' in said, (env, done.returncode, said[-2500:])
print('metal unbound tests passed')
