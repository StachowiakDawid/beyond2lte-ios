/* SPDX-License-Identifier: BSD-2-Clause */
/* A texel fetch from a texture that is not bound, beside a sample through a sampler further on: Mali's
 * fetches name sampler 0, which nobody binds here. */
#include <metal_stdlib>
using namespace metal;

kernel void fetch_and_sample(texture2d<float> missing [[texture(0)]], texture2d<float> there [[texture(1)]],
			     sampler s [[sampler(1)]], device float4 *out [[buffer(0)]], uint id [[thread_position_in_grid]])
{
	out[id * 2] = missing.read(uint2(id, 0));
	out[id * 2 + 1] = there.sample(s, float2(0.5), level(0));
}

struct corner { float4 position [[position]]; };
vertex corner corners(uint v [[vertex_id]]) { return { float4(v & 1 ? 1 : -1, v & 2 ? 1 : -1, 0.5, 1) }; }
fragment float4 both(corner in [[stage_in]], texture2d<float> missing [[texture(0)]],
		     texture2d<float> there [[texture(1)]], sampler s [[sampler(1)]])
{
	return max(missing.read(uint2(in.position.xy)), there.sample(s, float2(0.5)));
}
fragment float4 plain(corner in [[stage_in]], texture2d<float> there [[texture(0)]])
{
	return there.read(uint2(0));
}
