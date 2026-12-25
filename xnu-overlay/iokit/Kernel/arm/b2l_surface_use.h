/* SPDX-License-Identifier: BSD-2-Clause
 * IOSurface use counts. IOSurfaceIsInUse() reads two words at +0x18 of the
 * surface's shared page, one per category, and asks the kernel nothing. The
 * library counts inside a process and traps only when its count leaves or
 * reaches zero, so each word is the number of processes using the surface.
 * (IOSurface.framework 23G90, IOSurfaceClient{IsInUse,IncrementUseCountForCategory}.)
 *
 * Two threads can bring their "last" and "first" traps in the wrong order. A
 * process's count may therefore pass through -1; dropping that decrement would
 * leave the surface in use for ever.
 */
#ifndef _B2L_SURFACE_USE_H
#define _B2L_SURFACE_USE_H

#include <stdint.h>
#include <stdbool.h>

#define B2L_SURFACE_USE_CATEGORIES 2

struct b2l_surface_use {
	int32_t count[B2L_SURFACE_USE_CATEGORIES];      /* one process's; the caller locks it */
};

static inline bool
b2l_surface_use_change(struct b2l_surface_use *use, volatile int32_t *page, uint64_t category, int32_t by)
{
	if (category >= B2L_SURFACE_USE_CATEGORIES) {
		return false;
	}
	use->count[category] += by;
	__atomic_fetch_add(&page[category], by, __ATOMIC_RELEASE);
	return true;
}

/* The process let the surface go, or died: what it counted goes with it. */
static inline void
b2l_surface_use_drop(struct b2l_surface_use *use, volatile int32_t *page)
{
	for (unsigned c = 0; c < B2L_SURFACE_USE_CATEGORIES; c++) {
		__atomic_fetch_sub(&page[c], use->count[c], __ATOMIC_RELEASE);
		use->count[c] = 0;
	}
}

#endif /* _B2L_SURFACE_USE_H */
