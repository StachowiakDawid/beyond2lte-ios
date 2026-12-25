/* SPDX-License-Identifier: BSD-2-Clause
 * See b2l_drm_fake.h.
 */
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "b2l_drm_fake.h"
#include "b2l_mali_bo.h"

/* As B2LMali.cpp. */
#define ARENA_VA        0x44000000ull
#define ARENA_END       0xfe000000ull
#define OWN_LIMIT       (1280ull << 20)
#define HEAP_BACKED     (32ull << 20)
#define GPU_ID          0x72110000u     /* Mali-G76, as B2L_MALI_GPU_ID */
#define MAX_SURFACES    32

static struct {
	struct b2l_bo_space space;
	uint64_t bitmap[B2L_BO_BITMAP_WORDS(ARENA_END - ARENA_VA)];
	struct b2l_bo table[B2L_MALI_BO_MAX_HANDLES];
	struct { uint32_t id; uint64_t bytes; void *memory; } surfaces[MAX_SURFACES];
	struct b2l_drm_fake_counts counts;
	uint32_t (*on_job)(const struct b2l_drm_fake_job *, const uint32_t *);
	int fail_creates, fail_error;
} fake;

static int
to_errno(int error)
{
	switch (error) {
	case B2L_BO_OK:         return 0;
	case B2L_BO_E_HANDLES:  return ENFILE;
	case B2L_BO_E_ADDRESS:  return ENOSPC;
	case B2L_BO_E_MEMORY:   return ENOMEM;
	default:                return EINVAL;
	}
}

static uint32_t kernel_flags;

void
b2l_drm_fake_set_kernel(uint32_t flags)
{
	kernel_flags = flags;
}

static int
fake_info(void *ctx, struct b2l_mali_bo_info *info)
{
	(void)ctx;
	memset(info, 0, sizeof(*info));
	info->abi = B2L_MALI_BO_ABI;
	info->gpu_id = GPU_ID;
	/* The registers this phone's kernel log shows (docs/build-0124.md). The
	 * thread registers have not been read on the phone yet; zero makes
	 * Panfrost use its defaults for the architecture. Texture features say
	 * every compressed format is there, as Mesa's own no-op kernel does. */
	info->l2_features = 0x07120206;
	info->tiler_features = 0x809;
	info->mem_features = 0x301;
	info->mmu_features = 0x2830;
	info->as_present = 0xff;
	info->js_present = 0x7;
	info->shader_present = 0x770077;
	info->tiler_present = 1;
	info->l2_present = 1;
	for (unsigned i = 0; i < 4; i++) {
		info->texture_features[i] = ~0u;
	}
	if (getenv("B2L_DRM_FAKE_OPTIONS") != NULL) {
		info->options = (uint32_t)strtoul(getenv("B2L_DRM_FAKE_OPTIONS"), NULL, 0);    /* b2l_gles_flags */
	}
	info->arena_base = ARENA_VA;
	info->arena_bytes = ARENA_END - ARENA_VA;
	info->memory_limit = OWN_LIMIT;
	info->heap_backed = HEAP_BACKED;
	info->kernel = kernel_flags;
	return 0;
}

static int
fake_create(void *ctx, uint64_t bytes, uint32_t flags, uint32_t *handle, uint64_t *va, uint64_t *backed)
{
	struct b2l_bo *bo = NULL;
	void *memory = NULL;

	(void)ctx;
	if (fake.fail_creates > 0) {
		fake.fail_creates--;
		return fake.fail_error;
	}
	/* For tests that reach this only through a driver: so many creates more, then no memory. */
	const char *left = getenv("B2L_DRM_FAKE_CREATES");
	if (left != NULL) {
		int count = atoi(left);
		char text[16];

		if (count <= 0) {
			return ENOMEM;
		}
		snprintf(text, sizeof(text), "%d", count - 1);
		setenv("B2L_DRM_FAKE_CREATES", text, 1);
	}
	int error = b2l_bo_reserve(&fake.space, bytes, flags, 0, handle, &bo);
	if (error) {
		return to_errno(error);
	}
	size_t size = (size_t)bo->backed << B2L_BO_PAGE_SHIFT;
	if (posix_memalign(&memory, 16384, size) != 0) {
		b2l_bo_release(&fake.space, *handle);
		return ENOMEM;
	}
	memset(memory, 0, size);
	bo->object = memory;
	*va = bo->va;
	*backed = size;
	return 0;
}

static int
fake_destroy(void *ctx, uint32_t handle)
{
	struct b2l_bo *bo = b2l_bo_lookup(&fake.space, handle);

	(void)ctx;
	if (bo == NULL) {
		return EINVAL;
	}
	if (!(bo->flags & B2L_BO_IMPORT)) {
		free(bo->object);
	}
	return to_errno(b2l_bo_release(&fake.space, handle));
}

static int
fake_import(void *ctx, uint32_t surface, uint32_t *handle, uint64_t *va, uint64_t *bytes)
{
	struct b2l_bo *bo = NULL;

	(void)ctx;
	for (unsigned i = 0; i < MAX_SURFACES; i++) {
		if (fake.surfaces[i].id != surface || surface == 0) {
			continue;
		}
		*handle = b2l_bo_find_import(&fake.space, fake.surfaces[i].memory);
		if (*handle == 0) {
			int error = b2l_bo_reserve(&fake.space, fake.surfaces[i].bytes, 0, 1, handle, &bo);
			if (error) {
				return to_errno(error);
			}
			bo->object = fake.surfaces[i].memory;
			bo->surface = surface;
		} else {
			bo = b2l_bo_lookup(&fake.space, *handle);
		}
		*va = bo->va;
		*bytes = (uint64_t)bo->pages << B2L_BO_PAGE_SHIFT;
		return 0;
	}
	return ENOENT;
}

static int
fake_set_flags(void *ctx, uint32_t handle, uint32_t flags)
{
	struct b2l_bo *bo = b2l_bo_lookup(&fake.space, handle);

	(void)ctx;
	if (bo == NULL || (flags & ~B2L_BO_SETTABLE_FLAGS)) {
		return EINVAL;
	}
	bo->flags = (bo->flags & ~B2L_BO_SETTABLE_FLAGS) | flags;
	return 0;
}

static void *
fake_map(void *ctx, uint32_t handle, uint64_t bytes)
{
	struct b2l_bo *bo = b2l_bo_lookup(&fake.space, handle);

	(void)ctx;
	if (bo == NULL || (bo->flags & B2L_BO_IMPORT) || bytes != (uint64_t)bo->backed << B2L_BO_PAGE_SHIFT) {
		return NULL;
	}
	fake.counts.maps++;
	return bo->object;
}

static void
fake_unmap(void *ctx, uint32_t handle, void *address, uint64_t bytes)
{
	struct b2l_bo *bo = b2l_bo_lookup(&fake.space, handle);

	(void)ctx; (void)bytes;
	if (bo == NULL || bo->object != address || fake.counts.maps == 0) {
		fprintf(stderr, "b2l-drm-fake: unmap of something not mapped\n");
		abort();
	}
	fake.counts.maps--;
}

/* B2L_DRM_FAKE_CHECK: what the GPU answers with DATA_INVALID and no job of ours
 * may contain, a sampler descriptor without its type among those the shader is
 * said to have. The layouts are v7.xml's Job Header, Draw and Renderer State. */
static void
check_samplers(uint64_t job)
{
	for (unsigned jobs = 0; job != 0 && jobs < 65536; jobs++) {
		const uint32_t *head = b2l_drm_fake_address(job);

		if (head == NULL) {
			fprintf(stderr, "FAKE: job at %#llx is in no buffer\n", (unsigned long long)job);
			return;
		}
		const unsigned type = head[4] >> 1 & 0x7f;
		const uint32_t *draw = type == 7 ? head + 32 : type == 4 || type == 5 ? head + 16 : NULL;  /* tiler; compute, vertex */
		if (draw != NULL) {
			const uint64_t samplers = draw[10] | (uint64_t)draw[11] << 32, state = draw[14] | (uint64_t)draw[15] << 32;
			const uint32_t *renderer = b2l_drm_fake_address(state & ~63ull);
			const unsigned count = renderer != NULL ? renderer[2] & 0xffff : 0;

			for (unsigned i = 0; i < count; i++) {
				const uint32_t *sampler = b2l_drm_fake_address(samplers + i * 32);

				if (sampler == NULL || (sampler[0] & 0xf) != 1) {
					fprintf(stderr, "FAKE: job type %u: sampler %u of %u is empty\n", type, i, count);
				}
			}
			fake.counts.samplers += count;
		}
		job = head[6] | (uint64_t)head[7] << 32;
	}
}

static int
fake_submit(void *ctx, uint64_t job, uint32_t flags, const uint32_t *handles, uint32_t count,
    uint32_t *status, uint64_t *number)
{
	(void)ctx;
	if ((flags & ~B2L_MALI_BO_FRAGMENT) || b2l_bo_check_submit(&fake.space, job, handles, count) != B2L_BO_OK) {
		fake.counts.refused++;
		return EINVAL;
	}
	struct b2l_drm_fake_job record = { job, b2l_bo_job_begin(&fake.space, handles, count), flags, count };
	if (getenv("B2L_DRM_FAKE_CHECK") != NULL && !(flags & B2L_MALI_BO_FRAGMENT)) {
		check_samplers(job);
		fprintf(stderr, "FAKE: job done, %llu samplers seen\n", (unsigned long long)fake.counts.samplers);
	}
	*status = fake.on_job != NULL ? fake.on_job(&record, handles) : B2L_MALI_STATUS_DONE;
	b2l_bo_job_end(&fake.space, record.number, *status);
	*number = record.number;
	fake.counts.jobs++;
	fake.counts.fragment_jobs += (flags & B2L_MALI_BO_FRAGMENT) != 0;
	return 0;
}

static void
fake_flush(void *ctx, void *address, uint64_t bytes)
{
	(void)ctx;
	/* Touch both ends: a range that is not mapped fails here, under ASan. */
	volatile unsigned char first = *(unsigned char *)address, last = ((unsigned char *)address)[bytes - 1];
	(void)first; (void)last;
	fake.counts.flush_calls++;
	fake.counts.flush_bytes += bytes;
}

static void
fake_log(void *ctx, const char *text)
{
	(void)ctx;
	fake.counts.log_lines++;
	snprintf(fake.counts.last_log, sizeof(fake.counts.last_log), "%s", text);
	if (getenv("B2L_DRM_FAKE_LOG") != NULL) {
		fprintf(stderr, "B2L GLES: %s\n", text);
	}
}

static void
fake_close(void *ctx)
{
	(void)ctx;
	for (uint32_t handle = 1; handle <= B2L_MALI_BO_MAX_HANDLES; handle++) {
		struct b2l_bo *bo = b2l_bo_lookup(&fake.space, handle);

		if (bo != NULL && !(bo->flags & B2L_BO_IMPORT)) {
			free(bo->object);
		}
	}
	for (unsigned i = 0; i < MAX_SURFACES; i++) {
		free(fake.surfaces[i].memory);
	}
	memset(&fake, 0, sizeof(fake));
}

int
b2l_drm_fake_open(void)
{
	static const struct b2l_drm_backend backend = {
		NULL, fake_info, fake_create, fake_destroy, fake_import, fake_set_flags, fake_map, fake_unmap,
		fake_submit, fake_flush, fake_log, fake_close,
	};

	if (!b2l_bo_space_init(&fake.space, ARENA_VA, ARENA_END - ARENA_VA, fake.bitmap, fake.table,
	    B2L_MALI_BO_MAX_HANDLES, OWN_LIMIT, HEAP_BACKED)) {
		return -1;
	}
	return b2l_drm_open(&backend);
}

int
b2l_drm_fake_add_surface(uint32_t id, uint64_t bytes)
{
	for (unsigned i = 0; i < MAX_SURFACES; i++) {
		if (fake.surfaces[i].id == 0) {
			size_t size = (size_t)((bytes + 4095) & ~4095ull);

			if (posix_memalign(&fake.surfaces[i].memory, 16384, size) != 0) {
				return ENOMEM;
			}
			memset(fake.surfaces[i].memory, 0, size);
			fake.surfaces[i].id = id;
			fake.surfaces[i].bytes = size;
			return 0;
		}
	}
	return ENFILE;
}

void *
b2l_drm_fake_surface_memory(uint32_t id)
{
	for (unsigned i = 0; i < MAX_SURFACES; i++) {
		if (fake.surfaces[i].id == id && id != 0) {
			return fake.surfaces[i].memory;
		}
	}
	return NULL;
}

void *
b2l_drm_fake_address(uint64_t va)
{
	for (uint32_t handle = 1; handle <= B2L_MALI_BO_MAX_HANDLES; handle++) {
		struct b2l_bo *bo = b2l_bo_lookup(&fake.space, handle);

		if (bo != NULL && va >= bo->va && va - bo->va < ((uint64_t)bo->backed << B2L_BO_PAGE_SHIFT)) {
			return (unsigned char *)bo->object + (va - bo->va);
		}
	}
	return NULL;
}

uint32_t
b2l_drm_fake_flags(uint32_t handle)
{
	const struct b2l_bo *bo = b2l_bo_lookup(&fake.space, handle);

	return bo != NULL ? bo->flags : ~0u;
}

void
b2l_drm_fake_get_counts(struct b2l_drm_fake_counts *counts)
{
	fake.counts.live = fake.space.live;
	fake.counts.own_bytes = fake.space.own_bytes;
	fake.counts.import_bytes = fake.space.import_bytes;
	*counts = fake.counts;
}

void
b2l_drm_fake_on_job(uint32_t (*callback)(const struct b2l_drm_fake_job *, const uint32_t *))
{
	fake.on_job = callback;
}

void
b2l_drm_fake_fail_creates(int count, int error)
{
	fake.fail_creates = count;
	fake.fail_error = error;
}
