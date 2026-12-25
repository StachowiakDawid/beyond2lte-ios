/* SPDX-License-Identifier: BSD-2-Clause
 * Interface between B2LMali and its one user client in backboardd. Open the
 * B2LMali service with type 0. Jobs are synchronous: submit returns when the
 * fragment job has finished, so a pass needs no fences.
 */
#ifndef _B2L_MALI_UAPI_H
#define _B2L_MALI_UAPI_H

#include <stdint.h>

enum {
	kB2LMaliLog           = 0,      /* struct in: text, logged with a prefix */
	kB2LMaliCreateBuffer  = 1,      /* in: bytes, flags; out: GPU VA, memory type */
	kB2LMaliMapSurface    = 2,      /* in: surface id; out: GPU VA, stride, w, h, format */
	kB2LMaliSubmit        = 3,      /* struct in: below; out: status, tiler ns, fragment ns */
	kB2LMaliInfo          = 4,      /* out: heap VA, heap bytes, cache clean ns */
	kB2LMaliMapRange      = 5,      /* in: client VA, bytes; out: GPU VA of that VA */
};

#define B2L_MALI_BUFFER_CODE    1u      /* executable by the GPU */
#define B2L_MALI_MAX_LOG        256
#define B2L_MALI_MAX_BUFFERS    8
#define B2L_MALI_MAX_SUBMIT     16

struct b2l_mali_submit {
	uint64_t tiler_va, fragment_va;
	uint32_t pass_buffer;           /* memory type of the pass, cleaned before the job */
	uint32_t pass_bytes;
	uint32_t target;                /* surface id written, 0 for none */
	uint32_t source_count;
	uint32_t sources[B2L_MALI_MAX_SUBMIT];  /* surface ids read */
};

/* status: 1 done; 0 timeout; otherwise the JS_STATUS exception code. */
#define B2L_MALI_STATUS_DONE    1u

/*
 * The buffer-object client: open the B2LMali service with type 1. It is what
 * a Mesa Panfrost driver needs from a kernel (docs/gpu-compositor.md) and it
 * opens only with boot argument b2l_gles=1 or b2l_metal=1 (docs/gpu-metal.md).
 * Any number of processes may open it; each has its own handles and its own GPU
 * address space. It and
 * the drawing client above exclude each other.
 *
 * A buffer object is wired, zeroed memory at a GPU address the kernel picks.
 * Map it with IOConnectMapMemory64(connection, handle, ...). An import is an
 * IOSurface mapped whole at such an address and held until its handle is
 * freed; importing a surface that is still imported returns the handle it
 * already has, and the first free ends it. Jobs are synchronous here as well:
 * a submit returns when its chain has finished, and its job number can be
 * asked about later.
 */
#define B2L_MALI_CLIENT_DRAW    0u
#define B2L_MALI_CLIENT_BO      1u
#define B2L_MALI_BO_ABI         1u

enum {
	kB2LMaliBoLog         = 0,      /* struct in: text, logged with a prefix */
	kB2LMaliBoInfo        = 1,      /* struct out: struct b2l_mali_bo_info */
	kB2LMaliBoCreate      = 2,      /* in: bytes, B2L_BO_* create flags; out: handle, GPU VA, backed bytes */
	kB2LMaliBoFree        = 3,      /* in: handle */
	kB2LMaliBoImport      = 4,      /* in: surface id; out: handle, GPU VA, bytes, 1 if newly mapped */
	kB2LMaliBoSetFlags    = 5,      /* in: handle, B2L_BO_TARGET or 0 */
	kB2LMaliBoSubmit      = 6,      /* struct in: struct b2l_mali_bo_submit, then the handles;
	                                 * out: status, job number, run ns, cache ns */
	kB2LMaliBoWait        = 7,      /* in: job number; out: status (see b2l_mali_bo.h) */
};

#define B2L_MALI_BO_MAX_HANDLES 4096u   /* live handles, and handles in one submit */
#define B2L_MALI_BO_FRAGMENT    1u      /* submit flag: fragment job (slot 0); otherwise slot 1 */

struct b2l_mali_bo_submit {
	uint64_t job;                   /* GPU address of the first job header */
	uint32_t flags;
	uint32_t handle_count;          /* uint32_t handles follow the structure */
};

/* The identification registers a userspace driver sizes itself by, as read
 * from the GPU, and this client's limits. */
struct b2l_mali_bo_info {
	uint32_t abi;
	uint32_t gpu_id;
	uint32_t l2_features, core_features, tiler_features, mem_features, mmu_features;
	uint32_t as_present, js_present;
	uint32_t thread_max_threads, thread_max_workgroup_size, thread_max_barrier_size;
	uint32_t thread_features, thread_tls_alloc;
	uint32_t texture_features[4];
	uint32_t js_features[16];
	uint32_t coherency_features, afbc_features;
	uint64_t shader_present, tiler_present, l2_present;
	uint64_t arena_base, arena_bytes;
	uint64_t memory_limit, heap_backed;
	uint32_t options;               /* b2l_gles_flags, for the library */
	uint32_t kernel;                /* B2L_MALI_BO_KERNEL_*; 0 from kernels before it existed */
};

/* Buffer objects are mapped uncached everywhere: what the CPU writes is in
 * memory once a barrier has passed, and the library has nothing to clean. */
#define B2L_MALI_BO_KERNEL_UNCACHED     (1u << 0)


#endif /* _B2L_MALI_UAPI_H */
