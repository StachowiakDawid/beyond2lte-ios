#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause
"""A texture chosen at run time (through a phi, two selects and a call), the
null texture, is_null_texture on one that is not bound, and LLVM's integer min
and max (userspace/metal/air): the space wallpaper needs all of them. Runs
tests/metal/texture_choice.ll as tests/test_metal_levels.py does its shader.
Needs scripts/build-metal.py --target host and an llvm-as."""
from pathlib import Path
import os, shutil, subprocess, tempfile
ROOT = Path(__file__).resolve().parents[1]
SET = ROOT / 'out/metal/host/b2l-metal'
AS = shutil.which('llvm-as') or next((p for p in ('/opt/homebrew/opt/llvm/bin/llvm-as', '/usr/local/opt/llvm/bin/llvm-as')
                                      if Path(p).exists()), None)
if not AS or not (SET / 'libhakiosair.dylib').exists():
    raise SystemExit('SKIPPED: needs llvm-as and scripts/build-metal.py --target host')
with tempfile.TemporaryDirectory() as tmp:
    tmp = Path(tmp)
    subprocess.run([AS, ROOT / 'tests/metal/texture_choice.ll', '-o', tmp / 'k.bc'], check=True)
    subprocess.run(['clang', '-std=gnu11', '-Wall', '-Wextra', '-Werror', '-I', ROOT / 'userspace/metal/air',
                    ROOT / 'tests/metal/texture_choice_test.c', SET / 'libhakiosair.dylib', '-Wl,-rpath,' + str(SET),
                    '-o', tmp / 'test'], check=True)
    for device, more in (('softpipe', {'RWA_SOFTWARE': '1'}), ('Panfrost', {'RWA_SOFTWARE': '0', 'B2L_METAL_FAKE': '1'})):
        run = subprocess.run([tmp / 'test', tmp / 'k.bc'], capture_output=True, text=True, timeout=120,
                             env=dict(os.environ, MESA_SHADER_CACHE_DISABLE='true', **more))
        assert run.returncode == 0 and 'PASS' in run.stdout and device in run.stdout, \
            (device, run.returncode, run.stdout[-1500:], run.stderr[-1500:])
        print(run.stdout.strip())
print('metal texture choice tests passed')
