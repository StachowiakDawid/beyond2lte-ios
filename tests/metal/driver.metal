/* SPDX-License-Identifier: BSD-2-Clause */
#include <metal_stdlib>
using namespace metal;
vertex float4 whole(uint i [[vertex_id]]) { return float4(i & 1 ? 3 : -1, i & 2 ? 3 : -1, 0.5, 1); }
struct two { float4 a [[color(0)]]; float4 b [[color(1)]]; };
fragment float4 paint(constant float4 &c [[buffer(0)]]) { return c; }
fragment two both(constant float4 &c [[buffer(0)]]) { two o; o.a = c; o.b = c.wzyx; return o; }
kernel void
four(texture2d<uint, access::read> from [[texture(0)]], texture2d<uint, access::write> to [[texture(1)]], uint2 at [[thread_position_in_grid]])
{
	uint2 p = uint2(at.x * 4, at.y);
	to.write(uint4(from.read(p).x, from.read(p + uint2(1, 0)).x, from.read(p + uint2(2, 0)).x, from.read(p + uint2(3, 0)).x), at);
}
