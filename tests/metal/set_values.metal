/* SPDX-License-Identifier: BSD-2-Clause */
/* Argument buffers as VFX (the Weather wallpaper) declares them: plain values between the
 * descriptors, ids with gaps, a struct inside the set, more textures than a shader can bind,
 * and sets that function constants switch off. */
#include <metal_stdlib>
using namespace metal;

/* WIDE for softpipe, which reads narrow constants as whole words and takes a texture by its
 * sampler's number: what the Mali compiles is the other form, and the layout is checked in both. */
#if WIDE
typedef uint tiny; typedef uint small; typedef uint4 small4;
#define SAMPLE(t, s) t.read(uint2(0))
#else
typedef uchar tiny; typedef ushort small; typedef ushort4 small4;
#define SAMPLE(t, s) t.sample(s, float2(0.5))
#endif

constant bool other_api_ [[function_constant(0)]];
constant bool other_api = is_function_constant_defined(other_api_) ? other_api_ : false;

struct wrapped { texture2d<float> storage [[id(0)]]; };
struct slice { small offset [[id(0)]]; small count [[id(1)]]; };

struct scene {
	float dt [[id(0)]];
	float time [[id(1)]];
	constant float4 *lights [[id(10)]];
	texture2d<float> first [[id(20)]];
	texture2d<float> second [[id(21)]];
	texture2d<float> third [[id(22)]];
	constant float4 *more [[id(33)]];
};
struct material {
	float4x4 transform [[id(0)]];
	tiny flag [[id(1)]];
	float3 axis [[id(5)]];
	slice part [[id(40)]];
	small4 table [[id(50)]] [3];
	sampler smp [[id(200)]];
	wrapped picture [[id(201)]];
	texture2d<float> last [[id(230)]];
	device uint *seen [[id(240)]];
};
struct unused_set {
	texture2d<float> a [[id(500)]], b [[id(501)]], c [[id(502)]], d [[id(503)]], e [[id(504)]], f [[id(505)]];
	texture2d<float> g [[id(506)]], h [[id(507)]], i [[id(508)]], j [[id(509)]], k [[id(510)]], l [[id(511)]];
	texture2d<float> m [[id(512)]], n [[id(513)]], o [[id(514)]], p [[id(515)]];
	constant float4 *q [[id(525)]];
};

/* a struct of pointers, given by address to a function that is not inlined */
struct attachment {
	constant uint *header;
	device float4 *data;
	void put(uint at, float4 v) __attribute__((noinline)) { data[at * 8 + header[0]] = v; }
	void add(uint at, uint k, float4 v) __attribute__((noinline)) { data[at * 8 + header[k]] += v; }
};

kernel void values(constant scene &s [[buffer(0)]], constant material &m [[buffer(2)]],
		   constant unused_set &u [[buffer(11), function_constant(other_api)]],
		   constant uint *header [[buffer(4)]], device float4 *out [[buffer(5)]],
		   depth2d<float> depth [[texture(0)]], uint id [[thread_position_in_grid]])
{
	constexpr sampler own(filter::nearest);
	attachment a = { header, out };
	a.put(id, float4(s.dt, s.time, float(m.flag), m.axis.y));
	a.add(id, 1, m.transform[id & 3] + s.lights[id & 1]);
	a.add(id, 2, float4(m.part.offset, m.part.count, float2(m.table[id % 3].xy)));
	a.add(id, 3, SAMPLE(m.picture.storage, m.smp) + SAMPLE(m.last, own) * 10);
	a.add(id, 4, SAMPLE(s.second, own) + s.more[1]);
	a.add(id, 5, float4(depth.get_width(), depth.get_height(), depth.get_width(1), depth.get_height(1)));
	m.seen[id] = id + 100;
	if (other_api)
		out[id * 8] = SAMPLE(u.a, own) + SAMPLE(u.p, own) + u.q[id];
}
