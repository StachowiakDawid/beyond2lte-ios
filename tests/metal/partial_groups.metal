// SPDX-License-Identifier: BSD-2-Clause
#include <metal_stdlib>
using namespace metal;

// Every thread writes what it was told about the grid to its own row, and counts itself.
kernel void partial_groups(device uint *out [[buffer(0)]], device atomic_uint *runs [[buffer(1)]],
                           uint3 at [[thread_position_in_grid]], uint3 local [[thread_position_in_threadgroup]],
                           uint3 group [[threadgroup_position_in_grid]], uint3 size [[threads_per_threadgroup]],
                           uint3 groups [[threadgroups_per_grid]], uint3 grid [[threads_per_grid]],
                           uint index [[thread_index_in_threadgroup]])
{
	uint3 all = groups * uint3(8, 4, 2);
	device uint *row = out + 20 * (at.x + all.x * (at.y + all.y * at.z));

	atomic_fetch_add_explicit(runs, 1, memory_order_relaxed);
	row[0] = at.x; row[1] = at.y; row[2] = at.z;
	row[3] = local.x; row[4] = local.y; row[5] = local.z;
	row[6] = group.x; row[7] = group.y; row[8] = group.z;
	row[9] = size.x; row[10] = size.y; row[11] = size.z;
	row[12] = groups.x; row[13] = groups.y; row[14] = groups.z;
	row[15] = grid.x; row[16] = grid.y; row[17] = grid.z;
	row[18] = index;
	row[19] = 1;
}

kernel void waits(device uint *out [[buffer(0)]], threadgroup uint *shared [[threadgroup(0)]],
                  uint at [[thread_position_in_grid]], uint local [[thread_position_in_threadgroup]])
{
	shared[local] = at;
	threadgroup_barrier(mem_flags::mem_threadgroup);
	out[at] = shared[0];
}

// This barrier holds back one SIMD group, not the threadgroup, so a grid with threads
// missing is fine. Each thread reads back what it wrote before it.
kernel void in_step(device uint *out [[buffer(0)]], uint at [[thread_position_in_grid]])
{
	out[at] = at;
	simdgroup_barrier(mem_flags::mem_device);
	out[at] = out[at] * 3 + 1;
	simdgroup_barrier(mem_flags::mem_device | mem_flags::mem_threadgroup);
	out[at] += 5;
	simdgroup_barrier(mem_flags::mem_none);
}
