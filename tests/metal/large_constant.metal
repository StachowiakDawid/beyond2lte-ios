/* SPDX-License-Identifier: BSD-2-Clause */
/* `constant` arrays longer than a uniform buffer of the Mali can be (64 KiB):
 * constants_by_address in userspace/metal/air/air_metal.c. */
#include <metal_stdlib>
using namespace metal;

struct point { packed_float2 at; float shade; uint number; };	/* 16 bytes */
struct known { float4 tint; uint step; uint first; };		/* small: stays a uniform buffer */

kernel void gather(constant point *points [[buffer(0)]], device uint4 *out [[buffer(1)]],
                   constant known &k [[buffer(2)]], constant uint *unaligned [[buffer(3)]],
                   uint id [[thread_position_in_grid]])
{
	constant point &p = points[k.first + id * k.step];
	out[id] = uint4(p.number, as_type<uint>(p.shade), as_type<uint>(p.at[1]), unaligned[id]);
}

struct corner { float4 position [[position]]; float shade [[flat]]; };

vertex corner patch_vertex(uint id [[vertex_id]], constant point *points [[buffer(0)]], constant known &k [[buffer(1)]])
{
	constant point &p = points[id];
	return { float4(float2(p.at), 0, 1), p.shade * k.tint.x };
}

fragment float4 patch_fragment(corner in [[stage_in]], constant float4 *table [[buffer(0)]])
{
	return float4(in.shade, table[uint(in.position.x) * 512].xyz);	/* up to 120 KiB in */
}
