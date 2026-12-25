/* SPDX-License-Identifier: BSD-2-Clause */
#include <metal_stdlib>
using namespace metal;
constant uint add [[function_constant(0)]];

kernel void
count(device uint *out [[buffer(0)]], uint i [[thread_position_in_grid]])
{
	out[i] = i + add;
}
