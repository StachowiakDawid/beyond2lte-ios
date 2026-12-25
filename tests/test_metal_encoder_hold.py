#!/usr/bin/env python3
"""The Metal encoders own what they were given until they end (hakiosmetal_air.m, rw_hold)."""
import pathlib, re, subprocess, tempfile
src = (pathlib.Path(__file__).resolve().parents[1] / 'userspace/metal/scion/hakiosmetal_air.m').read_text()
cut = lambda a, b: src[src.index(a):src.index(b)]
helpers = cut('static void\nrw_hold(', '@implementation HakiosMetalRenderEncoder {')
render = cut('@implementation HakiosMetalRenderEncoder {', '@implementation HakiosMetalComputeEncoder {')
compute = cut('@implementation HakiosMetalComputeEncoder {', '@implementation HakiosMetalBlitEncoder {')

# Every object slot of both encoders is stored through rw_hold and given back by rwDropAll.
for name, body, borrowed in (('render', render, {'_commandBuffer', '_b2lLastDraw', '_b2lViews'}), ('compute', compute, {'_commandBuffer'})):
    ivars = body[:body.index('\n}\n')]
    slots = {m for m in re.findall(r'^\t(?:id|\w+ \*) ?\*?(_\w+)', ivars, re.M)} | {m for m in re.findall(r'^\t\w+ \*(_\w+)', ivars, re.M)}
    slots -= borrowed
    assert len(slots) >= 4, slots
    drop = body[body.index('- (void)rwDropAll'):]; drop = drop[:drop.index('\n}\n')]
    for s in slots:
        assert re.search(r'\b%s\b' % s, drop), f'{name}: {s} is not dropped'
        assert not re.search(r'^\s*%s(\[\w+\])?\s*=[^=]' % s, body, re.M), f'{name}: {s} is stored without rw_hold'
    assert body.count('[self rwDropAll]') == 2, name   # -dealloc and -endEncoding

test = '''#import <Foundation/Foundation.h>
#include <assert.h>
''' + helpers + '''
static int gone;
@interface T : NSObject @end
@implementation T - (void)dealloc { gone++; [super dealloc]; } @end
int main(void) {
	id slot[2] = { nil, nil };
	@autoreleasepool { T *t = [[T alloc] init]; rw_hold(&slot[0], t); [t release]; }
	assert(gone == 0);                       /* the caller let go; the encoder still has it */
	rw_hold(&slot[0], slot[0]); assert(gone == 0);
	T *u = [[T alloc] init]; rw_hold(&slot[0], u); assert(gone == 1);
	rw_hold(&slot[1], u); [u release]; assert(gone == 1);
	rw_drop(slot, 2); assert(gone == 2 && slot[0] == nil && slot[1] == nil);
	rw_drop(slot, 2); assert(gone == 2);
	return 0;
}
'''
with tempfile.TemporaryDirectory() as d:
    f = pathlib.Path(d) / 't.m'; f.write_text(test)
    subprocess.run(['clang', '-fno-objc-arc', '-fsanitize=address', '-Wall', '-Werror', '-framework', 'Foundation', str(f), '-o', d + '/t'], check=True)
    subprocess.run([d + '/t'], check=True)
print('test_metal_encoder_hold: ok')
