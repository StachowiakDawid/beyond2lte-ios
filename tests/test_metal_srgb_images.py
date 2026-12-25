#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause
"""A kernel that writes an sRGB texture (srgb_images in
userspace/metal/air/air_metal.c; ClockKitUI makes the Astronomy wallpaper's
picture so): the bytes are those of this Mac's GPU, on softpipe, and the
Mali's shader does the encoding itself, only for the sRGB texture. And the
10-bit bytes -getBytes: gives of an XR texture (b2l_xr_from_bgra8).
Needs macOS with a GPU and scripts/build-metal.py --target host (another set:
B2L_METAL_SET)."""
from pathlib import Path
import os, subprocess, sys, tempfile
ROOT = Path(__file__).resolve().parents[1]
SET = Path(os.environ.get('B2L_METAL_SET', ROOT / 'out/metal/host/b2l-metal'))
LIB = SET / 'libhakiosair.dylib'
if sys.platform != 'darwin' or not LIB.exists():
    raise SystemExit('SKIPPED: needs macOS and scripts/build-metal.py --target host')
SOURCE = (ROOT / 'userspace/metal/scion/hakiosmetal_air.m').read_text()
XR = '#include <assert.h>\n#include <stdint.h>\n' + SOURCE[SOURCE.index('static unsigned\nb2l_xr_bytes('):].split('\n@implementation')[0] + '''
int main(void) {
	const uint8_t px[8] = { 0, 255, 128, 64, 1, 2, 3, 4 };
	uint16_t wide[8]; uint32_t packed[2];
	assert(b2l_xr_bytes(552) == 8 && b2l_xr_bytes(553) == 8 && b2l_xr_bytes(554) == 4 && b2l_xr_bytes(555) == 4 && !b2l_xr_bytes(80));
	b2l_xr_from_bgra8(wide, px, 2, 8); b2l_xr_from_bgra8(packed, px, 2, 4);
	/* Metal's 384 is 0.0 and 894 is 1.0 */
	assert(wide[0] >> 6 == 384 && wide[1] >> 6 == 894 && wide[2] >> 6 == 640 && wide[3] >> 6 == 512 && wide[7] >> 6 == 392);
	assert((packed[0] & 1023) == 384 && (packed[0] >> 10 & 1023) == 894 && packed[0] >> 20 == 640 && packed[1] >> 20 == 390);
	return 0;
}
'''
with tempfile.TemporaryDirectory() as tmp:
    tmp = Path(tmp)
    (tmp / 'xr.c').write_text(XR)
    subprocess.run(['clang', '-Wall', '-Wextra', '-Werror', '-fsanitize=address,undefined', tmp / 'xr.c', '-o', tmp / 'xr'], check=True)
    subprocess.run([tmp / 'xr'], check=True)
    subprocess.run(['clang', '-Wno-everything', '-fobjc-arc', '-I', ROOT / 'userspace/metal/air', '-framework', 'Metal',
                    '-framework', 'Foundation', ROOT / 'tests/metal/srgb_image_test.m', '-o', tmp / 'test'], check=True)

    def run(first, second, **env):
        done = subprocess.run([tmp / 'test', LIB, ROOT / 'tests/metal/srgb_image.metal', first, second], capture_output=True,
                              text=True, errors='replace', timeout=120, stdin=subprocess.DEVNULL,
                              env=dict(os.environ, MESA_SHADER_CACHE_DISABLE='true', **env))
        if done.returncode == 77:
            raise SystemExit(done.stdout.strip())
        said = done.stdout + done.stderr
        assert done.returncode == 0 and 'PASS' in said, (first, second, env, done.returncode, said[-1500:])
        return said

    powers = {}
    for pair in (('70', '70'), ('71', '70'), ('70', '71'), ('71', '81'), ('81', '80')):
        run(*pair, RWA_SOFTWARE='1')
        powers[pair] = run(*pair, RWA_SOFTWARE='0', B2L_METAL_FAKE='1', BIFROST_MESA_DEBUG='shaders').count('FLOG')
    print(powers)
    assert powers['70', '70'] == 0 and all(n > 0 for p, n in powers.items() if p != ('70', '70')), powers
print('metal sRGB image tests passed')
