/* SPDX-License-Identifier: BSD-2-Clause
 * Exynos 9820 cluster-0 hardware watchdog, shared by the EFI loader (which
 * arms it) and XNU (which keeps it fed). Free of firmware and kernel types so
 * the host test can run it.
 *
 * Registers and the PMU enable follow Samsung's s3c2410_wdt.c for
 * "samsung,exynos9-v1-wdt": WTCON/WTDAT/WTCNT/WTCLRINT at 0x10050000, and
 * CLUSTER0_NONCPU_INT_EN (PMU 0x1244) bit 2 letting its reset reach the PMU.
 * A reset shows as RST_STAT bit 24. The PMU INFORM registers survive it, so
 * the reason written before arming decides what S-Boot starts afterwards.
 *
 * The slowest tick, 26 MHz / 128 / 256, is about 793 Hz: a 16-bit count lasts
 * at most about 82 s. The loader measures the real tick rate before arming.
 */
#ifndef _B2L_WDT_H
#define _B2L_WDT_H

#include <stdint.h>
#include "b2l_power.h"

#define B2L_WDT_BASE            0x10050000ull
#define B2L_WDT_BYTES           0x1000u
#define B2L_WDT_WTCON           0x00
#define B2L_WDT_WTDAT           0x04
#define B2L_WDT_WTCNT           0x08
#define B2L_WDT_WTCLRINT        0x0c
#define B2L_WDT_RSTEN           (1u << 0)
#define B2L_WDT_INTEN           (1u << 2)
#define B2L_WDT_DIV128          (3u << 3)
#define B2L_WDT_ENABLE          (1u << 5)
#define B2L_WDT_PRESCALE_MAX    (255u << 8)
#define B2L_WDT_COUNTING        (B2L_WDT_PRESCALE_MAX | B2L_WDT_DIV128 | B2L_WDT_ENABLE)
#define B2L_WDT_ARMED           (B2L_WDT_COUNTING | B2L_WDT_RSTEN)

#define B2L_PMU_NONCPU_INT_EN   0x1244
#define B2L_PMU_WDT_INT_EN      (1u << 2)
#define B2L_PMU_RST_STAT_WDT    (1u << 24)

/* Calibration window: expected ~159 ticks; reject anything outside 2/3..3/2. */
#define B2L_WDT_CAL_US          200000u
#define B2L_WDT_CAL_EXPECTED    159u
#define B2L_WDT_CAL_MIN         106u
#define B2L_WDT_CAL_MAX         238u
#define B2L_WDT_PET_SECONDS     5u

struct b2l_wdt_io {
	void *ctx;
	uint32_t (*wdt_read)(void *ctx, uint32_t offset);
	void (*wdt_write)(void *ctx, uint32_t offset, uint32_t value);
	uint32_t (*pmu_read)(void *ctx, uint32_t offset);
	void (*pmu_write)(void *ctx, uint32_t offset, uint32_t value);
};

static inline void
b2l_wdt_stop(const struct b2l_wdt_io *io)
{
	io->wdt_write(io->ctx, B2L_WDT_WTCON, 0);
	io->wdt_write(io->ctx, B2L_WDT_WTCLRINT, 0);
}

/* Starts the counter with reset and interrupt off; returns the start value. */
static inline uint32_t
b2l_wdt_calibrate_begin(const struct b2l_wdt_io *io)
{
	b2l_wdt_stop(io);
	io->wdt_write(io->ctx, B2L_WDT_WTDAT, 0xffff);
	io->wdt_write(io->ctx, B2L_WDT_WTCNT, 0xffff);
	io->wdt_write(io->ctx, B2L_WDT_WTCON, B2L_WDT_COUNTING);
	return 0xffff;
}

/* Ticks counted since begin, the counter stopped again; 0 if it never moved. */
static inline uint32_t
b2l_wdt_calibrate_end(const struct b2l_wdt_io *io, uint32_t start)
{
	uint32_t now = io->wdt_read(io->ctx, B2L_WDT_WTCNT) & 0xffff;

	b2l_wdt_stop(io);
	return now <= start ? start - now : 0;
}

/* Count for the timeout from ticks measured over B2L_WDT_CAL_US; 0 rejects. */
static inline uint32_t
b2l_wdt_count(uint32_t cal_ticks, uint32_t seconds)
{
	uint64_t count;

	if (cal_ticks < B2L_WDT_CAL_MIN || cal_ticks > B2L_WDT_CAL_MAX || seconds == 0) {
		return 0;
	}
	count = (uint64_t)cal_ticks * seconds * 1000000u / B2L_WDT_CAL_US;
	return count > 0xffff ? 0 : (uint32_t)count;
}

static inline void
b2l_wdt_arm(const struct b2l_wdt_io *io, uint32_t count)
{
	b2l_wdt_stop(io);
	io->pmu_write(io->ctx, B2L_PMU_NONCPU_INT_EN,
	    io->pmu_read(io->ctx, B2L_PMU_NONCPU_INT_EN) | B2L_PMU_WDT_INT_EN);
	io->wdt_write(io->ctx, B2L_WDT_WTDAT, count);
	io->wdt_write(io->ctx, B2L_WDT_WTCNT, count);
	io->wdt_write(io->ctx, B2L_WDT_WTCON, B2L_WDT_ARMED);
}

/* What S-Boot starts after a watchdog reset: the same reason as an orderly
 * restart into recovery. An orderly normal restart overwrites it. */
static inline void
b2l_wdt_reason_recovery(const struct b2l_wdt_io *io)
{
	uint32_t inform = io->pmu_read(io->ctx, B2L_PMU_INFORM2);

	io->pmu_write(io->ctx, B2L_PMU_INFORM2,
	    (inform & ~B2L_REBOOT_MASK) | (B2L_REBOOT_NORMAL << B2L_REBOOT_SHIFT));
	io->pmu_write(io->ctx, B2L_PMU_INFORM3, B2L_RESET_RECOVERY);
}

static inline int
b2l_wdt_armed(const struct b2l_wdt_io *io)
{
	return (io->wdt_read(io->ctx, B2L_WDT_WTCON) & B2L_WDT_ARMED) == B2L_WDT_ARMED;
}

static inline void
b2l_wdt_pet(const struct b2l_wdt_io *io, uint32_t count)
{
	io->wdt_write(io->ctx, B2L_WDT_WTCNT, count);
}

#endif /* _B2L_WDT_H */
