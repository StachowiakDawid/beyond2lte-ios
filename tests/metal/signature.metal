/* Every type a stitchable function takes that Core Image or the table in air_reflect.c names. */
#include <CoreImage/CoreImage.h>
using namespace metal;
struct In { packed_float3 p; float2x3 m; int a[3]; };
struct Out { In i; float4 c; uchar2 u; };
enum class E1 : int { a, b };
typedef float4 myvec;
extern "C" {
[[stitchable]] void w1(uint a, uint2 b, short c, short3 d, ushort e, ushort4 f, char g, char2 h, uchar i, uchar4 j, long k, ulong2 l, bool3 m, bfloat n, half2x3 o, float4x2 p) {}
[[stitchable]] Out w2(Out o, E1 e, myvec v, texture3d<float> t3, texture2d<half, access::write> tw, texture2d<float, access::read_write> tr, texture1d<float> t1, texturecube<float> tc, texture2d_array<float> ta, depth2d<float> td, sampler s, packed_float4 pf, array<float,4> arr, thread float4 &r) { return o; }
[[stitchable]] float4 w3(coreimage::sampler s, coreimage::sample_t a, coreimage::destination d) { return a; }
[[visible]] float4 w4(float4 a, constant float4 &b) { return a; }
}
extern "C" {
[[stitchable]] float4 matrices(float2x2 a, float2x3 b, float2x4 c, float3x2 d, float3x3 e, float3x4 f, float4x2 g, float4x3 h, float4x4 i,
                               half2x2 j, half2x4 k, half3x2 l, half3x3 m, half3x4 n, half4x2 o, half4x3 p, half4x4 q) { return i[0]; }
[[stitchable]] coreimage::sample_h pointers(coreimage::sampler_h src, constant float *t, device float4 *u, thread int &v,
                                            texture2d<float> tx, uint3 w, ulong x, bfloat3 y, packed_half2 z) { return half4(1); }
}
