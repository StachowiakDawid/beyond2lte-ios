#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause
"""Sampler slots nobody fills (112-panfrost-empty-slots.patch): a Mali texel
fetch names sampler 0, and an empty descriptor there is a DATA_INVALID fault
(Maps, boot 99). Right on softpipe, and no empty sampler in any job for the
Mali; then the Mali without memory, which used to take the caller down
(backboardd, boot 99). Needs macOS with a GPU and scripts/build-metal.py
--target host (another set: B2L_METAL_SET)."""
from pathlib import Path
import os, re, subprocess, sys, tempfile
ROOT = Path(__file__).resolve().parents[1]
SET = Path(os.environ.get('B2L_METAL_SET', ROOT / 'out/metal/host/b2l-metal'))
LIB = SET / 'libhakiosair.dylib'
if sys.platform != 'darwin' or not LIB.exists():
    raise SystemExit('SKIPPED: needs macOS and scripts/build-metal.py --target host')
MALI = dict(RWA_SOFTWARE='0', B2L_METAL_FAKE='1', B2L_DRM_FAKE_CHECK='1')
with tempfile.TemporaryDirectory() as tmp:
    test = Path(tmp) / 'test'
    subprocess.run(['clang', '-Wno-everything', '-fobjc-arc', '-I', ROOT / 'userspace/metal/air', '-framework', 'Metal',
                    '-framework', 'Foundation', ROOT / 'tests/metal/empty_slots_test.m', '-o', test], check=True)
    for more, env in ([], dict(RWA_SOFTWARE='1')), ([], MALI), (['memory'], MALI):
        done = subprocess.run([test, LIB, ROOT / 'tests/metal/empty_slots.metal', *more], capture_output=True, text=True,
                              errors='replace', timeout=120, stdin=subprocess.DEVNULL,
                              env=dict(os.environ, MESA_SHADER_CACHE_DISABLE='true', **env))
        if done.returncode == 77:
            raise SystemExit(done.stdout.strip())
        said = done.stdout + done.stderr
        bad = re.findall(r'FAKE: job (?:type|at) .*', said)
        assert not bad, (more, len(bad), sorted(set(bad))[:8])
        assert done.returncode == 0 and 'PASS' in said, (more, env, done.returncode, said[-2500:])
        if env is MALI:     # the check did look at something
            assert re.search(r'FAKE: job done, [1-9]\d* samplers seen', said), said[-2500:]
        if more:
            assert not re.search(r'PASS, 0 calls', said), 'memory never ran out'
print('metal empty slot tests passed')
