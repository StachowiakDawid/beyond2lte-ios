/* SPDX-License-Identifier: BSD-2-Clause */
/*
 * The memory layout behind -[MTLDevice newTextureLayoutWithDescriptor:isHeapOrBufferBacked:].
 *
 * ImageIO writes .atx pictures (poster and app snapshots) in the layout of the device's own
 * textures, with the device's 16-byte watermark in the file, and reads them back through the
 * same object; CoreAnimation hands such memory to
 * -newTextureWithBytesNoCopy:length:descriptor:deallocator:. Without a layout the files were
 * written empty and every snapshot was blank (boot 46).
 *
 * Ours is linear: slices one after the other, in each the mip levels from the largest, rows of
 * blocks 64-byte aligned, and at the end 16 bytes that -finalizeTextureMemory: writes. Only
 * memory that carries them is taken for a texture. Change the watermark with the layout: files
 * of another watermark are refused by ImageIO and made again.
 *
 * Plain C, tested by tests/test_texture_layout.py.
 */
#ifndef B2L_TEXTURE_LAYOUT_H
#define B2L_TEXTURE_LAYOUT_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#define B2L_TXLAY_ROW 64u
#define B2L_TXLAY_LEVELS 15u
#define B2L_TXLAY_MARK0 0x31304c594c4c3242ull   /* "B2LLYL01" */
#define B2L_TXLAY_MARK1 0x7e3b51c9a4d20f68ull

struct b2l_txlay {
	unsigned width, height, levels, slices;
	unsigned bw, bh, bytes;          /* a block: pixels across, pixels down, bytes */
	size_t offset[B2L_TXLAY_LEVELS], row[B2L_TXLAY_LEVELS], rows[B2L_TXLAY_LEVELS];
	size_t slice, size;              /* one slice; everything with the mark at the end */
};

/* Block of an MTLPixelFormat: ASTC (LDR and sRGB) and plain colour of `plain` bytes a pixel. */
static inline bool
b2l_txlay_block(unsigned format, unsigned plain, unsigned *bw, unsigned *bh, unsigned *bytes)
{
	static const unsigned char astc[][2] = { { 4, 4 }, { 5, 4 }, { 5, 5 }, { 6, 5 }, { 6, 6 }, { 0, 0 }, { 8, 5 },
	    { 8, 6 }, { 8, 8 }, { 10, 5 }, { 10, 6 }, { 10, 8 }, { 10, 10 }, { 12, 10 }, { 12, 12 } };
	unsigned i = format >= 186 && format <= 200 ? format - 186 : format >= 204 && format <= 218 ? format - 204 : ~0u;

	if (i != ~0u) {
		*bw = astc[i][0]; *bh = astc[i][1]; *bytes = 16;
		return *bw != 0;
	}
	if (format >= 130 && format <= 236) return false;       /* other compressed formats: none */
	*bw = *bh = 1; *bytes = plain;
	return plain != 0 && plain <= 16;
}

static inline unsigned b2l_txlay_dim(unsigned v, unsigned level) { return v >> level ? v >> level : 1; }

static inline bool
b2l_txlay_make(struct b2l_txlay *l, unsigned format, unsigned plain, size_t width, size_t height, size_t levels, size_t slices)
{
	memset(l, 0, sizeof(*l));
	if (!width || !height || width > 16384 || height > 16384 || !levels || levels > B2L_TXLAY_LEVELS || !slices || slices > 2048 ||
	    !b2l_txlay_block(format, plain, &l->bw, &l->bh, &l->bytes)) return false;
	if (levels > 1 && !((width > height ? width : height) >> (levels - 1))) return false;
	l->width = (unsigned)width; l->height = (unsigned)height; l->levels = (unsigned)levels; l->slices = (unsigned)slices;
	for (unsigned i = 0; i < l->levels; i++) {
		size_t across = (b2l_txlay_dim(l->width, i) + l->bw - 1) / l->bw;
		l->rows[i] = (b2l_txlay_dim(l->height, i) + l->bh - 1) / l->bh;
		l->row[i] = (across * l->bytes + B2L_TXLAY_ROW - 1) & ~(size_t)(B2L_TXLAY_ROW - 1);
		l->offset[i] = l->slice;
		l->slice += l->row[i] * l->rows[i];
	}
	l->size = l->slice * l->slices + 16;
	return true;
}

static inline void
b2l_txlay_finish(const struct b2l_txlay *l, void *memory)
{
	const uint64_t mark[2] = { B2L_TXLAY_MARK0, B2L_TXLAY_MARK1 };
	memcpy((uint8_t *)memory + l->size - 16, mark, 16);
}

static inline bool
b2l_txlay_finished(const struct b2l_txlay *l, const void *memory, size_t length)
{
	const uint64_t mark[2] = { B2L_TXLAY_MARK0, B2L_TXLAY_MARK1 };
	return length >= l->size && !memcmp((const uint8_t *)memory + l->size - 16, mark, 16);
}

/* Copies a region (pixels, block-aligned origin) between linear rows and the layout; false and
 * nothing copied if it is not inside the level or a linear row is shorter than the region. */
static inline bool
b2l_txlay_copy(const struct b2l_txlay *l, void *memory, size_t slice, size_t level, size_t x, size_t y, size_t w, size_t h,
    void *linear, size_t linear_row, bool to_memory)
{
	if (memory == NULL || linear == NULL || slice >= l->slices || level >= l->levels || !w || !h) return false;
	size_t lw = b2l_txlay_dim(l->width, (unsigned)level), lh = b2l_txlay_dim(l->height, (unsigned)level);
	/* a compressed region may be rounded up to whole blocks */
	size_t aw = (lw + l->bw - 1) / l->bw * l->bw, ah = (lh + l->bh - 1) / l->bh * l->bh;
	if (x % l->bw || y % l->bh || x >= aw || y >= ah || w > aw - x || h > ah - y) return false;
	size_t n = (w + l->bw - 1) / l->bw * l->bytes, rows = (h + l->bh - 1) / l->bh;
	if (rows > 1 && linear_row < n) return false;
	uint8_t *m = (uint8_t *)memory + slice * l->slice + l->offset[level] + y / l->bh * l->row[level] + x / l->bw * l->bytes;
	uint8_t *p = (uint8_t *)linear;
	for (size_t i = 0; i < rows; i++, m += l->row[level], p += linear_row) {
		if (to_memory) memcpy(m, p, n); else memcpy(p, m, n);
	}
	return true;
}
#endif
