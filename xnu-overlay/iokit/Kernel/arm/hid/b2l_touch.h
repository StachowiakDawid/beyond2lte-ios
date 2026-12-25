/* SPDX-License-Identifier: BSD-2-Clause
 * What the touch controller's driver (B2LInput.cpp) hands to the HID service
 * (B2LHID.cpp): the changes of one scan, each finger at most once. */
#ifndef B2L_TOUCH_H
#define B2L_TOUCH_H
#include <stdbool.h>
#include <stdint.h>

#define B2L_TOUCH_FINGERS 10

struct b2l_touch_sample {
	uint8_t finger;                        /* 0..B2L_TOUCH_FINGERS-1, kept from press to lift */
	bool down;
	int x, y;                              /* 0..4095 */
};

#ifdef __cplusplus
extern "C"
#endif
void b2l_hid_touch_frame(const struct b2l_touch_sample *samples, unsigned count);
#endif
