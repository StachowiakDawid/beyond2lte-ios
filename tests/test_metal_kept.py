#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause
"""A compute pipeline made again from the same bitcode is the one there already
is (the Collections wallpaper made 137 in five seconds): the same function
gives the same pipeline, another constant another one, and the results stay
right while unused ones are thrown out. Values checked on softpipe, compiled
and submitted for the Mali. Needs macOS with a GPU and scripts/build-metal.py
--target host (another set: B2L_METAL_SET)."""
from pathlib import Path
import os, subprocess, sys, tempfile
ROOT = Path(__file__).resolve().parents[1]
SET = Path(os.environ.get('B2L_METAL_SET', ROOT / 'out/metal/host/b2l-metal'))
LIB = SET / 'libhakiosair.dylib'
if sys.platform != 'darwin' or not LIB.exists():
    raise SystemExit('SKIPPED: needs macOS and scripts/build-metal.py --target host')
with tempfile.TemporaryDirectory() as tmp:
    program = Path(tmp) / 'test'
    subprocess.run(['clang', '-Wno-everything', '-fobjc-arc', '-I', ROOT / 'userspace/metal/air', '-framework', 'Metal',
                    '-framework', 'Foundation', ROOT / 'tests/metal/kept_compute_test.m', '-o', program], check=True)
    for more in ({'RWA_SOFTWARE': '1'}, {'RWA_SOFTWARE': '0', 'B2L_METAL_FAKE': '1'}):
        run = subprocess.run([program, LIB, ROOT / 'tests/metal/kept_compute.metal'], capture_output=True, text=True,
                             timeout=120, stdin=subprocess.DEVNULL,
                             env=dict(os.environ, MESA_SHADER_CACHE_DISABLE='true', MallocScribble='1', **more))
        if run.returncode == 77:
            raise SystemExit(run.stdout.strip())
        assert run.returncode == 0 and 'PASS' in run.stdout, (more, run.returncode, run.stdout[-1500:], run.stderr[-1500:])
        print(run.stdout.strip().splitlines()[-1])
print('metal kept pipeline tests passed')
