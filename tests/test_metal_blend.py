#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause
"""Colour blending, the encoder's blend colour included (Maps' glow):
air_metal_test --draw-blend on softpipe with tests/metal/blend.ll, whose
texels are the source colour. Every case drawn must give Metal's own
arithmetic and every case that has none must be refused. Needs
scripts/build-metal.py --target host (another set: B2L_METAL_SET) and an
llvm-as."""
from pathlib import Path
import os, re, shutil, subprocess, tempfile
ROOT = Path(__file__).resolve().parents[1]
SET = Path(os.environ.get('B2L_METAL_SET', ROOT / 'out/metal/host/b2l-metal'))
AS = shutil.which('llvm-as') or next((p for p in ('/opt/homebrew/opt/llvm/bin/llvm-as', '/usr/local/opt/llvm/bin/llvm-as')
                                      if Path(p).exists()), None)
if not AS or not (SET / 'air_metal_test').exists():
    raise SystemExit('SKIPPED: needs llvm-as and scripts/build-metal.py --target host')
with tempfile.TemporaryDirectory() as tmp:
    code = Path(tmp) / 'blend.bc'
    subprocess.run([AS, ROOT / 'tests/metal/blend.ll', '-o', code], check=True)
    run = subprocess.run([SET / 'air_metal_test', '--draw-blend', code, 'blend_source'], capture_output=True, text=True,
                         timeout=120, env=dict(os.environ, RWA_SOFTWARE='1', MESA_SHADER_CACHE_DISABLE='true'))
said = run.stdout + run.stderr
count = re.search(r'(\d+) cases drawn: (\d+) gave the arithmetic exactly, 0 did not; (\d+) of (\d+) cases', said)
assert run.returncode == 0 and count, said[-2000:]
assert count[1] == count[2] and count[3] == count[4], count[0]
for factor in ('BlendColor', 'BlendAlpha'):
    assert f'MTLBlendFactor{factor} and its one-minus, from the draw' in said, factor
print(f'metal blend tests passed: {count[1]} drawn, {count[3]} refused')
