// SPDX-License-Identifier: BSD-2-Clause
#include <metal_stdlib>
using namespace metal;

// Far more values alive at once than the Mali has registers, across a loop, a branch and
// texture reads (whose source and destination share registers there): it must spill a lot.
// Separate variables, because an array would go to memory whole.
#define EACH(X) X(0) X(1) X(2) X(3) X(4) X(5) X(6) X(7) X(8) X(9) X(10) X(11) X(12) X(13) X(14) X(15) \
                X(16) X(17) X(18) X(19) X(20) X(21) X(22) X(23)
#define START(i) float4 v##i = in[i] * float(at.x + i) + float(at.y);
#define TURN(i) v##i = v##i.yzwx * carry + in[(i + k) & 63]; carry = carry.wxyz + v##i;
#define READ(i) v##i += t.sample(s, v##i.xy * 0.001f, level(v##i.z)).wzyx;
#define ADD(i) sum = sum * 0.5f + v##i;

kernel void pressure(texture2d<float> t [[texture(0)]], constant float4 *in [[buffer(0)]],
                     device float4 *out [[buffer(1)]], uint2 at [[thread_position_in_grid]])
{
	constexpr sampler s(filter::nearest);
	float4 carry = in[63], sum = 0;

	EACH(START)
	for (uint k = 0; k < uint(in[0].x); k++) {
		EACH(TURN)
		if (carry.x > in[1].y) {
			READ(0) READ(5) READ(10) READ(15) READ(20)
		}
	}
	EACH(ADD)
	out[at.x + 8 * at.y] = sum;
}
