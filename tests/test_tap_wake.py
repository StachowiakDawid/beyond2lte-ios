#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause
"""Tap to wake: hid/b2l_tap_wake.h as the kernel compiles it, and its place in
the touch path (B2LHID.cpp) and beside the display's state (B2LFramebuffer.cpp)."""
from pathlib import Path
import re, subprocess, tempfile
ROOT = Path(__file__).resolve().parents[1]
ARM = ROOT / 'xnu-overlay/iokit/Kernel/arm'
TEST = r'''
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include "b2l_tap_wake.h"
#define S(off, down, x, y, ms) b2l_tap_wake_sample(&t, off, down, x, y, (ms) * 1000ull)
int main(void)
{
	struct b2l_tap_wake t = { 0 };
	/* display on: everything passes */
	assert(S(0, 1, 10, 10, 1) == B2L_TAP_PASS && S(0, 1, 900, 10, 5) == B2L_TAP_PASS && S(0, 0, 900, 10, 9) == B2L_TAP_PASS);
	/* off: a tap wakes at its lift, once, and iOS sees none of it */
	assert(S(1, 1, 100, 100, 100) == B2L_TAP_SWALLOW && S(1, 1, 150, 90, 150) == B2L_TAP_SWALLOW && S(1, 0, 150, 90, 200) == B2L_TAP_WAKE);
	assert(S(1, 0, 150, 90, 210) == B2L_TAP_PASS);          /* a lift nobody asked for does no harm */
	/* exactly 500 ms still is a tap; longer, or a swipe even if it returns, is not */
	assert(S(1, 1, 5, 5, 1000) == B2L_TAP_SWALLOW && S(1, 0, 5, 5, 1500) == B2L_TAP_WAKE);
	assert(S(1, 1, 5, 5, 2000) == B2L_TAP_SWALLOW && S(1, 0, 5, 5, 2501) == B2L_TAP_SWALLOW);
	assert(S(1, 1, 5, 5, 3000) == B2L_TAP_SWALLOW && S(1, 1, 5, 400, 3050) == B2L_TAP_SWALLOW && S(1, 0, 5, 5, 3100) == B2L_TAP_SWALLOW);
	/* begun while on, off before the lift: iOS gets the lift, and nothing wakes */
	assert(S(0, 1, 7, 7, 4000) == B2L_TAP_PASS && S(1, 1, 8, 8, 4050) == B2L_TAP_PASS && S(1, 0, 8, 8, 4100) == B2L_TAP_PASS);
	/* begun while off, on by something else before the lift: no Home press, and iOS never hears of it */
	assert(S(1, 1, 7, 7, 5000) == B2L_TAP_SWALLOW && S(0, 1, 8, 8, 5050) == B2L_TAP_SWALLOW && S(0, 0, 8, 8, 5100) == B2L_TAP_SWALLOW);
	assert(S(0, 1, 7, 7, 5200) == B2L_TAP_PASS && S(0, 0, 7, 7, 5250) == B2L_TAP_PASS);
	/* at random: iOS sees whole contacts only, and a wake needs the display off */
	srand(3); bool down = false, seen = false, off = false; uint64_t ms = 9000;
	for (int i = 0; i < 200000; i++) {
		if (rand() % 7 == 0) off = !off;
		bool next = rand() % 3 ? !down : down; ms += rand() % 400;
		enum b2l_tap_wake_verdict v = S(off, next, rand() % 500, rand() % 500, ms);
		if (v == B2L_TAP_PASS && next) { assert(seen || !off); assert(seen || !down); seen = true; }
		else if (v == B2L_TAP_PASS) seen = false;
		else { assert(!seen); assert(v != B2L_TAP_WAKE || (off && down && !next)); }
		down = next;
	}
	/* several fingers: together no tap, and no lift goes missing */
#define F(f, off, down, ms) b2l_tap_wake_finger(all, 10, f, off, down, 50, 50, (ms) * 1000ull)
	struct b2l_tap_wake all[10] = { { 0 } };
	assert(F(0, 1, 1, 1) == B2L_TAP_SWALLOW && F(1, 1, 1, 20) == B2L_TAP_SWALLOW && F(0, 1, 0, 90) == B2L_TAP_SWALLOW && F(1, 1, 0, 95) == B2L_TAP_SWALLOW);
	assert(F(1, 1, 1, 200) == B2L_TAP_SWALLOW && F(1, 1, 0, 260) == B2L_TAP_WAKE);
	assert(F(0, 0, 1, 300) == B2L_TAP_PASS && F(1, 1, 1, 320) == B2L_TAP_SWALLOW && F(0, 1, 0, 340) == B2L_TAP_PASS && F(1, 1, 0, 360) == B2L_TAP_SWALLOW);
	assert(F(0, 1, 1, 400) == B2L_TAP_SWALLOW && F(1, 0, 1, 420) == B2L_TAP_PASS && F(0, 0, 0, 440) == B2L_TAP_SWALLOW && F(1, 0, 0, 460) == B2L_TAP_PASS);
	puts("tap to wake: ok");
	return 0;
}
'''
with tempfile.TemporaryDirectory() as td:
    d = Path(td); (d / 't.c').write_text(TEST)
    subprocess.run(['cc', '-std=c11', '-Wall', '-Wextra', '-Werror', '-fsanitize=address,undefined', '-I', str(ARM / 'hid'), str(d / 't.c'), '-o', str(d / 't')], check=True)
    subprocess.run([str(d / 't')], check=True)
hid = (ARM / 'hid/B2LHID.cpp').read_text()
entry = hid[hid.index('extern "C" void\nb2l_hid_touch_frame('):]
assert entry.index('b2l_tap_wake_finger(') < entry.index('b2l_hid_touch_display_y(')
assert 'enabled && b2l_fb_display_off()' in entry and re.search(r'b2l_hid_key\(3, 1\);\s+IOSleep\(40\);\s+b2l_hid_key\(3, 0\);', entry)
fb = (ARM / 'B2LFramebuffer.cpp').read_text()
power = fb[fb.index('case kB2LFBSetDisplayPower: {'):]
assert power.index('fAskedOff, args->scalarInput[0] == 0') < power.index('displayPower(args->scalarInput[0] == 1)')
