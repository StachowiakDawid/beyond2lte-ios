/* SPDX-License-Identifier: BSD-2-Clause
 * A screen small enough for the ADB shell: BGRA rows averaged over DIV x DIV
 * pixels into little-endian RGB565. Free of kernel types; the host test runs it.
 */
#ifndef _B2L_SHOT_H
#define _B2L_SHOT_H

#include <stdint.h>
#include <stddef.h>

#define B2L_SHOT_DIV_MIN 2u
#define B2L_SHOT_DIV_MAX 8u

/* Bytes of the small picture; 0 if the sizes make none. */
static inline size_t
b2l_shot_size(uint32_t w, uint32_t h, uint32_t div, uint32_t *ow, uint32_t *oh)
{
	if (div < B2L_SHOT_DIV_MIN || div > B2L_SHOT_DIV_MAX || w > 8192 || h > 8192) return 0;
	*ow = w / div;
	*oh = h / div;
	return (size_t)*ow * *oh * 2;
}

static inline void
b2l_shot_shrink(const uint8_t *bgra, uint32_t w, uint32_t div, uint32_t ow, uint32_t oh, uint8_t *out)
{
	const uint32_t n = div * div;

	for (uint32_t y = 0; y < oh; y++) {
		for (uint32_t x = 0; x < ow; x++) {
			uint32_t sum[3] = { 0, 0, 0 };
			for (uint32_t j = 0; j < div; j++) {
				const uint8_t *p = bgra + ((size_t)(y * div + j) * w + x * div) * 4;
				for (uint32_t i = 0; i < div; i++, p += 4) {
					sum[0] += p[0]; sum[1] += p[1]; sum[2] += p[2];
				}
			}
			uint32_t v = (sum[2] / n >> 3) << 11 | (sum[1] / n >> 2) << 5 | sum[0] / n >> 3;
			*out++ = (uint8_t)v;
			*out++ = (uint8_t)(v >> 8);
		}
	}
}

/* The part of the picture at offset, at most cap bytes; how many were copied. */
static inline size_t
b2l_shot_part(const uint8_t *picture, size_t size, size_t offset, uint8_t *out, size_t cap)
{
	size_t n = offset < size ? size - offset : 0;

	if (n > cap) n = cap;
	for (size_t i = 0; i < n; i++) out[i] = picture[offset + i];
	return n;
}
#endif /* _B2L_SHOT_H */
