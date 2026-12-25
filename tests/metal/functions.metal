// SPDX-License-Identifier: BSD-2-Clause
#include <metal_stdlib>
using namespace metal;

// Every kernel writes 8 words a thread. The functions are not inlined, so that structs travel whole.
// WIDE: Mesa's nir_to_tgsi has no numbers of 8 or 16 bits, so softpipe runs all of this with 32.
#if WIDE
typedef uint small;
typedef int tiny;
typedef uint half_word;
typedef float real;
typedef float3 real3;
#else
typedef uchar small;
typedef short tiny;
typedef ushort half_word;
typedef half real;
typedef half3 real3;
#endif

struct Inner {
	float3 at;
	small kind;
};
struct Hit {
	small found;
	float3 where;
	float far;
	Inner in;
	tiny tail[3];
};

[[clang::noinline]] static Hit cast_ray(uint i, device const uint *seed)
{
	Hit h;
	h.found = small(seed[i % 16] & 1);
	h.where = float3(i, i * 2, seed[(i + 1) % 16] % 100);
	h.far = float(i) * 0.5f;
	h.in.at = h.where.zyx + 1.0f;
	h.in.kind = small(seed[i % 16] % 4);
	for (int k = 0; k < 3; k++)
		h.tail[k] = tiny(i * 3 + k) - 7;
	return h;
}

[[clang::noinline]] static uint fold(Hit h, float scale)
{
	return uint(int(dot(h.where, h.in.at) * scale) + h.tail[0] * 3 + h.tail[1] * 5 + h.tail[2] * 7 + h.in.kind * 1000 +
	    (h.found != 0 ? 100000 : 0));
}

// structs with a struct and an array in them, returned and passed whole
kernel void whole(device uint *out [[buffer(0)]], device const uint *seed [[buffer(1)]], uint i [[thread_position_in_grid]])
{
	Hit h = cast_ray(i, seed);
	Hit k = cast_ray(i + 5, seed);
	out[8 * i] = fold(h, 1.0f);
	out[8 * i + 1] = fold(k, 2.0f);
	out[8 * i + 2] = h.in.kind;
	out[8 * i + 3] = as_type<uint>(h.far);
	out[8 * i + 4] = uint(int(k.tail[2]));
	out[8 * i + 5] = h.found;
	h = h.found != 0 ? k : h;
	out[8 * i + 6] = fold(h, 1.0f);
	out[8 * i + 7] = as_type<uint>(h.in.at.y);
}

// a table of functions, called at an index the compiler does not know; one of them writes to a buffer
struct Material {
	real3 color;
	float shine;
};
typedef Material (*material_fn)(float3 at, Inner in, device atomic_uint *count);

[[clang::noinline]] static Material top(float3 at, Inner in, device atomic_uint *)
{
	return { real3(at), float(in.kind) };
}
[[clang::noinline]] static Material middle(float3 at, Inner in, device atomic_uint *count)
{
	atomic_fetch_add_explicit(count, 1, memory_order_relaxed);
	return { real3(at.zxy), in.at.x };
}
[[clang::noinline]] static Material bottom(float3 at, Inner in, device atomic_uint *)
{
	Material m = { real3(0.0f), 1.0f };
	for (int k = 0; k <= int(in.kind); k++) {
		m.color += real3(k + 1);
		m.shine *= 2.0f + at.x;
	}
	return m;
}

[[clang::noinline]] static Material shade(thread material_fn *table, uint first, uint second, float3 at, Inner in,
                                          device atomic_uint *count)
{
	Material m = table[first](at, in, count);
	if (m.shine > 2.0f)
		m.color += table[second](at + 1.0f, in, count).color;
	return m;
}

kernel void table(device uint *out [[buffer(0)]], device const uint *seed [[buffer(1)]],
                  device atomic_uint *count [[buffer(2)]], uint i [[thread_position_in_grid]])
{
	material_fn fns[4] = { top, middle, bottom, middle };
	Inner in = { float3(seed[(i + 3) % 16] % 50), small(i % 4) };
	Material m = shade(fns, seed[i % 16] % 4, i % 3, float3(i % 7, 1, 2), in, count);
	for (int k = 0; k < 3; k++)
		out[8 * i + k] = as_type<uint>(float(m.color[k]));
	out[8 * i + 3] = as_type<uint>(m.shine);
	for (int k = 4; k < 8; k++)
		out[8 * i + k] = 0;
}

// seven numbers at once: fourteen bytes, if not WIDE
struct Shorts {
	half_word v[7];
};
kernel void shorts(device uint *out [[buffer(0)]], device const Shorts *in [[buffer(1)]], device Shorts *copy [[buffer(2)]],
                   uint i [[thread_position_in_grid]])
{
	Shorts s = in[i % 4];
	copy[i] = in[(i + 1) % 4];
	s.v[i % 7] = 9;
	uint sum = 0;
	for (int k = 0; k < 7; k++)
		sum = sum * 3 + s.v[k];
	for (int k = 0; k < 8; k++)
		out[8 * i + k] = sum + k;
}

// one of four tables of different lengths
constant real3 pal0[2] = { real3(1, 2, 3), real3(4, 5, 6) };
constant real3 pal1[5] = { real3(7, 8, 9), real3(1, 0, 1), real3(2, 2, 2), real3(3, 4, 3), real3(9, 9, 1) };
constant real3 pal2[3] = { real3(0.5, 8, 9), real3(1, 0.25, 1), real3(2, 2, 0.125) };
kernel void palettes(device uint *out [[buffer(0)]], device const uint *seed [[buffer(1)]], uint i [[thread_position_in_grid]])
{
	constant real3 *p = pal0;
	uint n = 2;
	switch (seed[i % 16] % 4) {
	case 1: p = pal1; n = 5; break;
	case 2: p = pal2 + 1; n = 2; break;
	case 3: p = pal1 + 2; n = 3; break;
	}
	real3 c = p[i % n], d = p[(i + 1) % n];
	for (int k = 0; k < 3; k++) {
		out[8 * i + k] = as_type<uint>(float(c[k]));
		out[8 * i + 4 + k] = as_type<uint>(float(d[k]));
	}
	out[8 * i + 3] = out[8 * i + 7] = n;
}

// a texture and a sampler that belong to the program, not to the kernel
constant texture2d<float> lut [[texture(3)]];
constant sampler nearest [[sampler(3)]];	// the same number: nir_to_tgsi has one for both
[[clang::noinline]] static float4 look(float2 at)
{
	return lut.sample(nearest, at, level(0));
}
kernel void scoped(device uint *out [[buffer(0)]], texture2d<float> own [[texture(0)]], uint i [[thread_position_in_grid]])
{
	float4 a = look(float2((i % 4 + 0.5f) / 4, (i / 4 % 4 + 0.5f) / 4)), b = own.read(uint2(i % 4, i / 4 % 4));
	for (int k = 0; k < 4; k++) {
		out[8 * i + k] = as_type<uint>(a[k]);
		out[8 * i + 4 + k] = as_type<uint>(b[k]);
	}
}
