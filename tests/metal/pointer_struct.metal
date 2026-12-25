/* The shape of Core Image's stitched sampler kernels: a function that returns a texture, a
 * sampler, a transform and a place in one struct, and one that takes them (tests/test_metal_struct.py).
 * Each texture keeps to the sampler of its own number: softpipe has one number for both. */
#include <metal_stdlib>
using namespace metal;
struct Source { texture2d<float> t; sampler s; constant float3x3 &m; float2 at; };
struct Pair { Source a, b; };

[[gnu::noinline]] static Source build(texture2d<float> t, sampler s, constant float3x3 &m, float2 at) { return { t, s, m, at }; }
[[gnu::noinline]] static Source moved(texture2d<float> t, sampler s, constant float3x3 &m, float2 at, float2 by) { return build(t, s, m, at + by); }
[[gnu::noinline]] static float4 look(Source src, float k) {
   float2 p = (src.m * float3(src.at, 1)).xy;
   return src.t.sample(src.s, p, level(0)) * k;
}

kernel void pointer_struct(texture2d<float> a [[texture(0)]], texture2d<float> b [[texture(1)]],
                           sampler s0 [[sampler(0)]], sampler s1 [[sampler(1)]],
                           constant float3x3 *m [[buffer(0)]], device float4 *out [[buffer(1)]],
                           uint2 id [[thread_position_in_grid]]) {
   float2 at = (float2(id) + 0.5) / 8;
   float4 r = look(build(a, s0, m[0], at), 1);
   if (id.x & 1)   /* one of the calls in a block of its own */
      r += look(moved(b, s1, m[1], at, float2(0.25, -0.125)), 0.5);
   else
      r -= look(build(b, s1, m[0], at), 2);
   out[id.y * 8 + id.x] = r + look(build(a, s0, m[1], at.yx), 4);
}
