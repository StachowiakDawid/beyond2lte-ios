/* SPDX-License-Identifier: BSD-2-Clause
 * The real-time clock in the S2MPS19 PMIC, read through ACPM (b2l_acpm.h).
 *
 * Registers SEC..YEAR are at 0x05..0x0b of the RTC block (speedy type 2): binary, 24 hours, years from 2000,
 * kept in UTC. The only write is the latch bit that copies the counters to the read buffer, which Samsung's
 * driver sets for every read. The register layout, the command format and b2l_rtc_to_epoch are from ios-b1lte
 * (B1L-0207), which took the former two from Samsung's rtc-s2mps19.c and acpm_mfd.c.
 */
#ifndef _B2L_RTC_H
#define _B2L_RTC_H

#include "b2l_acpm.h"

#define B2L_ACPM_CHANNEL_PMIC   2       /* s2mps19mfd in the stock device tree */
#define B2L_PMIC_READ           0
#define B2L_PMIC_WRITE          1
#define B2L_PMIC_BULK_READ      3
#define B2L_RTC_TYPE            0x02u
#define B2L_RTC_REG_UPDATE      0x02u
#define B2L_RTC_REG_SEC         0x05u
#define B2L_RTC_NREGS           7
#define B2L_RTC_RUDR            0x01u   /* latch the counters */
#define B2L_RTC_UDR_BITS        0x17u   /* WUDR, FREEZE, RUDR, AUDR: cleared first, as the driver does */

/* d = {sec, min, hour, weekday, date, month, year}; seconds since 1970 UTC, 0 if that is no date. */
static inline int64_t
b2l_rtc_to_epoch(const uint8_t d[B2L_RTC_NREGS])
{
	int64_t s = d[0] & 0x7f, mi = d[1] & 0x7f, h = d[2] & 0x1f, day = d[4] & 0x1f, mon = d[5] & 0x0f;
	int64_t y = 2000 + (d[6] & 0x7f);

	if (s > 59 || mi > 59 || h > 23 || day < 1 || day > 31 || mon < 1 || mon > 12) {
		return 0;
	}
	/* days from civil (Howard Hinnant) */
	y -= mon <= 2;
	int64_t era = y / 400, yoe = y - era * 400;
	int64_t doy = (153 * (mon + (mon > 2 ? -3 : 9)) + 2) / 5 + day - 1;
	int64_t days = era * 146097 + yoe * 365 + yoe / 4 - yoe / 100 + doy - 719468;
	return days * 86400 + h * 3600 + mi * 60 + s;
}

/* One PMIC register command of the RTC block. 1 if the firmware carried it out. */
static inline int
b2l_rtc_command(const struct b2l_acpm_io *io, struct b2l_acpm_channel *c, uint32_t reg, uint32_t func, uint32_t arg,
    uint32_t cmd[4])
{
	cmd[0] = B2L_RTC_TYPE << 8 | reg;
	cmd[1] = func | arg << 8;
	cmd[2] = cmd[3] = 0;
	return b2l_acpm_call(io, c, cmd) && (cmd[1] >> 24) == 0;
}

/* Reads the seven registers. 0 on success, else the step that failed. */
static inline int
b2l_rtc_read(const struct b2l_acpm_io *io, uint8_t d[B2L_RTC_NREGS])
{
	struct b2l_acpm_channel c;
	uint32_t cmd[4], i;

	if (!b2l_acpm_open(io, B2L_ACPM_CHANNEL_PMIC, &c)) {
		return 1;
	}
	/* Replies the bootloader left behind could carry one of our sequence numbers: drop them. */
	uint32_t front = io->sram_read(io->ctx, c.rx_front);
	if (front >= c.len) {
		return 2;
	}
	io->sram_write(io->ctx, c.rx_rear, front);

	if (!b2l_rtc_command(io, &c, B2L_RTC_REG_UPDATE, B2L_PMIC_READ, 0, cmd)) {
		return 3;
	}
	uint32_t update = ((cmd[1] >> 8) & 0xff & ~B2L_RTC_UDR_BITS) | B2L_RTC_RUDR;
	if (!b2l_rtc_command(io, &c, B2L_RTC_REG_UPDATE, B2L_PMIC_WRITE, update, cmd)) {
		return 4;
	}
	io->delay_us(io->ctx, 1000);
	if (!b2l_rtc_command(io, &c, B2L_RTC_REG_SEC, B2L_PMIC_BULK_READ, B2L_RTC_NREGS, cmd)) {
		return 5;
	}
	for (i = 0; i < B2L_RTC_NREGS; i++) {
		d[i] = (uint8_t)(cmd[2 + i / 4] >> (8 * (i % 4)));
	}
	return 0;
}

#endif /* _B2L_RTC_H */
