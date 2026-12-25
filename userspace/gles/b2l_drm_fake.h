/* SPDX-License-Identifier: BSD-2-Clause
 * Host stand-in for the B2LMali buffer-object client: the same bookkeeping
 * (b2l_mali_bo.h, the same arena and limits as B2LMali.cpp), memory from the
 * heap, and jobs that are checked and recorded instead of run. For tests on
 * the build machine only; never part of the library for the phone.
 */
#ifndef B2L_DRM_FAKE_H
#define B2L_DRM_FAKE_H

#include <stdint.h>
#include "b2l_drm.h"

struct b2l_drm_fake_job {
	uint64_t job, number;
	uint32_t flags, handle_count;
};

struct b2l_drm_fake_counts {
	uint64_t jobs, fragment_jobs, refused, flush_calls, flush_bytes;
	uint32_t live, maps;
	uint64_t own_bytes, import_bytes;
	uint32_t log_lines;
	char last_log[B2L_MALI_MAX_LOG];
	uint64_t samplers;              /* checked, with B2L_DRM_FAKE_CHECK set */
};

/* A device on the stand-in, as b2l_drm_open_iokit() is on the phone. */
B2L_DRM_API int b2l_drm_fake_open(void);
/* Pretend surface `id` exists with this much memory (zeroed). */
B2L_DRM_API int b2l_drm_fake_add_surface(uint32_t id, uint64_t bytes);
B2L_DRM_API void *b2l_drm_fake_surface_memory(uint32_t id);
/* CPU address for a GPU address inside a live buffer, or NULL. */
B2L_DRM_API void *b2l_drm_fake_address(uint64_t va);
B2L_DRM_API void b2l_drm_fake_get_counts(struct b2l_drm_fake_counts *counts);
/* The B2L_BO_* flags of a live handle, or ~0. */
B2L_DRM_API uint32_t b2l_drm_fake_flags(uint32_t handle);
/* Called for each accepted job before it is recorded; its return value is
 * the job status (1 is done). NULL: every job is done. */
B2L_DRM_API void b2l_drm_fake_on_job(uint32_t (*callback)(const struct b2l_drm_fake_job *job, const uint32_t *handles));
/* What the next device says its kernel does (B2L_MALI_BO_KERNEL_*). */
B2L_DRM_API void b2l_drm_fake_set_kernel(uint32_t flags);
/* The next `count` creates fail with this errno. */
B2L_DRM_API void b2l_drm_fake_fail_creates(int count, int error);

#endif /* B2L_DRM_FAKE_H */
