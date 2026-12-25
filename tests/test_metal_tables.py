#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause
"""Constant tables in a shader (userspace/metal/air/air_to_nir.c): they were
read from scratch memory nothing had written. Runs tests/metal/const_table.ll
through the host build of libhakiosair, on softpipe with every element
checked, and on panfrost with the model of B2LMali, whose compiler must be
left with no read of scratch memory; a table over 1 KiB has to be written
there before it is read. Needs scripts/build-metal.py --target host (another
set: B2L_METAL_SET) and an llvm-as."""
from pathlib import Path
import os, re, shutil, subprocess, tempfile
ROOT = Path(__file__).resolve().parents[1]
SET = Path(os.environ.get('B2L_METAL_SET', ROOT / 'out/metal/host/b2l-metal'))
AS = shutil.which('llvm-as') or next((p for p in ('/opt/homebrew/opt/llvm/bin/llvm-as', '/usr/local/opt/llvm/bin/llvm-as')
                                      if Path(p).exists()), None)
if not AS or not (SET / 'libhakiosair.dylib').exists():
    raise SystemExit('SKIPPED: needs llvm-as and scripts/build-metal.py --target host')
MALI = {'RWA_SOFTWARE': '0', 'B2L_METAL_FAKE': '1', 'BIFROST_MESA_DEBUG': 'shaders'}


def run(*command, **env):
    done = subprocess.run(command, capture_output=True, text=True, errors='replace', timeout=120,
                          env=dict(os.environ, MESA_SHADER_CACHE_DISABLE='true', **env))
    assert done.returncode == 0, (command, env, done.returncode, done.stdout[-1500:], done.stderr[-1500:])
    return done.stdout + done.stderr


with tempfile.TemporaryDirectory() as tmp:
    tmp = Path(tmp)
    for name in ('const_table', 'big_table'):
        subprocess.run([AS, ROOT / f'tests/metal/{name}.ll', '-o', tmp / (name + '.bc')], check=True)
    for name in ('const_table_test', 'draw_once'):
        subprocess.run(['clang', '-std=gnu11', '-Wall', '-Wextra', '-Werror', '-I', ROOT / 'userspace/metal/air',
                        ROOT / f'tests/metal/{name}.c', SET / 'libhakiosair.dylib', '-Wl,-rpath,' + str(SET),
                        '-o', tmp / name], check=True)
    said = run(tmp / 'const_table_test', tmp / 'const_table.bc', RWA_SOFTWARE='1')
    assert 'PASS on softpipe' in said, said[-1500:]
    print(said.strip().splitlines()[-1])
    said = run(tmp / 'const_table_test', tmp / 'const_table.bc', **MALI)
    assert 'PASS on' in said and 'const_table' in said, said[-1500:]
    assert not re.search(r'@(load|store)_(scratch|constant)', said), 'a small table still goes through memory'
    said = run(tmp / 'draw_once', tmp / 'big_table.bc', 'big_table', '1', **MALI)
    first = {k: said.find(k) for k in ('@store_scratch', '@load_scratch')}
    assert 0 <= first['@store_scratch'] < first['@load_scratch'], first
print('metal table tests passed')
