/* SPDX-License-Identifier: BSD-2-Clause */
/* Arguments of every kind a pipeline's reflection describes: tests/test_metal_reflection.py compares
 * what the driver reads out of the metadata with what the Mac's Metal says of the same functions. */
#include <metal_stdlib>
using namespace metal;

constant bool extra [[function_constant(0)]];
constant bool absent [[function_constant(1)]];

enum mode : uint { mode_a, mode_b };
enum class small_mode : uchar { a, b };
struct leaf { float3 position; packed_float3 normal; half2 uv; mode m; small_mode s; bool on; };
struct branch { leaf one; leaf many[5]; float4x4 matrices[3]; half3x2 h; uint counts[2][3]; ulong wide; char4 bytes; };
struct counters { atomic_uint hits; atomic_int misses; uint pad[2]; };
struct inner_set { texture2d<half> image [[id(0)]]; sampler smp [[id(1)]]; float scale [[id(2)]]; };
struct set {
	float time [[id(0)]];
	constant branch *tree [[id(3)]];
	device counters *counts [[id(4)]];
	const device float4 *points [[id(5)]];
	array<texture2d<float>, 4> pictures [[id(10)]];
	texture2d_array<float, access::write> layers [[id(20)]];
	depthcube<float> shadow [[id(21)]];
	inner_set inside [[id(30)]];
	inner_set several [[id(40)]] [2];
	leaf plain [[id(50)]];
	float table [[id(60)]] [7];
};
struct v_in { float3 position [[attribute(0)]]; float2 uv [[attribute(3)]]; };
struct v_out { float4 position [[position]]; float2 uv; };

vertex v_out reflect_vertex(v_in in [[stage_in]], constant branch &b [[buffer(2)]], constant float4x4 *m [[buffer(4)]],
			    constant uint &unused [[buffer(5)]], uint id [[instance_id]],
			    constant float2 &shift [[buffer(7), function_constant(extra)]],
			    constant float2 &gone [[buffer(8), function_constant(absent)]])
{
	v_out o;
	o.position = m[id] * float4(in.position + b.one.position, 1);
	o.uv = in.uv + b.many[id].normal.xy;
	if (extra) o.uv += shift;
	if (absent) o.uv += gone;
	return o;
}

fragment float4 reflect_fragment(v_out in [[stage_in]], constant set &s [[buffer(0)]], texture2d<float> a [[texture(1)]],
				 texturecube<half> c [[texture(2)]], texture3d<uint> v [[texture(3)]], depth2d<float> d [[texture(4)]],
				 texture2d_ms<float> ms [[texture(5)]], array<texture2d<float>, 3> list [[texture(8)]],
				 texture1d<int> line [[texture(12)]], texturecube_array<float> ca [[texture(13)]],
				 sampler smp [[sampler(0)]], sampler other [[sampler(3)]], const device leaf *leaves [[buffer(3)]],
				 device counters &k [[buffer(6)]])
{
	float4 r = a.sample(smp, in.uv) + float4(c.sample(other, float3(in.uv, 1))) + float4(v.read(uint3(0)));
	r += d.sample(smp, in.uv) + ms.read(uint2(0), 1) + list[2].sample(smp, in.uv) + float4(line.read(0u)) + ca.sample(smp, float3(1), 0);
	r += s.time + s.tree->one.position.x + s.pictures[1].sample(smp, in.uv) + s.points[0] + s.inside.scale + s.table[2];
	atomic_fetch_add_explicit(&k.hits, 1, memory_order_relaxed);
	return r + leaves[1].position.x + float4(s.inside.image.sample(s.inside.smp, in.uv)) + s.shadow.sample(smp, float3(1));
}

kernel void reflect_kernel(texture2d<float, access::read_write> rw [[texture(0)]], texture3d<half, access::write> w [[texture(1)]],
			   texture_buffer<uint> tb [[texture(2)]], texture2d_ms_array<float> msa [[texture(3)]],
			   threadgroup float4 *work [[threadgroup(0)]], threadgroup branch &work2 [[threadgroup(1)]],
			   device float *out [[buffer(0)]], constant packed_float3 *p [[buffer(1)]], constant mode &m [[buffer(2)]],
			   device atomic_uint *n [[buffer(3)]], constant leaf *fixed [[buffer(4)]], device void *raw [[buffer(5)]],
			   constant half3x3 &hm [[buffer(6)]], constant float2x4 *grid [[buffer(7)]],
			   uint3 at [[thread_position_in_grid]])
{
	work[0] = rw.read(at.xy); work2.wide = tb.read(at.x).x;
	rw.write(work[0] + msa.read(at.xy, 0, 0), at.xy);
	w.write(half4(work2.wide), at);
	out[at.x] = p[at.x].y + m + fixed[at.x & 3].position.x + hm[0][0] + grid[1][at.x & 1].x;
	((device uint *)raw)[at.x] = atomic_load_explicit(n, memory_order_relaxed);
}
