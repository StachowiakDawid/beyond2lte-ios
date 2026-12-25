#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause
"""Lines and points are one pixel wide, as Metal has them (QuartzCore draws
the spans of every CAShapeLayer as lines: with width 0 the symbols of Control
Center were missing). tests/metal/line_vertex.ll and line_fragment.ll through
the host build of libhakiosair: the pixels on softpipe, which does not look at
the width, and the width in the job that panfrost makes, on the model of
B2LMali. Needs scripts/build-metal.py --target host (another set:
B2L_METAL_SET) and an llvm-as."""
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
    for name in ('line_vertex', 'line_fragment'):
        subprocess.run([AS, ROOT / f'tests/metal/{name}.ll', '-o', tmp / (name + '.bc')], check=True)
    subprocess.run(['clang', '-std=gnu11', '-Wall', '-Wextra', '-Werror', '-I', ROOT / 'userspace/metal/air',
                    ROOT / 'tests/metal/line_test.c', SET / 'libhakiosair.dylib', '-Wl,-rpath,' + str(SET),
                    '-o', tmp / 'test'], check=True)
    for device, more in (('softpipe', {'RWA_SOFTWARE': '1'}),
                         ('Panfrost', {'RWA_SOFTWARE': '0', 'B2L_METAL_FAKE': '1', 'PAN_MESA_DEBUG': 'trace',
                                       'PANDECODE_DUMP_FILE': 'stderr'})):
        run = subprocess.run([tmp / 'test', tmp / 'line_vertex.bc', tmp / 'line_fragment.bc'], capture_output=True,
                             text=True, errors='replace', timeout=120,
                             env=dict(os.environ, MESA_SHADER_CACHE_DISABLE='true', **more))
        said = run.stdout + run.stderr
        assert run.returncode == 0 and 'PASS on' in said and device in said, (device, run.returncode, said[-1500:])
        if device == 'Panfrost':
            sizes = re.findall(r'Draw mode: (Points|Lines)\b.*?Primitive Size:\s*\n\s*Constant: (\S+)', said, re.S)
            assert [(m, float(s)) for m, s in sizes] == [('Points', 1.0), ('Lines', 1.0)], ('width in the job', sizes)
        print(next(l for l in said.splitlines() if l.startswith('PASS on')))
print('metal line tests passed')
