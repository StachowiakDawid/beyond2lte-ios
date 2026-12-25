#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause
"""A shader that reads its render target (tests/metal/fetch.ll), as Maps'
ribbon shader does, on one sample and on four (userspace/metal/air/air_metal.c
and mesa/patches/105): with four, the Mali has to run it once per sample and
the read has to name the sample; with one, neither may change. Looks at the
code and the job panfrost makes, on the model of B2LMali: nothing runs, so
that the GPU takes it is for the phone to show. Needs scripts/build-metal.py
--target host (another set: B2L_METAL_SET) and an llvm-as."""
from pathlib import Path
import os, re, shutil, subprocess, tempfile
ROOT = Path(__file__).resolve().parents[1]
SET = Path(os.environ.get('B2L_METAL_SET', ROOT / 'out/metal/host/b2l-metal'))
AS = shutil.which('llvm-as') or next((p for p in ('/opt/homebrew/opt/llvm/bin/llvm-as', '/usr/local/opt/llvm/bin/llvm-as')
                                      if Path(p).exists()), None)
if not AS or not (SET / 'libhakiosair.dylib').exists():
    raise SystemExit('SKIPPED: needs llvm-as and scripts/build-metal.py --target host')
with tempfile.TemporaryDirectory() as tmp:
    tmp = Path(tmp)
    subprocess.run([AS, ROOT / 'tests/metal/fetch.ll', '-o', tmp / 'f.bc'], check=True)
    subprocess.run(['clang', '-std=gnu11', '-Wall', '-Wextra', '-Werror', '-I', ROOT / 'userspace/metal/air',
                    ROOT / 'tests/metal/draw_once.c', SET / 'libhakiosair.dylib', '-Wl,-rpath,' + str(SET),
                    '-o', tmp / 'draw'], check=True)
    for samples in (1, 4):
        run = subprocess.run([tmp / 'draw', tmp / 'f.bc', 'b2l_fetch', str(samples)], capture_output=True, text=True,
                             errors='replace', timeout=120, env=dict(
                                 os.environ, RWA_SOFTWARE='0', B2L_METAL_FAKE='1', MESA_SHADER_CACHE_DISABLE='true',
                                 BIFROST_MESA_DEBUG='shaders', PAN_MESA_DEBUG='trace', PANDECODE_DUMP_FILE='stderr'))
        said = run.stdout + run.stderr
        assert run.returncode == 0 and 'draw: done' in said, said[-1500:]
        many = samples > 1
        # the last draw state in the trace is the shader's
        for flag in ('Multisample enable', 'Evaluate per-sample'):
            state = re.findall(flag + r': (true|false)', said)
            assert state and state[-1] == str(many).lower(), (samples, flag, state)
        reads = re.findall(r'= LD_TILE\S* (\S+),', said)
        assert reads, 'no read of the render target'
        # one sample: a fixed place, sample 0; four: worked out from the sample's number (r61)
        fixed = [r.startswith('#') for r in reads[:1]]
        assert fixed == [not many], (samples, reads)
        assert ('r61' in said.split('LD_TILE')[0]) == many, samples
print('metal framebuffer read tests passed')
