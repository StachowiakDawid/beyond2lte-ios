/* SPDX-License-Identifier: BSD-2-Clause
 * The libdrm that Mesa's Panfrost driver is built against in this project.
 *
 * b2l_drm.c implements the libdrm functions Panfrost calls (declared by
 * libdrm's own xf86drm.h) and the Panfrost ioctls behind drmIoctl(), on the
 * small interface below. On the phone the interface is the B2LMali
 * buffer-object client (b2l_drm_iokit.c); in host tests it is a stand-in
 * for that kernel code (b2l_drm_fake.c). See docs/gpu-compositor.md.
 */
#ifndef B2L_DRM_H
#define B2L_DRM_H

#include <stddef.h>
#include <stdint.h>
#include "b2l_mali_uapi.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Visible outside the library: what tests and the EAGL layer's users call. */
#define B2L_DRM_API __attribute__((visibility("default")))

/* Every call returns 0 or an errno value unless it says otherwise. */
struct b2l_drm_backend {
	void *ctx;
	int (*info)(void *ctx, struct b2l_mali_bo_info *info);
	int (*create)(void *ctx, uint64_t bytes, uint32_t flags, uint32_t *handle, uint64_t *va, uint64_t *backed);
	int (*destroy)(void *ctx, uint32_t handle);
	int (*import)(void *ctx, uint32_t surface, uint32_t *handle, uint64_t *va, uint64_t *bytes);
	int (*set_flags)(void *ctx, uint32_t handle, uint32_t flags);
	/* CPU mapping of a buffer object's backed bytes; NULL on failure. */
	void *(*map)(void *ctx, uint32_t handle, uint64_t bytes);
	void (*unmap)(void *ctx, uint32_t handle, void *address, uint64_t bytes);
	/* Run one job chain to completion. *status is b2l_mali_run_chain()'s. */
	int (*submit)(void *ctx, uint64_t job, uint32_t flags, const uint32_t *handles, uint32_t count,
	    uint32_t *status, uint64_t *number);
	/* Clean and invalidate the CPU caches for a range the GPU will read. */
	void (*flush)(void *ctx, void *address, uint64_t bytes);
	void (*log)(void *ctx, const char *text);
	void (*close)(void *ctx);
};

/* Make the one DRM device of this process. Returns its descriptor, a real
 * one (on /dev/null) so it can be passed around like any other, or -1. */
B2L_DRM_API int b2l_drm_open(const struct b2l_drm_backend *backend);
B2L_DRM_API void b2l_drm_close(int fd);
B2L_DRM_API int b2l_drm_is_device(int fd);

/* The B2LMali buffer-object client (phone only). */
int b2l_drm_open_iokit(void);

/* What the device reported when it was opened. */
B2L_DRM_API const struct b2l_mali_bo_info *b2l_drm_info(int fd);

/*
 * Buffer mappings. Mesa maps a buffer object with mmap() on the DRM
 * descriptor at the offset DRM_IOCTL_PANFROST_MMAP_BO returned; a small patch
 * sends those two calls here. Anything that is not ours goes to the real
 * mmap()/munmap().
 */
void *b2l_drm_mmap(void *address, size_t length, int prot, int flags, int fd, long long offset);
int b2l_drm_munmap(void *address, size_t length);

/*
 * IOSurfaces. A "prime descriptor" for a surface is an ordinary descriptor
 * this library remembers the surface id for; drmPrimeFDToHandle() on it
 * imports the surface. Close it with b2l_drm_surface_fd_close().
 */
B2L_DRM_API int b2l_drm_surface_fd(int fd, uint32_t surface);
B2L_DRM_API void b2l_drm_surface_fd_close(int prime_fd);
/* The size of the surface behind a prime descriptor, once imported; else 0. */
size_t b2l_drm_prime_size(int prime_fd);
/* The GPU renders into this surface: the CPU must not trust what it has
 * cached of it after a fragment job. The surface must be imported. */
B2L_DRM_API int b2l_drm_surface_set_target(int fd, uint32_t surface, int target);

/* Counters, for logs and tests. */
struct b2l_drm_stats {
	uint64_t submits, failed, flushed_bytes, flush_ns, submit_ns;
	uint64_t flush_skipped;                 /* jobs marked B2L_JD_REQ_CLEANED */
	uint64_t flushed_large, flushed_exec;   /* of flushed_bytes: buffers of 1 MiB and more; shader code */
	uint32_t buffers, mapped, imports, syncobjs;
	uint64_t buffer_bytes, mapped_bytes;
};
B2L_DRM_API void b2l_drm_get_stats(int fd, struct b2l_drm_stats *stats);

/* In drm_panfrost_submit.requirements: the job before this one, of the same
 * batch, named the same buffers and the CPU has written none of them since
 * (userspace/metal/mesa/patches/104). Nothing is cleaned for it. */
#define B2L_JD_REQ_CLEANED (1u << 31)

/* 0: clean every mapped buffer a job names before the job (default).
 * 1: clean nothing (host tests; on the GPU this shows stale data). */
B2L_DRM_API void b2l_drm_set_flush_mode(int fd, int mode);

/* Formatted line to the backend's log. */
B2L_DRM_API void b2l_drm_logf(const char *format, ...) __attribute__((format(printf, 1, 2)));

#ifdef __cplusplus
}
#endif

#endif /* B2L_DRM_H */
