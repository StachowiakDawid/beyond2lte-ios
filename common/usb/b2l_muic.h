/* SPDX-License-Identifier: BSD-2-Clause
 * The S10+'s USB data switch. D+/D- of the USB-C socket reach the SoC's
 * USB 2.0 PHY through the MAX77705's switch, which its USB-C microcontroller
 * owns. The AP talks to that microcontroller on I2C address 0x25:
 *   0x21        opcode, data from 0x22; a write to 0x41 commits a short command
 *   0x51        response: the opcode echoed, data from 0x52
 *   opcode 0x05 reads CTRL1, 0x06 writes it
 *   CTRL1       [5:3] D+ switch, [2:0] D- switch: 1 = AP USB, 7 = open;
 *               0x09 routes both to the AP, 0x3f is open
 * After a warm reset the switch is open, and nothing closes it again unless
 * the AP asks: the PHY then sees only its own pull-up and no host. The
 * interrupt registers 0x02..0x05 clear on read and are left alone; a command
 * is given time instead. The status block 0x06..0x0d is read-only.
 *
 * Free of kernel types: the kernel and the host test share this file.
 */
#ifndef _B2L_MUIC_H
#define _B2L_MUIC_H

#include <stdbool.h>
#include <stdint.h>

#define B2L_MUIC_ADDR        0x25
#define B2L_MUIC_REG_STATUS  0x06          /* USBC_STATUS1; BC_STATUS is +2, CC_STATUS0 +4 */
#define B2L_MUIC_STATUS_LEN  8u
#define B2L_MUIC_REG_OPCODE  0x21
#define B2L_MUIC_REG_COMMIT  0x41
#define B2L_MUIC_REG_RESP    0x51
#define B2L_MUIC_OP_CTRL1_R  0x05
#define B2L_MUIC_OP_CTRL1_W  0x06
#define B2L_MUIC_COM_USB     0x09
#define B2L_MUIC_COM_OPEN    0x3f
#define B2L_MUIC_WAIT_MS     100u          /* the microcontroller's answer time, generous */
#define B2L_MUIC_RETRY_MS    200u

struct b2l_muic_io {
	void *ctx;
	/* One I2C write to B2L_MUIC_ADDR: bytes[0] is the register. 0 on success. */
	int (*write)(void *ctx, const uint8_t *bytes, unsigned n);
	/* Read n registers from reg. 0 on success. */
	int (*read)(void *ctx, uint8_t reg, uint8_t *out, unsigned n);
	void (*wait_ms)(void *ctx, unsigned ms);
};

enum b2l_muic_outcome {
	B2L_MUIC_ALREADY_USB,      /* CTRL1 read 0x09; nothing written */
	B2L_MUIC_SWITCHED,         /* written and read back as 0x09 */
	B2L_MUIC_WRITTEN_BLIND,    /* written; the read-back did not confirm it */
	B2L_MUIC_LEFT_ALONE,       /* writing not allowed; CTRL1 is not 0x09 or unreadable */
	B2L_MUIC_NO_BUS,           /* the write itself failed */
};

struct b2l_muic_result {
	enum b2l_muic_outcome outcome;
	bool before_valid, after_valid;
	uint8_t before, after;     /* CTRL1 */
};

/* Run one opcode. Returns 0 with the response data byte in *value (when
 * value is not NULL), -1 when the command could not be written, -2 when the
 * response never echoed the opcode, -3 when the response could not be read. */
static inline int
b2l_muic_opcode(const struct b2l_muic_io *io, uint8_t op, const uint8_t *data, unsigned n, uint8_t *value)
{
	uint8_t frame[4] = { B2L_MUIC_REG_OPCODE, op, 0, 0 };
	const uint8_t commit[2] = { B2L_MUIC_REG_COMMIT, 0 };
	uint8_t resp[2] = { 0, 0 };

	if (n > 2) return -1;
	for (unsigned i = 0; i < n; i++) frame[2 + i] = data[i];
	if (io->write(io->ctx, frame, 2 + n) || io->write(io->ctx, commit, 2)) return -1;
	io->wait_ms(io->ctx, B2L_MUIC_WAIT_MS);
	for (unsigned attempt = 0; attempt < 2; attempt++) {
		if (io->read(io->ctx, B2L_MUIC_REG_RESP, resp, 2)) return -3;
		if (resp[0] == op) {
			if (value) *value = resp[1];
			return 0;
		}
		if (attempt == 0) io->wait_ms(io->ctx, B2L_MUIC_RETRY_MS);
	}
	return -2;
}

/* Make sure the data lines go to the AP's USB PHY. Reads CTRL1 first and
 * writes only when it is not already 0x09 (or cannot be read) and
 * allow_write is set. */
static inline void
b2l_muic_route_usb(const struct b2l_muic_io *io, bool allow_write, struct b2l_muic_result *r)
{
	const uint8_t usb = B2L_MUIC_COM_USB;

	r->before = r->after = 0;
	r->after_valid = false;
	r->before_valid = b2l_muic_opcode(io, B2L_MUIC_OP_CTRL1_R, 0, 0, &r->before) == 0;
	if (r->before_valid && r->before == B2L_MUIC_COM_USB) {
		r->outcome = B2L_MUIC_ALREADY_USB;
		return;
	}
	if (!allow_write) {
		r->outcome = B2L_MUIC_LEFT_ALONE;
		return;
	}
	if (b2l_muic_opcode(io, B2L_MUIC_OP_CTRL1_W, &usb, 1, 0) == -1) {
		r->outcome = B2L_MUIC_NO_BUS;
		return;
	}
	r->after_valid = b2l_muic_opcode(io, B2L_MUIC_OP_CTRL1_R, 0, 0, &r->after) == 0;
	r->outcome = r->after_valid && r->after == B2L_MUIC_COM_USB ? B2L_MUIC_SWITCHED : B2L_MUIC_WRITTEN_BLIND;
}

static inline const char *
b2l_muic_outcome_name(enum b2l_muic_outcome o)
{
	switch (o) {
	case B2L_MUIC_ALREADY_USB:   return "already on AP USB";
	case B2L_MUIC_SWITCHED:      return "switched to AP USB";
	case B2L_MUIC_WRITTEN_BLIND: return "written, not confirmed";
	case B2L_MUIC_LEFT_ALONE:    return "left alone";
	default:                     return "bus error";
	}
}

#endif
