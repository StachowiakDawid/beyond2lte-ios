/* SPDX-License-Identifier: BSD-2-Clause
 * Who wants to hear from the surface driver, one list per client. Two kinds:
 * IOSurfaceNotifierCreate (calls 17 and 18; RenderBox's surface pool), told
 * when a surface it holds is no longer in use anywhere, and listeners of
 * shared events (calls 40 and 41; MTLSharedEventListener), which are only
 * kept: this kernel has no shared events, so nothing ever falls due. Refusing
 * them made -[MTLSharedEventListener init] answer nil in every process.
 *
 * The library names an entry by its own object, the third word of the async
 * reference. The caller locks the list and owns the nodes' memory; a node
 * holds the send right in ref[0] until it is taken out.
 */
#ifndef _B2L_SURFACE_NOTIFY_H
#define _B2L_SURFACE_NOTIFY_H

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

#define B2L_SURFACE_ASYNC_WORDS 8       /* OSAsyncReference64 */
#define B2L_SURFACE_ASYNC_MAX   256     /* for one client */

enum { kB2LSurfaceNotifyUnused = 1, kB2LSurfaceNotifyEvent = 2 };

struct b2l_surface_async {
	struct b2l_surface_async *next;
	uint64_t ref[B2L_SURFACE_ASYNC_WORDS];
	uint32_t kind;
};

struct b2l_surface_asyncs {
	struct b2l_surface_async *first;
	uint32_t count;
};

/* False: no function or object to call, one object twice, or too many. */
static inline bool
b2l_surface_async_add(struct b2l_surface_asyncs *l, struct b2l_surface_async *n, uint32_t kind,
    const uint64_t *ref, uint32_t words)
{
	if (ref == NULL || words < 3 || ref[1] == 0 || ref[2] == 0 || l->count >= B2L_SURFACE_ASYNC_MAX) {
		return false;
	}
	for (struct b2l_surface_async *o = l->first; o != NULL; o = o->next) {
		if (o->kind == kind && o->ref[2] == ref[2]) {
			return false;
		}
	}
	for (uint32_t i = 0; i < B2L_SURFACE_ASYNC_WORDS; i++) {
		n->ref[i] = i < words ? ref[i] : 0;
	}
	n->kind = kind;
	n->next = l->first;
	l->first = n;
	l->count++;
	return true;
}

/* Out of the list: this one, or with kind 0 whichever comes first. */
static inline struct b2l_surface_async *
b2l_surface_async_take(struct b2l_surface_asyncs *l, uint32_t kind, uint64_t object)
{
	for (struct b2l_surface_async **p = &l->first; *p != NULL; p = &(*p)->next) {
		struct b2l_surface_async *n = *p;
		if (kind == 0 || (n->kind == kind && n->ref[2] == object)) {
			*p = n->next;
			n->next = NULL;
			l->count--;
			return n;
		}
	}
	return NULL;
}

/* After one process less: is the surface free for everybody? */
static inline bool
b2l_surface_use_ended(const volatile int32_t *page, int32_t by)
{
	return by < 0 && __atomic_load_n(&page[0], __ATOMIC_ACQUIRE) <= 0 &&
	       __atomic_load_n(&page[1], __ATOMIC_ACQUIRE) <= 0;
}

/* The word IOSurfaceGetDetachModeCode reads from the shared page. */
static inline uint64_t
b2l_surface_detach_code(uint64_t old, uint64_t mask, uint64_t value)
{
	return (old & ~mask) | (value & mask);
}

#endif /* _B2L_SURFACE_NOTIFY_H */
