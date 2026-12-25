/* SPDX-License-Identifier: BSD-2-Clause
 * Show another picture by moving the display controller's read address.
 *
 * The boot chain leaves DMA channel 0 reading the panel memory for window 5 of
 * DECON_F (b2l_decon_dump.h). Only that channel's address and row length are
 * changed; window, picture size and everything behind them stay as they were
 * at boot. DECON takes new values at the start of a frame, after both the
 * windows' bits and the global bit of SHADOW_REG_UPDATE_REQ were set, and
 * clears them then. Build 0148 set one window's bit alone, and the panel never
 * followed. The channel's working copy of the address, 0x800 above it, shows
 * what is really read. Offsets: Samsung's public dpu20 register list.
 */
#ifndef _B2L_SCANOUT_H
#define _B2L_SCANOUT_H

#include <stdint.h>
#include <stdbool.h>

#define B2L_SCANOUT_REQ         (0x60 / 4)              /* DECON: SHADOW_REG_UPDATE_REQ */
#define B2L_SCANOUT_TAKE        ((1u << 31) | 0x3fu)    /* global, and all six windows */
#define B2L_SCANOUT_WIN5        ((0x1000 + 5 * 0x30) / 4)
#define B2L_SCANOUT_SRC         (0x1010 / 4)            /* DMA 0: rows << 16 | pixels a row */
#define B2L_SCANOUT_OFFSET      (0x1014 / 4)
#define B2L_SCANOUT_BASE        (0x1040 / 4)
#define B2L_SCANOUT_BASE_NOW    (0x1840 / 4)            /* the working copy */

struct b2l_scanout {
	volatile uint32_t *decon, *dma;
	uint32_t panel, panel_px, rows; /* the panel memory: address, pixels a row, rows */
	uint32_t want;                  /* the address asked for last */
};

/* Is the display set up the way this file expects? Nothing is written. */
static inline bool
b2l_scanout_ready(const struct b2l_scanout *o)
{
	return o->decon != 0 && o->dma != 0 && (o->decon[B2L_SCANOUT_WIN5] & 2) != 0 &&
	       o->decon[B2L_SCANOUT_REQ] == 0 && o->dma[B2L_SCANOUT_OFFSET] == 0 &&
	       o->dma[B2L_SCANOUT_SRC] == ((o->rows << 16) | o->panel_px) &&
	       o->dma[B2L_SCANOUT_BASE] == o->panel && o->dma[B2L_SCANOUT_BASE_NOW] == o->panel;
}

static inline void
b2l_scanout_point(struct b2l_scanout *o, uint32_t base, uint32_t px)
{
	o->want = base;
	o->dma[B2L_SCANOUT_SRC] = (o->rows << 16) | px;
	o->dma[B2L_SCANOUT_BASE] = base;
	__asm__ volatile("dsb sy":::"memory");
	o->decon[B2L_SCANOUT_REQ] = B2L_SCANOUT_TAKE;
	__asm__ volatile("dsb sy":::"memory");
}

/* Has the display begun to read what was asked for last, and nothing else? */
static inline bool
b2l_scanout_taken(const struct b2l_scanout *o)
{
	return (o->decon[B2L_SCANOUT_REQ] & B2L_SCANOUT_TAKE) == 0 && o->dma[B2L_SCANOUT_BASE_NOW] == o->want;
}

/*
 * Where the display starts to read so that `pixels` comes out `inset` rows down.
 * 0: this picture cannot be shown so (the rows above it belong to `lead` bytes
 * in front of it, and the address register has 32 bits).
 */
static inline uint32_t
b2l_scanout_base(uint64_t pixels, uint32_t row_bytes, uint32_t rows, uint32_t inset, uint32_t lead)
{
	uint64_t above = (uint64_t)row_bytes * inset;

	if (pixels == 0 || row_bytes == 0 || (row_bytes & 63) || row_bytes / 4 > 0x3fff || above > lead || above > pixels ||
	    (pixels & 63) || pixels + (uint64_t)row_bytes * rows > 0x100000000ull) {
		return 0;
	}
	return (uint32_t)(pixels - above);
}

#endif /* _B2L_SCANOUT_H */
