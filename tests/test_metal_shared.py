#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause
"""Threadgroup memory of a large grid (mesa/patches/109): VideoToolbox's scaler
asked for 1.5 GiB, got none, and its job hung the GPU at address 0 (boot 43).
Values checked on softpipe; for the Mali the jobs are built against the model of
B2LMali, and the trace must show a block for each, large enough and not larger
than the cores can use. That the GPU holds the other groups back is for the
phone to show. A kernel that declares
the memory but does not use it runs without a length (VideoToolbox's scaler,
boot 44); one that uses it is refused. Needs macOS with a GPU and scripts/build-metal.py --target host
(another set: B2L_METAL_SET)."""
from pathlib import Path
import os, re, subprocess, sys, tempfile
ROOT = Path(__file__).resolve().parents[1]
SET = Path(os.environ.get('B2L_METAL_SET', ROOT / 'out/metal/host/b2l-metal'))
LIB = SET / 'libhakiosair.dylib'
if sys.platform != 'darwin' or not LIB.exists():
    raise SystemExit('SKIPPED: needs macOS and scripts/build-metal.py --target host')
with tempfile.TemporaryDirectory() as tmp:
    program = Path(tmp) / 'test'
    subprocess.run(['clang', '-Wno-everything', '-fobjc-arc', '-I', ROOT / 'userspace/metal/air', '-framework', 'Metal',
                    '-framework', 'Foundation', ROOT / 'tests/metal/shared_memory_test.m', '-o', program], check=True)

    def run(**more):
        done = subprocess.run([program, LIB, ROOT / 'tests/metal/shared_memory.metal'], capture_output=True, text=True,
                              errors='replace', timeout=120, stdin=subprocess.DEVNULL,
                              env=dict(os.environ, MESA_SHADER_CACHE_DISABLE='true', **more))
        if done.returncode == 77:
            raise SystemExit(done.stdout.strip())
        said = done.stdout + done.stderr
        assert done.returncode == 0 and 'PASS' in said, (more, done.returncode, said[-1500:])
        return said

    print(run(RWA_SOFTWARE='1').strip().splitlines()[-1])
    run(RWA_SOFTWARE='0', B2L_METAL_FAKE='1')
    said = run(RWA_SOFTWARE='0', B2L_METAL_FAKE='1', PAN_MESA_DEBUG='trace', PANDECODE_DUMP_FILE='stderr', ONLY_MIRROR='1')
    assert 'CREATE_BO failed' not in said and 'Access to unknown memory' not in said, said[-1500:]
    count = [int(n) for n in re.findall(r'WLS Instances: (\d+)', said)]
    base = [int(b, 16) for b in re.findall(r'WLS Base Pointer: (0x[0-9a-f]+)', said)]
    print('instances', count, 'at', [hex(b) for b in base])
    used = [(n, b) for n, b in zip(count, base) if b]
    assert len(used) == 2 and all(1 <= n <= 256 and n & (n - 1) == 0 for n, _ in used), (count, base)
    assert used[0][1] != used[1][1], 'the larger job was given the smaller block'
print('metal shared memory tests passed')
