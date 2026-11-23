/* SPDX-License-Identifier: BSD-2-Clause
 * USB descriptors of the S10+'s ADB gadget, and the few standard-request
 * decisions that depend on the bus speed. Free of kernel types: the kernel
 * and the host test share this file.
 *
 * One configuration, one interface (0xff/0x42/0x01, what adb matches on),
 * bulk OUT 0x01 and bulk IN 0x81. Bulk packets are 512 bytes at high speed
 * and 64 at full speed; a full-speed host rejects a 512-byte bulk endpoint,
 * so the configuration follows the speed the link came up at.
 */
#ifndef _B2L_USB_DESC_H
#define _B2L_USB_DESC_H

#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#define B2L_USB_DT_DEVICE       1
#define B2L_USB_DT_CONFIG       2
#define B2L_USB_DT_STRING       3
#define B2L_USB_DT_QUALIFIER    6
#define B2L_USB_DT_OTHER_SPEED  7
#define B2L_USB_DESC_MAX        64u

/* DSTS.CONNECTSPD: 0 high speed, 1 full speed (3 on older cores). */
static inline bool b2l_usb_speed_is_high(uint32_t connectspd) { return connectspd == 0; }
static inline uint32_t b2l_usb_bulk_mps(bool high) { return high ? 512u : 64u; }

/* Physical endpoint of a wIndex endpoint address, or -1 if this gadget has
 * no such endpoint: 0 and 1 are endpoint 0 OUT/IN, 2 bulk OUT, 3 bulk IN. */
static inline int
b2l_usb_physical_ep(uint16_t windex)
{
	unsigned number = windex & 0x0f, in = (windex & 0x80) ? 1 : 0;
	if ((windex & 0xff70) || number > 1) return -1;
	return (int)(number * 2 + in);
}

static inline uint32_t
b2l_usb_config_desc(uint8_t *out, bool high, bool other_speed)
{
	uint32_t mps = b2l_usb_bulk_mps(other_speed ? !high : high);
	const uint8_t d[32] = {
		9, (uint8_t)(other_speed ? B2L_USB_DT_OTHER_SPEED : B2L_USB_DT_CONFIG), 32, 0, 1, 1, 0, 0x80, 250,
		9, 4, 0, 0, 2, 0xff, 0x42, 0x01, 4,
		7, 5, 0x01, 2, (uint8_t)mps, (uint8_t)(mps >> 8), 0,
		7, 5, 0x81, 2, (uint8_t)mps, (uint8_t)(mps >> 8), 0,
	};
	memcpy(out, d, sizeof(d));
	return sizeof(d);
}

static inline uint32_t
b2l_usb_string_desc(uint8_t index, uint8_t *out)
{
	static const char *const strings[] = { 0, "B2L", "XNU on Galaxy S10+", "b2l-beyond2lte", "ADB Interface" };
	if (index == 0) {
		out[0] = 4; out[1] = B2L_USB_DT_STRING; out[2] = 0x09; out[3] = 0x04;
		return 4;
	}
	if (index >= sizeof(strings) / sizeof(strings[0])) return 0;
	uint32_t n = (uint32_t)strlen(strings[index]);
	if (2 + 2 * n > B2L_USB_DESC_MAX) return 0;
	out[0] = (uint8_t)(2 + 2 * n);
	out[1] = B2L_USB_DT_STRING;
	for (uint32_t i = 0; i < n; i++) { out[2 + 2 * i] = (uint8_t)strings[index][i]; out[3 + 2 * i] = 0; }
	return 2 + 2 * n;
}

/* GET_DESCRIPTOR: fills out (B2L_USB_DESC_MAX bytes) and returns the length,
 * 0 for a descriptor this gadget does not have (stall). */
static inline uint32_t
b2l_usb_get_descriptor(uint16_t wvalue, bool high, uint8_t *out)
{
	static const uint8_t device[18] = {
		18, B2L_USB_DT_DEVICE, 0x00, 0x02, 0, 0, 0, 64, 0xd1, 0x18, 0xe7, 0x4e, 0x00, 0x01, 1, 2, 3, 1,
	};
	static const uint8_t qualifier[10] = { 10, B2L_USB_DT_QUALIFIER, 0x00, 0x02, 0, 0, 0, 64, 1, 0 };

	switch (wvalue >> 8) {
	case B2L_USB_DT_DEVICE:      memcpy(out, device, sizeof(device)); return sizeof(device);
	case B2L_USB_DT_CONFIG:      return b2l_usb_config_desc(out, high, false);
	case B2L_USB_DT_STRING:      return b2l_usb_string_desc((uint8_t)wvalue, out);
	case B2L_USB_DT_QUALIFIER:   memcpy(out, qualifier, sizeof(qualifier)); return sizeof(qualifier);
	case B2L_USB_DT_OTHER_SPEED: return b2l_usb_config_desc(out, high, true);
	default:                     return 0;
	}
}

#endif
