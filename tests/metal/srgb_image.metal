/* SPDX-License-Identifier: BSD-2-Clause
 * A kernel that writes the same colours into two textures, one of them at a level chosen at run time. */
#include <metal_stdlib>
using namespace metal;

kernel void srgb_image(texture2d<float, access::write> whole [[texture(0)]],
                       texture2d<float, access::write> level [[texture(1)]],
                       constant uint &lod [[buffer(0)]], uint2 at [[thread_position_in_grid]])
{
	float v = float(at.y * 16 + at.x) / 255.0;
	float4 c = float4(v, v * v, 1.25 - 1.5 * v, v);
	whole.write(c, at);
	if (at.x < level.get_width(lod) && at.y < level.get_height(lod))
		level.write(c, at, lod);
}
