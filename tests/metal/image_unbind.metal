// SPDX-License-Identifier: BSD-2-Clause
#include <metal_stdlib>
using namespace metal;

kernel void three_images(texture2d<float, access::write> a [[texture(0)]], texture2d<float, access::write> b [[texture(1)]],
                         texture2d<float, access::write> c [[texture(2)]], uint2 at [[thread_position_in_grid]])
{
	a.write(float4(1), at);
	b.write(float4(2), at);
	c.write(float4(3), at);
}

kernel void one_image(texture2d<float, access::write> a [[texture(0)]], uint2 at [[thread_position_in_grid]])
{
	a.write(float4(4), at);
}
