#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause
"""WebGL over Scion's device, through the ANGLE of this Mac's WebKit (Safari
on the phone uses the same one; its GPU process died in the first WebGL page,
boot 103). First the Mac's own Metal, which says whether the test itself is
right, then softpipe with the pixels, then the Mali without a GPU. "features"
draws one small picture for each thing a page may use; softpipe's must be
Apple's, but for rounding and two values it does not have. Needs macOS
with a GPU and scripts/build-metal.py --target host (another set:
B2L_METAL_SET)."""
from pathlib import Path
import os, re, subprocess, sys, tempfile
ROOT = Path(__file__).resolve().parents[1]
SET = Path(os.environ.get('B2L_METAL_SET', ROOT / 'out/metal/host/b2l-metal'))
SCION = ROOT / 'userspace/metal/scion'
ANGLE = '/System/Library/Frameworks/WebKit.framework/Versions/A/Frameworks/WebCore.framework/Versions/A/Frameworks/libANGLE-shared.dylib'
if sys.platform != 'darwin' or not (SET / 'libhakiosair.dylib').exists():
    raise SystemExit('SKIPPED: needs macOS and scripts/build-metal.py --target host')
# nir_to_tgsi gives softpipe neither gl_FrontFacing nor gl_PointCoord; the Mali has both in hardware
NOT_ON_SOFTPIPE = {'facing', 'points'}


def pictures(said):
    """name -> (five pixels, how many pixels are lit), and the other results as they are"""
    drawn, other = {}, []
    for line in re.findall(r'^PIC (.*)$', said, re.M):
        m = re.fullmatch(r'(.+?) ((?:[0-9a-f]{8} ){5})lit (\d+) error 0', line)
        if m:
            drawn[m[1]] = [bytes.fromhex(x) for x in m[2].split()], int(m[3])
        else:
            other.append(line)
    return drawn, other


def same(a, b):
    return all(abs(x - y) <= 2 for p, q in zip(a[0], b[0]) for x, y in zip(p, q)) and abs(a[1] - b[1]) <= 2 + a[1] // 50


with tempfile.TemporaryDirectory() as tmp:
    tmp = Path(tmp)
    for f in SCION.glob('hakios*.[mh]'):
        (tmp / f.name).write_text(f.read_text().replace('/redwood/lib/', f'{SET.resolve()}/'))
    (tmp / 'b2l_texture_layout.h').write_text((SCION / 'b2l_texture_layout.h').read_text())
    driver, hook, test = tmp / 'libhakiosmetal.dylib', tmp / 'hook.dylib', tmp / 'test'
    frameworks = ['-framework', 'Metal', '-framework', 'Foundation', '-framework', 'IOSurface']
    subprocess.run(['clang', '-w', '-Os', '-dynamiclib', '-I', tmp, '-I', SCION, *frameworks, '-framework', 'IOKit', '-lobjc',
                    '-o', driver, tmp / 'hakiosmetal_air.m', tmp / 'hakiosdrawable.m'], check=True)
    source = ROOT / 'tests/metal/webgl_test.m'
    subprocess.run(['clang', '-w', '-fobjc-arc', '-dynamiclib', '-DHOOK', *frameworks, source, '-o', hook], check=True)
    subprocess.run(['clang', '-w', '-fobjc-arc', *frameworks, source, '-o', test], check=True)
    ours = dict(DYLD_INSERT_LIBRARIES=str(hook), B2L_DRIVER=str(driver), MESA_SHADER_CACHE_DISABLE='true')
    apple, results = {}, []
    soft = dict(ours, RWA_SOFTWARE='1', WEBGL_PLAIN='1')
    mali = dict(ours, RWA_SOFTWARE='0', B2L_METAL_FAKE='1', B2L_DRM_FAKE_CHECK='1')
    for name, env, mode in (('Apple', dict(WEBGL_PIXELS='1'), []), ('softpipe', dict(soft, WEBGL_PIXELS='1'), []),
                            ('Mali', mali, []), ('Apple', {}, ['features']), ('softpipe', soft, ['features']),
                            ('Mali', mali, ['features'])):
        done = subprocess.run([test, ANGLE, *mode], capture_output=True, text=True, errors='replace', timeout=120,
                              stdin=subprocess.DEVNULL, env=dict(os.environ, **env))
        if done.returncode == 77:
            raise SystemExit(done.stdout.strip())
        said = done.stdout + done.stderr
        if '-v' in sys.argv:
            print(f'== {name} {mode}: {done.returncode}\n{said[-6000:]}')
            continue
        assert done.returncode == 0 and 'PASS' in said, (name, mode, done.returncode, said[-2500:])
        for bad in ('does not answer', 'writing texels:', 'reading texels:', 'ANGLE: ERR', 'FAKE: job at', 'FAKE: job type',
                    'does not write\n', 'is not implemented: the resolve', 'drawn unswizzled'):
            assert bad not in said, (name, mode, bad, said[said.index(bad) - 500:][:2500])
        if not mode:
            continue
        got, other = pictures(said)
        if name == 'Apple':
            apple, results = got, other
            assert len(apple) > 30 and len(results) == 4, (apple, results)
        assert got.keys() == apple.keys(), (name, got.keys() ^ apple.keys(), other)
        if name == 'softpipe':
            assert other == results, (other, results)
            wrong = {k: (apple[k], got[k]) for k in apple if k not in NOT_ON_SOFTPIPE and not same(apple[k], got[k])}
            assert not wrong, wrong
print('metal webgl tests passed')
