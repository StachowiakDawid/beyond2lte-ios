#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause
"""What the iOS 26 and Pride wallpapers' shaders need of the translator
(userspace/metal/air/air_to_nir.c): structs within structs returned and passed
whole, calls through a table of functions, copies of 14 bytes, a pointer that
is one of several constant tables, a texture and a sampler at program scope,
and loads and stores of a whole struct. tests/metal/functions.metal runs on
this Mac's GPU and on softpipe, and every word must be the same; for the Mali
the kernels are compiled and the jobs built against the model of B2LMali.
Needs macOS with a GPU and scripts/build-metal.py --target host (another set:
B2L_METAL_SET)."""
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
                    '-framework', 'Foundation', ROOT / 'tests/metal/functions_test.m', '-o', program], check=True)
    for more in ({'RWA_SOFTWARE': '1'}, {'RWA_SOFTWARE': '0', 'B2L_METAL_FAKE': '1'}):
        done = subprocess.run([program, LIB, ROOT / 'tests/metal/functions.metal'], capture_output=True, text=True,
                              errors='replace', timeout=120, stdin=subprocess.DEVNULL,
                              env=dict(os.environ, MESA_SHADER_CACHE_DISABLE='true', **more))
        if done.returncode == 77:
            raise SystemExit(done.stdout.strip())
        said = done.stdout + done.stderr
        assert done.returncode == 0 and 'PASS 5 kernels' in said, (more, done.returncode, said[-1500:])
        print(said.strip().splitlines()[-1])
print('metal function tests passed')
