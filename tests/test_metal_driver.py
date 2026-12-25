#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause
"""Scion's device itself, built for the Mac: memoryless multisample textures
share their memory (the Unity 2025 wallpaper), a refused draw is left out
without the rest of its command buffer, and a BGRA surface is written four
pixels at a time (the Collections wallpaper). Needs macOS with a GPU and
scripts/build-metal.py --target host (another set: B2L_METAL_SET)."""
from pathlib import Path
import os, subprocess, sys, tempfile
ROOT = Path(__file__).resolve().parents[1]
SET = Path(os.environ.get('B2L_METAL_SET', ROOT / 'out/metal/host/b2l-metal'))
LIB = SET / 'libhakiosair.dylib'
if sys.platform != 'darwin' or not LIB.exists():
    raise SystemExit('SKIPPED: needs macOS and scripts/build-metal.py --target host')
with tempfile.TemporaryDirectory() as tmp:
    tmp = Path(tmp)
    for f in (ROOT / 'userspace/metal/scion').glob('hakios*.[mh]'):
        (tmp / f.name).write_text(f.read_text().replace('/redwood/lib/', f'{SET.resolve()}/'))
    (tmp / 'b2l_texture_layout.h').write_text((ROOT / 'userspace/metal/scion/b2l_texture_layout.h').read_text())
    driver, test = tmp / 'libhakiosmetal.dylib', tmp / 'test'
    frameworks = ['-framework', 'Metal', '-framework', 'Foundation']
    subprocess.run(['clang', '-w', '-Os', '-dynamiclib', '-I', tmp, '-I', ROOT / 'userspace/metal/scion', *frameworks, '-framework', 'IOKit', '-framework', 'IOSurface',
                    '-lobjc', '-o', driver, tmp / 'hakiosmetal_air.m', tmp / 'hakiosdrawable.m'], check=True)
    subprocess.run(['clang', '-Wno-everything', '-fobjc-arc', *frameworks, '-framework', 'IOSurface', ROOT / 'tests/metal/driver_test.m', '-o', test],
                   check=True)
    for env in dict(RWA_SOFTWARE='1'), dict(RWA_SOFTWARE='0', B2L_METAL_FAKE='1'):
        done = subprocess.run([test, driver, ROOT / 'tests/metal/driver.metal'], capture_output=True, text=True,
                              errors='replace', timeout=120, stdin=subprocess.DEVNULL,
                              env=dict(os.environ, MESA_SHADER_CACHE_DISABLE='true', **env))
        if done.returncode == 77:
            raise SystemExit(done.stdout.strip())
        said = done.stdout + done.stderr
        assert done.returncode == 0 and 'PASS' in said, (env, done.returncode, said[-2500:])
print('metal driver tests passed')
