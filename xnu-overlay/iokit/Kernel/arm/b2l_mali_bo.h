/* SPDX-License-Identifier: BSD-2-Clause
 * Buffer-object bookkeeping for the second B2LMali client, the one a Mesa
 * Panfrost driver talks to (docs/gpu-compositor.md). Free of kernel types:
 * B2LMali.cpp, the host test (tests/test_mali_bo.py) and the host stand-in
 * for the kernel used by the userspace tests all build this file.
 *
 * It owns three things and no memory of its own:
 *   - the GPU address arena: one bit per 4 KiB page, first fit;
 *   - the handle table: what each handle is, where it sits, how much of it
 *     is backed;
 *   - job sequence numbers and the results of the most recent jobs, which is
 *     all a fence needs while jobs run to completion inside the submit call.
 * The caller supplies the storage, allocates and maps the pages, and runs
 * the jobs.
 *
 * Several clients (processes) can share one space: each buffer records the
 * client that made it, and the *_owned calls see only that client's
 * buffers, so a process can neither name nor run another's. The calls
 * without an owner are owner 0, the one client of the GLES compositor.
 */
#ifndef _B2L_MALI_BO_H
#define _B2L_MALI_BO_H

#include <stdint.h>
#include <stddef.h>

#define B2L_BO_PAGE             4096u
#define B2L_BO_PAGE_SHIFT       12

/* Flags a client may pass when creating a buffer object. */
#define B2L_BO_EXEC             (1u << 0)   /* the GPU may execute it (shader code) */
#define B2L_BO_HEAP             (1u << 1)   /* tiler heap: address range reserved in full,
                                             * pages backed up to the heap limit only */
#define B2L_BO_CREATE_FLAGS     (B2L_BO_EXEC | B2L_BO_HEAP)
/* Set by the bookkeeping or by kB2LMaliBoSetFlags. */
#define B2L_BO_IMPORT           (1u << 8)   /* an IOSurface, not memory of ours */
#define B2L_BO_TARGET           (1u << 9)   /* the GPU writes it: drop CPU cache lines after fragment jobs */
#define B2L_BO_SETTABLE_FLAGS   B2L_BO_TARGET

enum {
	B2L_BO_OK = 0,
	B2L_BO_E_ARGUMENT,      /* zero size, unknown flag, bad handle */
	B2L_BO_E_HANDLES,       /* the handle table is full */
	B2L_BO_E_ADDRESS,       /* no run of free pages that long */
	B2L_BO_E_MEMORY,        /* over the limit on memory of our own */
	B2L_BO_E_JOB,           /* the job chain is not inside a buffer the submit names */
};

struct b2l_bo {
	uint64_t va;            /* 0: the slot is free */
	uint32_t pages;         /* address range, in pages */
	uint32_t backed;        /* pages with memory behind them, from the start */
	uint32_t flags;
	uint32_t seed;          /* imports: surface seed when last cleaned */
	uint32_t cleaned;       /* imports: cleaned at least once */
	uint32_t surface;       /* imports: surface id when imported, for logs */
	uint64_t last_job;      /* sequence number of the last job that named it */
	void *object;           /* the caller's: memory descriptor or surface */
	uint32_t owner;         /* the client that made it (0: the only one) */
};

#define B2L_BO_RESULTS          64u

struct b2l_bo_space {
	uint64_t base;
	uint32_t pages;         /* arena size */
	uint32_t hint;          /* where the next search for a small one starts */
	uint64_t *bitmap;       /* pages / 64 words, set = taken */
	struct b2l_bo *table;   /* capacity entries; handle = index + 1 */
	uint32_t capacity, live;
	uint64_t own_bytes;     /* backed, not imported */
	uint64_t own_limit;
	uint64_t import_bytes;
	uint32_t heap_pages;    /* most pages a heap object is backed with */
	uint64_t next_job;      /* sequence number the next job gets; starts at 1 */
	struct {
		uint64_t job;
		uint32_t status;
	} results[B2L_BO_RESULTS];
};

#define B2L_BO_BITMAP_WORDS(bytes)      ((size_t)(((bytes) >> B2L_BO_PAGE_SHIFT) + 63) / 64)

static inline int
b2l_bo_space_init(struct b2l_bo_space *s, uint64_t base, uint64_t bytes, uint64_t *bitmap,
    struct b2l_bo *table, uint32_t capacity, uint64_t own_limit, uint64_t heap_bytes)
{
	size_t i;

	if ((base | bytes) & (B2L_BO_PAGE - 1) || !bytes || bytes >> 44 || base + bytes < base ||
	    !capacity || !bitmap || !table) {
		return 0;
	}
	s->base = base;
	s->pages = (uint32_t)(bytes >> B2L_BO_PAGE_SHIFT);
	s->hint = 0;
	s->bitmap = bitmap;
	s->table = table;
	s->capacity = capacity;
	s->live = 0;
	s->own_bytes = s->import_bytes = 0;
	s->own_limit = own_limit;
	s->heap_pages = (uint32_t)(heap_bytes >> B2L_BO_PAGE_SHIFT);
	s->next_job = 1;
	for (i = 0; i < B2L_BO_BITMAP_WORDS(bytes); i++) {
		bitmap[i] = 0;
	}
	/* Pages past the end of the arena in the last word are never free. */
	for (i = s->pages; i & 63; i++) {
		bitmap[i / 64] |= 1ull << (i & 63);
	}
	for (i = 0; i < capacity; i++) {
		table[i].va = 0;
		table[i].object = NULL;
	}
	for (i = 0; i < B2L_BO_RESULTS; i++) {
		s->results[i].job = 0;
		s->results[i].status = 0;
	}
	return 1;
}

static inline int
b2l_bo_page_taken(const struct b2l_bo_space *s, uint32_t page)
{
	return (int)((s->bitmap[page / 64] >> (page & 63)) & 1);
}

static inline void
b2l_bo_mark(struct b2l_bo_space *s, uint32_t first, uint32_t count, int taken)
{
	uint32_t page;

	for (page = first; page < first + count; page++) {
		if (taken) {
			s->bitmap[page / 64] |= 1ull << (page & 63);
		} else {
			s->bitmap[page / 64] &= ~(1ull << (page & 63));
		}
	}
}

/* First run of `count` free pages at or after `from`, below `limit`; or limit. */
static inline uint32_t
b2l_bo_find_run(const struct b2l_bo_space *s, uint32_t from, uint32_t limit, uint32_t count)
{
	uint32_t page = from, run = 0;

	while (page < limit) {
		if ((page & 63) == 0 && s->bitmap[page / 64] == ~0ull) {
			run = 0;
			page += 64;
			continue;
		}
		if (b2l_bo_page_taken(s, page)) {
			run = 0;
		} else if (++run == count) {
			return page + 1 - count;
		}
		page++;
	}
	return limit;
}

/* The last run of `count` free pages in the arena, or s->pages. */
static inline uint32_t
b2l_bo_find_run_down(const struct b2l_bo_space *s, uint32_t count)
{
	uint32_t page = s->pages, run = 0;

	while (page > 0) {
		if ((page & 63) == 0) {
			const uint64_t word = s->bitmap[page / 64 - 1];

			if (word == ~0ull || (word == 0 && run + 64 < count)) {
				run = word ? 0 : run + 64;
				page -= 64;
				continue;
			}
		}
		page--;
		if (b2l_bo_page_taken(s, page)) {
			run = 0;
		} else if (++run == count) {
			return page;
		}
	}
	return s->pages;
}

/*
 * A page range for `count` pages, or -1. Small buffers stay in the first quarter
 * of the arena, where the search goes on from the last one, so an address just
 * freed is not the first one handed out again; large ones go as high as they fit.
 * With one moving search for all, backboardd's 800 small buffers lay spread over
 * the whole arena and left no 27 MiB in one piece with two thirds of it free
 * (boot 100).
 */
#define B2L_BO_LARGE_PAGES      256u    /* 1 MiB */

static inline int64_t
b2l_bo_take_pages(struct b2l_bo_space *s, uint32_t count)
{
	const uint32_t low = s->pages / 4;
	uint32_t first;

	if (!count || count > s->pages) {
		return -1;
	}
	if (count >= B2L_BO_LARGE_PAGES) {
		first = b2l_bo_find_run_down(s, count);
		if (first == s->pages) {
			return -1;
		}
		b2l_bo_mark(s, first, count, 1);
		return (int64_t)first;
	}
	first = b2l_bo_find_run(s, s->hint, low, count);
	if (first == low) {
		first = b2l_bo_find_run(s, 0, low, count);
		if (first == low) {
			first = b2l_bo_find_run(s, 0, s->pages, count);
			if (first == s->pages) {
				return -1;
			}
		}
	}
	b2l_bo_mark(s, first, count, 1);
	s->hint = first + count < low ? first + count : 0;
	return (int64_t)first;
}

static inline struct b2l_bo *
b2l_bo_lookup(struct b2l_bo_space *s, uint32_t handle)
{
	if (!handle || handle > s->capacity || !s->table[handle - 1].va) {
		return NULL;
	}
	return &s->table[handle - 1];
}

/*
 * Reserve a handle and an address range. `import` is nonzero for an IOSurface,
 * whose bytes count against nothing but the arena. On success *handle and the
 * returned entry describe it: backed tells the caller how many pages to back
 * and map. The caller undoes it with b2l_bo_release() if that fails.
 */
static inline int
b2l_bo_reserve(struct b2l_bo_space *s, uint64_t bytes, uint32_t flags, int import,
    uint32_t *handle, struct b2l_bo **out)
{
	uint64_t rounded = (bytes + B2L_BO_PAGE - 1) & ~(uint64_t)(B2L_BO_PAGE - 1);
	uint32_t pages, backed, slot;
	int64_t first;

	if (!bytes || rounded < bytes || (rounded >> B2L_BO_PAGE_SHIFT) > s->pages ||
	    (flags & ~B2L_BO_CREATE_FLAGS) || (import && flags)) {
		return B2L_BO_E_ARGUMENT;
	}
	pages = (uint32_t)(rounded >> B2L_BO_PAGE_SHIFT);
	backed = pages;
	if ((flags & B2L_BO_HEAP) && s->heap_pages && backed > s->heap_pages) {
		backed = s->heap_pages;
	}
	if (!import && s->own_bytes + ((uint64_t)backed << B2L_BO_PAGE_SHIFT) > s->own_limit) {
		return B2L_BO_E_MEMORY;
	}
	for (slot = 0; slot < s->capacity && s->table[slot].va; slot++) {
	}
	if (slot == s->capacity) {
		return B2L_BO_E_HANDLES;
	}
	first = b2l_bo_take_pages(s, pages);
	if (first < 0) {
		return B2L_BO_E_ADDRESS;
	}
	s->table[slot].va = s->base + ((uint64_t)first << B2L_BO_PAGE_SHIFT);
	s->table[slot].pages = pages;
	s->table[slot].backed = backed;
	s->table[slot].flags = flags | (import ? B2L_BO_IMPORT : 0);
	s->table[slot].seed = s->table[slot].cleaned = s->table[slot].surface = 0;
	s->table[slot].last_job = 0;
	s->table[slot].object = NULL;
	s->table[slot].owner = 0;
	if (import) {
		s->import_bytes += rounded;
	} else {
		s->own_bytes += (uint64_t)backed << B2L_BO_PAGE_SHIFT;
	}
	s->live++;
	*handle = slot + 1;
	*out = &s->table[slot];
	return B2L_BO_OK;
}

/* A live buffer of this client's, or NULL. */
static inline struct b2l_bo *
b2l_bo_lookup_owned(struct b2l_bo_space *s, uint32_t handle, uint32_t owner)
{
	struct b2l_bo *bo = b2l_bo_lookup(s, handle);

	return bo != NULL && bo->owner == owner ? bo : NULL;
}

/* b2l_bo_reserve() for a client of a shared space. */
static inline int
b2l_bo_reserve_owned(struct b2l_bo_space *s, uint64_t bytes, uint32_t flags, int import, uint32_t owner,
    uint32_t *handle, struct b2l_bo **out)
{
	int error = b2l_bo_reserve(s, bytes, flags, import, handle, out);

	if (error == B2L_BO_OK) {
		(*out)->owner = owner;
	}
	return error;
}

/* The next live handle of this client's after `after` (0 to start), or 0:
 * what a closing client still holds. */
static inline uint32_t
b2l_bo_next_owned(const struct b2l_bo_space *s, uint32_t owner, uint32_t after)
{
	uint32_t slot;

	for (slot = after; slot < s->capacity; slot++) {
		if (s->table[slot].va && s->table[slot].owner == owner) {
			return slot + 1;
		}
	}
	return 0;
}

/* Give the handle and its address range back. The caller has unmapped it. */
static inline int
b2l_bo_release(struct b2l_bo_space *s, uint32_t handle)
{
	struct b2l_bo *bo = b2l_bo_lookup(s, handle);

	if (bo == NULL) {
		return B2L_BO_E_ARGUMENT;
	}
	b2l_bo_mark(s, (uint32_t)((bo->va - s->base) >> B2L_BO_PAGE_SHIFT), bo->pages, 0);
	if (bo->flags & B2L_BO_IMPORT) {
		s->import_bytes -= (uint64_t)bo->pages << B2L_BO_PAGE_SHIFT;
	} else {
		s->own_bytes -= (uint64_t)bo->backed << B2L_BO_PAGE_SHIFT;
	}
	bo->va = 0;
	bo->object = NULL;
	s->live--;
	return B2L_BO_OK;
}

/* The handle of the live import whose object is this one, or 0. A buffer
 * imported twice keeps its one handle, as a DRM file gives one handle per
 * imported buffer; the first free ends it. */
static inline uint32_t
b2l_bo_find_import_owned(const struct b2l_bo_space *s, const void *object, uint32_t owner)
{
	uint32_t slot;

	for (slot = 0; slot < s->capacity; slot++) {
		if (s->table[slot].va && (s->table[slot].flags & B2L_BO_IMPORT) &&
		    s->table[slot].object == object && s->table[slot].owner == owner) {
			return slot + 1;
		}
	}
	return 0;
}

/* Each client has its own handle for a surface it imports. */
static inline uint32_t
b2l_bo_find_import(const struct b2l_bo_space *s, const void *object)
{
	return b2l_bo_find_import_owned(s, object, 0);
}

/*
 * A submit is acceptable when every handle is live, and the first job header
 * (64-byte aligned, as the hardware requires) lies in backed pages of one of
 * the buffers named. Anything else would fault on the GPU at best.
 */
static inline int
b2l_bo_check_submit_owned(struct b2l_bo_space *s, uint64_t job, const uint32_t *handles, uint32_t count,
    uint32_t owner)
{
	int inside = 0;
	uint32_t i;

	if (!job || (job & 63)) {
		return B2L_BO_E_JOB;
	}
	for (i = 0; i < count; i++) {
		const struct b2l_bo *bo = b2l_bo_lookup_owned(s, handles[i], owner);

		if (bo == NULL) {
			return B2L_BO_E_ARGUMENT;
		}
		if (job >= bo->va && job - bo->va + 64 <= ((uint64_t)bo->backed << B2L_BO_PAGE_SHIFT)) {
			inside = 1;
		}
	}
	return inside ? B2L_BO_OK : B2L_BO_E_JOB;
}

static inline int
b2l_bo_check_submit(struct b2l_bo_space *s, uint64_t job, const uint32_t *handles, uint32_t count)
{
	return b2l_bo_check_submit_owned(s, job, handles, count, 0);
}

/* Sequence number for a job about to run; every buffer it names remembers it. */
static inline uint64_t
b2l_bo_job_begin(struct b2l_bo_space *s, const uint32_t *handles, uint32_t count)
{
	uint64_t job = s->next_job++;
	uint32_t i;

	for (i = 0; i < count; i++) {
		struct b2l_bo *bo = b2l_bo_lookup(s, handles[i]);

		if (bo != NULL) {
			bo->last_job = job;
		}
	}
	s->results[job % B2L_BO_RESULTS].job = 0;       /* running */
	return job;
}

static inline void
b2l_bo_job_end(struct b2l_bo_space *s, uint64_t job, uint32_t status)
{
	s->results[job % B2L_BO_RESULTS].job = job;
	s->results[job % B2L_BO_RESULTS].status = status;
}

#define B2L_BO_JOB_PENDING      0xffffffffu     /* submitted, not finished */
#define B2L_BO_JOB_UNKNOWN      0xfffffffeu     /* never submitted */
#define B2L_BO_JOB_FORGOTTEN    0xfffffffdu     /* finished too long ago to know how */

/* How a job ended: its status as b2l_mali_run_job() reports it (1 is done,
 * 0 a timeout, anything else the exception code), or one of the above. */
static inline uint32_t
b2l_bo_job_status(const struct b2l_bo_space *s, uint64_t job)
{
	if (!job || job >= s->next_job) {
		return B2L_BO_JOB_UNKNOWN;
	}
	if (s->results[job % B2L_BO_RESULTS].job == job) {
		return s->results[job % B2L_BO_RESULTS].status;
	}
	return s->next_job - job > B2L_BO_RESULTS ? B2L_BO_JOB_FORGOTTEN : B2L_BO_JOB_PENDING;
}

#endif /* _B2L_MALI_BO_H */
