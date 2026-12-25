/* SPDX-License-Identifier: BSD-2-Clause */
/* What VFX (the Weather wallpaper) leaves out: buffers a shader compares with null before it reads
 * them, nil members of an argument buffer, one slice of a 1D array as a 1D texture, and the packed
 * 32-bit float formats. */
#include <metal_stdlib>
using namespace metal;

struct members {
	texture2d<float> gone [[id(0)]];
	texture2d<float> here [[id(1)]];
	sampler smp [[id(2)]];
	constant float4 *zeros [[id(3)]];
	device float4 *maybe [[id(4)]];
};

kernel void unbound(constant members &m [[buffer(0)]], device const float4 *a [[buffer(1)]],
		    constant float4 *b [[buffer(2)]], device float4 *out [[buffer(3)]],
		    texture1d<float> line [[texture(0)]], uint id [[thread_position_in_grid]])
{
	out[0] = float4(a == nullptr, b == nullptr, m.maybe == nullptr, a != nullptr);
	out[1] = a ? a[id] : float4(-1);
	out[2] = b ? b[id + 1] : float4(-2);
	out[3] = m.maybe ? m.maybe[id] : float4(-3);
	out[4] = m.gone.read(uint2(id));
	out[5] = m.here.read(uint2(id));
	out[6] = m.zeros[id];
	out[7] = line.read(id + 1);
}

struct colours { float4 position [[position]]; float4 colour; };

/* custom_mesh_vert's question, asked where it asks it */
vertex colours optional_colours(uint v [[vertex_id]], device const float4 *c [[buffer(5)]])
{
	return { float4(v & 1 ? 1 : -1, v & 2 ? 1 : -1, 0.5, 1), c ? c[0] : float4(0.5, 0.25, 1.5, 1) };
}
fragment float4 pass_colours(colours in [[stage_in]]) { return in.colour; }

kernel void packed_read(texture2d<float> f92 [[texture(0)]], texture2d<float> f93 [[texture(1)]],
			device float4 *out [[buffer(0)]], uint id [[thread_position_in_grid]])
{
	out[id * 2] = f92.read(uint2(id, 0));
	out[id * 2 + 1] = f93.read(uint2(id, 0));
}

/* the layout of a set, asked of a function whose helper is linked in later (VFX's custom materials) */
struct treatment { float4 colour; float2 more; };
[[visible]] treatment linked_later(half4 colour, constant float4 *zeros, uint mask);
struct material { constant float4 *zeros [[id(0)]]; texture2d<half> image [[id(1)]]; float4 tint [[id(2)]]; };
fragment half4 needs_link(colours in [[stage_in]], constant material &m [[buffer(4)]])
{
	treatment t = linked_later(m.image.read(uint2(in.position.xy)), m.zeros, 3);
	return half4(t.colour + m.tint * t.more.xyxy);
}

/* a buffer the shader names and does not come to read, in the way of particle_quad_vert; or does (zeros) */
struct sets { device const float4 *sixth [[id(0)]]; };
kernel void named(constant uint &mode [[buffer(0)]], device const float4 *a [[buffer(1)]],
		  constant sets &s [[buffer(2)]], device float4 *out [[buffer(3)]], uint id [[thread_position_in_grid]])
{
	out[0] = mode & 1 ? a[id + 9] : float4(5);
	out[1] = mode & 2 ? s.sixth[id + 9] : float4(6);
}
