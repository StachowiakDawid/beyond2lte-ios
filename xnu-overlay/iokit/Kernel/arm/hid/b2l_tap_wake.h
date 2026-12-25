/* SPDX-License-Identifier: BSD-2-Clause
 * Tap to wake. iOS switches the digitizer to "wakeOnTouch" when it turns the
 * display off and leaves recognising the tap to the touch controller; this one
 * has no such mode in use here, so its ordinary samples are looked at instead.
 * No kernel dependency: tests/test_tap_wake.py runs it on the build machine.
 *
 * A contact that begins while the display is off never reaches iOS, not even
 * its end if the display has come on meanwhile. One that began with the
 * display on is always passed on, so iOS never misses a lift.
 */
#ifndef B2L_TAP_WAKE_H
#define B2L_TAP_WAKE_H
#include <stdbool.h>
#include <stdint.h>

#define B2L_TAP_WAKE_MOST_US   500000u         /* longer is a hand resting on the glass */
#define B2L_TAP_WAKE_SLOP      200             /* of 4095: about 3 mm across, 7 mm down */

struct b2l_tap_wake {
	bool contact;                          /* a finger is down, as last heard */
	bool swallowed;                        /* ... and iOS does not know */
	bool moved;
	int x, y;
	uint64_t since_us;
};

enum b2l_tap_wake_verdict { B2L_TAP_PASS, B2L_TAP_SWALLOW, B2L_TAP_WAKE };

static inline enum b2l_tap_wake_verdict
b2l_tap_wake_sample(struct b2l_tap_wake *t, bool display_off, bool down, int x, int y, uint64_t now_us)
{
	if (down && !t->contact) {
		t->contact = true;
		t->swallowed = display_off;
		t->moved = false;
		t->x = x;
		t->y = y;
		t->since_us = now_us;
		return t->swallowed ? B2L_TAP_SWALLOW : B2L_TAP_PASS;
	}
	if (!t->contact || !t->swallowed) {
		t->contact = down;
		return B2L_TAP_PASS;
	}
	int dx = x - t->x, dy = y - t->y;
	if (dx > B2L_TAP_WAKE_SLOP || dx < -B2L_TAP_WAKE_SLOP || dy > B2L_TAP_WAKE_SLOP || dy < -B2L_TAP_WAKE_SLOP) {
		t->moved = true;
	}
	if (down) {
		return B2L_TAP_SWALLOW;
	}
	t->contact = t->swallowed = false;
	/* Still off: whatever else woke it meanwhile must not get a Home press. */
	return display_off && !t->moved && now_us - t->since_us <= B2L_TAP_WAKE_MOST_US ? B2L_TAP_WAKE : B2L_TAP_SWALLOW;
}

/* The same for one finger of several, with a state for each: iOS gets every
 * lift it waits for, and fingers that are down together are no tap. */
static inline enum b2l_tap_wake_verdict
b2l_tap_wake_finger(struct b2l_tap_wake *all, unsigned count, unsigned finger, bool display_off, bool down, int x, int y, uint64_t now_us)
{
	bool begins = down && !all[finger].contact, others = false;
	enum b2l_tap_wake_verdict verdict = b2l_tap_wake_sample(&all[finger], display_off, down, x, y, now_us);

	for (unsigned i = 0; begins && i < count; i++) {
		if (i != finger && all[i].contact) {
			all[i].moved = others = true;
		}
	}
	if (others) {
		all[finger].moved = true;
	}
	return verdict;
}
#endif
