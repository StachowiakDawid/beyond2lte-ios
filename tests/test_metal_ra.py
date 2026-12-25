#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause
"""The Mali compiler's register allocation keeps its interference graph between
rounds of spilling (patch 107). With B2L_RA_CHECK the library builds each graph
from nothing as well, tries the registers one by one as Mesa does, and counts
what differs: a kernel that needs many spills must give no difference. Needs
macOS with a GPU and scripts/build-metal.py --target host (another set:
B2L_METAL_SET)."""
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
                    '-framework', 'Foundation', ROOT / 'tests/metal/pressure_test.m', '-o', program], check=True)
    run = subprocess.run([program, LIB, ROOT / 'tests/metal/pressure.metal'], capture_output=True, text=True, timeout=120,
                         stdin=subprocess.DEVNULL, env=dict(os.environ, MESA_SHADER_CACHE_DISABLE='true', B2L_RA_CHECK='1',
                                                            RWA_SOFTWARE='0', B2L_METAL_FAKE='1'))
    if run.returncode == 77:
        raise SystemExit(run.stdout.strip())
    assert run.returncode == 0 and 'PASS' in run.stdout, (run.returncode, run.stdout[-1500:], run.stderr[-1500:])
    seen = re.findall(r'B2L_RA_CHECK: (\d+) rounds from a kept graph, (\d+) wrong', run.stderr)
    assert seen and int(seen[-1][0]) >= 10, ('it hardly spills, so this proves nothing', seen[-1:])
    assert int(seen[-1][1]) == 0, seen[-1]
    print(f'{seen[-1][0]} rounds from a kept graph, all as if built from nothing')
print('metal register allocation tests passed')
