#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause
"""Compile the actual b2l_hid_touch_starts_at_edge from B2LHID.cpp and check the edge band."""
import pathlib, re, subprocess, tempfile
ROOT = pathlib.Path(__file__).resolve().parents[1]
src = (ROOT / 'xnu-overlay/iokit/Kernel/arm/hid/B2LHID.cpp').read_text()
m = re.search(r'extern "C" int\nb2l_hid_touch_starts_at_edge\(.*?\n}\n', src, re.S)
assert m, 'function not found'
# The driver side: latched on the first sample, sent with every sample, dropped on lift.
touch = src[src.index('B2LHIDTouch::touch(int finger'):src.index('/* key: 0 power')]
assert touch.count('b2l_hid_touch_starts_at_edge(') == 1 and re.search(r'if \(!was && down\) \{\n\t\tuint32_t edgeUM = B2L_TOUCH_EDGE_UM;\n\t\tPE_parse_boot_argn\("b2l_touch_edge_um", &edgeUM, sizeof\(edgeUM\)\);\n\t\tfFromEdge\[finger\] =', touch)
assert 'if (fFromEdge[i]) {\n\t\t\tmask |= kIOHIDDigitizerEventFromEdgeTip;' in touch
assert touch.index('mask |= kIOHIDDigitizerEventFromEdgeTip') < touch.index('kIOHIDEventFieldDigitizerEventMask, mask')
assert 'if (!down) {\n\t\tfFromEdge[finger] = false;' in touch
header = (ROOT / 'xnu-overlay/iokit/Kernel/arm/hid/IOHIDEventTypes.h').read_text()
assert re.search(r'kIOHIDDigitizerEventFromEdgeTip\s*=\s*1<<11', header)
PROGRAM = '#include <assert.h>\n#include <stdint.h>\n#include <stdio.h>\n' + m.group(0).replace('extern "C" ', '') + r'''
#define E(x,y) b2l_hid_touch_starts_at_edge(x,y,4000,68,151)
int main(void){
 /* 4 mm of a 68 x 151 mm surface: 240 units across, 108 units along. */
 assert(E(2000,4095)&&E(2000,3987)&&!E(2000,3986));     /* bottom: home and app switcher */
 assert(E(2000,0)&&E(2000,108)&&!E(2000,109));          /* top */
 assert(E(0,2000)&&E(240,2000)&&!E(241,2000));          /* left */
 assert(E(4095,2000)&&E(3855,2000)&&!E(3854,2000));     /* right */
 assert(!E(2047,2047)&&E(100,100)&&E(4000,4000));       /* centre, corners */
 assert(E(-50,2000)&&E(2000,9000));                     /* out-of-range samples clamp to the edge */
 /* Off, and degenerate surfaces, mark nothing. */
 for(int v=0;v<=4095;v+=5){
  assert(!b2l_hid_touch_starts_at_edge(v,v,0,68,151));
  assert(!b2l_hid_touch_starts_at_edge(v,v,4000,0,151)&&!b2l_hid_touch_starts_at_edge(v,v,4000,68,0));
 }
 /* The band grows with the margin and never covers the centre. */
 int last=0;
 for(uint32_t um=0;um<=200000;um+=500){
  int n=0;for(int y=0;y<=4095;y++)n+=b2l_hid_touch_starts_at_edge(2047,y,um,68,151);
  assert(n>=last&&n<4096);last=n;
  assert(!b2l_hid_touch_starts_at_edge(2047,2047,um,68,151));
 }
 assert(!b2l_hid_touch_starts_at_edge(2047,2047,0xffffffffu,1,1));
 puts("Touch edge: 4 mm band on all four sides, off at 0, clamped margin never reaches the centre PASS");
}
'''
with tempfile.TemporaryDirectory() as td:
    d = pathlib.Path(td); (d / 't.c').write_text(PROGRAM)
    subprocess.run(['clang', '-std=c11', '-Wall', '-Wextra', '-Werror', '-fsanitize=address,undefined', str(d / 't.c'), '-o', str(d / 't')], check=True)
    subprocess.run([str(d / 't')], check=True)
