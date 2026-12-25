#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause
"""Clip distances of a vertex function (Maps' raised shapes) and packing to
unorm4x8 (Maps' icon shadows): tests/metal/clip_vertex.ll and
clip_fragment.ll through the host build of libhakiosair, on softpipe with
every pixel checked, and on panfrost with the model of B2LMali, where the
fragment stage must have got the discard. Needs scripts/build-metal.py
--target host (another set: B2L_METAL_SET) and an llvm-as."""
from pathlib import Path
import os, shutil, subprocess, tempfile
ROOT = Path(__file__).resolve().parents[1]
SET = Path(os.environ.get('B2L_METAL_SET', ROOT / 'out/metal/host/b2l-metal'))
AS = shutil.which('llvm-as') or next((p for p in ('/opt/homebrew/opt/llvm/bin/llvm-as', '/usr/local/opt/llvm/bin/llvm-as')
                                      if Path(p).exists()), None)
if not AS or not (SET / 'libhakiosair.dylib').exists():
    raise SystemExit('SKIPPED: needs llvm-as and scripts/build-metal.py --target host')
with tempfile.TemporaryDirectory() as tmp:
    tmp = Path(tmp)
    for name in ('clip_vertex', 'clip_fragment'):
        subprocess.run([AS, ROOT / f'tests/metal/{name}.ll', '-o', tmp / (name + '.bc')], check=True)
    subprocess.run(['clang', '-std=gnu11', '-Wall', '-Wextra', '-Werror', '-I', ROOT / 'userspace/metal/air',
                    ROOT / 'tests/metal/clip_test.c', SET / 'libhakiosair.dylib', '-Wl,-rpath,' + str(SET),
                    '-o', tmp / 'test'], check=True)
    for device, more in (('softpipe', {'RWA_SOFTWARE': '1'}),
                         ('Panfrost', {'RWA_SOFTWARE': '0', 'B2L_METAL_FAKE': '1', 'BIFROST_MESA_DEBUG': 'shaders'})):
        run = subprocess.run([tmp / 'test', tmp / 'clip_vertex.bc', tmp / 'clip_fragment.bc'], capture_output=True,
                             text=True, errors='replace', timeout=120,
                             env=dict(os.environ, MESA_SHADER_CACHE_DISABLE='true', **more))
        said = run.stdout + run.stderr
        assert run.returncode == 0 and 'PASS on' in said and device in said, (device, run.returncode, said[-1500:])
        if device == 'Panfrost':
            assert '+DISCARD' in said, 'nothing discards'
            assert any('@load_interpolated_input' in l and 'clip distances' in l for l in said.splitlines()), \
                'the clip distances are not interpolated'
        print(next(l for l in said.splitlines() if l.startswith('PASS on')))
print('metal clip distance tests passed')
