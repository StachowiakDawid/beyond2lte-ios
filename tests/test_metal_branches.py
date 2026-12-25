#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause
"""Branch flags in a fragment shader drawn without a depth attachment
(b2l_drop_depth_writes in userspace/metal/air/air_metal.c). The flags are
local variables with location 0, which is also FRAG_RESULT_DEPTH; they were
removed as depth stores, and the shader's branches with them. QuartzCore's
colour-matching shader came out empty: saved wallpapers were black. Runs
tests/metal/branch_flags.ll through the host build of libhakiosair, on
softpipe with every pixel checked, and on panfrost with the model of B2LMali,
whose compiler must be left with both comparisons. Needs
scripts/build-metal.py --target host (another set: B2L_METAL_SET) and an
llvm-as."""
from pathlib import Path
import os, shutil, subprocess, tempfile
ROOT = Path(__file__).resolve().parents[1]
SET = Path(os.environ.get('B2L_METAL_SET', ROOT / 'out/metal/host/b2l-metal'))
AS = shutil.which('llvm-as') or next((p for p in ('/opt/homebrew/opt/llvm/bin/llvm-as', '/usr/local/opt/llvm/bin/llvm-as')
                                      if Path(p).exists()), None)
if not AS or not (SET / 'libhakiosair.dylib').exists():
    raise SystemExit('SKIPPED: needs llvm-as and scripts/build-metal.py --target host')


def run(*command, **env):
    done = subprocess.run(command, capture_output=True, text=True, errors='replace', timeout=120,
                          env=dict(os.environ, MESA_SHADER_CACHE_DISABLE='true', **env))
    assert done.returncode == 0, (env, done.returncode, done.stdout[-1500:], done.stderr[-1500:])
    return done.stdout + done.stderr


with tempfile.TemporaryDirectory() as tmp:
    tmp = Path(tmp)
    subprocess.run([AS, ROOT / 'tests/metal/branch_flags.ll', '-o', tmp / 'branch_flags.bc'], check=True)
    subprocess.run(['clang', '-std=gnu11', '-Wall', '-Wextra', '-Werror', '-I', ROOT / 'userspace/metal/air',
                    ROOT / 'tests/metal/branch_flags_test.c', SET / 'libhakiosair.dylib', '-Wl,-rpath,' + str(SET),
                    '-o', tmp / 'test'], check=True)
    said = run(tmp / 'test', tmp / 'branch_flags.bc', RWA_SOFTWARE='1')
    assert 'PASS on softpipe' in said, said[-1500:]
    print(said.strip().splitlines()[-1])
    said = run(tmp / 'test', tmp / 'branch_flags.bc', RWA_SOFTWARE='0', B2L_METAL_FAKE='1', BIFROST_MESA_DEBUG='shaders')
    fragment = said[said.find('name: branch_flags'):]
    assert 'PASS on' in said and fragment.count('FCMP') >= 2, 'the Mali compiler lost the branches: ' + said[-1500:]
print('metal branch tests passed')
