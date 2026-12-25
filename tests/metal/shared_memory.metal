// SPDX-License-Identifier: BSD-2-Clause
#include <metal_stdlib>
using namespace metal;

// Each thread leaves its number in the group's memory and reads its mirror image's after the barrier.
kernel void mirror(device uint *out [[buffer(0)]], threadgroup uint4 *mine [[threadgroup(0)]],
                   uint at [[thread_index_in_threadgroup]], uint3 group [[threadgroup_position_in_grid]],
                   uint3 groups [[threadgroups_per_grid]], uint3 size [[threads_per_threadgroup]])
{
	uint first = (group.y * groups.x + group.x) * size.x;
	mine[at] = uint4(first + at);
	threadgroup_barrier(mem_flags::mem_threadgroup);
	out[first + at] = mine[size.x - 1 - at].w;
}

// VideoToolbox's scaler in small: the buffer is always declared, and a function constant says whether it is used.
constant bool uses [[function_constant(66)]];
kernel void maybe(device uint *out [[buffer(0)]], threadgroup uint4 *mine [[threadgroup(0)]],
                  uint at [[thread_index_in_threadgroup]], uint3 group [[threadgroup_position_in_grid]],
                  uint3 groups [[threadgroups_per_grid]], uint3 size [[threads_per_threadgroup]])
{
	uint first = (group.y * groups.x + group.x) * size.x, value = first + size.x - 1 - at;
	if (uses) {
		mine[at] = uint4(first + at);
		threadgroup_barrier(mem_flags::mem_threadgroup);
		value = mine[size.x - 1 - at].w;
	}
	out[first + at] = value;
}
