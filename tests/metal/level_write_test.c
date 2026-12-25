/* SPDX-License-Identifier: BSD-2-Clause
 * level_write.ll on a 16x8 texture with all its levels, through libhakiosair:
 * the level the shader names gets its own size and the sine and cosine, and no
 * other level changes. level_write_test FILE.bc (tests/test_metal_levels.py). */
#include <math.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "air_metal.h"

#define W 16u
#define H 8u
#define LEVELS 5u
#define CHECK(x) do { if (!(x)) { printf("FAIL line %d: %s: %s\n", __LINE__, #x, why); return 1; } } while (0)

static unsigned side(unsigned n, unsigned l) { n >>= l; return n ? n : 1; }

int main(int argc, char **argv)
{
	static uint8_t code[1 << 16];
	char why[512] = "";
	FILE *f = argc > 1 ? fopen(argv[1], "rb") : NULL;
	CHECK(f);
	size_t size = fread(code, 1, sizeof code, f);
	fclose(f);
	bool model = getenv("B2L_METAL_FAKE") != NULL;	/* it runs no jobs: compile and submit only */
	struct rwa_device *dev = rwa_device_open(why, sizeof why);
	CHECK(dev);
	struct rwa_compute_info info;
	memset(&info, 0, sizeof info);
	struct rwa_compute *k = rwa_compute_create(dev, code, size, "level_write", &info, why, sizeof why);
	CHECK(k);
	CHECK(info.textures == 1);	/* the level slots are not the caller's to fill */
	const struct rwa_texture_shape shape = { .pixel_format = 125, .type = 2, .width = W, .height = H, .depth = 1,
	    .array_length = 1, .mip_levels = LEVELS, .sample_count = 1, .usage = 3 };
	const unsigned origin[3] = { 0, 0, 0 };
	static float px[W * H * 4];

	for (unsigned level = 0; level < LEVELS; level++) {
		struct rwa_texture *t = rwa_texture_create(dev, &shape, why, sizeof why);
		CHECK(t);
		for (unsigned l = 0; l < LEVELS; l++) {
			const unsigned ext[3] = { side(W, l), side(H, l), 1 };
			for (unsigned i = 0; i < W * H * 4; i++) px[i] = -1.0f - (float)l;
			CHECK(rwa_texture_write(t, l, 0, origin, ext, px, 0, why, sizeof why) == 0);
		}
		struct rwa_buffer *b[2] = { rwa_buffer_create(dev, 256, why, sizeof why),
		    rwa_buffer_create(dev, 256, why, sizeof why) };
		CHECK(b[0] && b[1]);
		const float angle = 0.5f + (float)level;
		memcpy(rwa_buffer_map(b[0]), &level, 4);
		memcpy((char *)rwa_buffer_map(b[0]) + 4, &angle, 4);
		const struct rwa_bindings bind = { .buffers = b, .buffer_count = 2, .textures = &t, .texture_count = 1 };
		const unsigned groups[3] = { side(W, level), side(H, level), 1 }, one[3] = { 1, 1, 1 };
		CHECK(rwa_dispatch(k, &bind, groups, one, why, sizeof why) == 0);
		CHECK(rwa_finish(dev, why, sizeof why) == 0);
		for (unsigned l = 0; l < LEVELS && !model; l++) {
			const unsigned ext[3] = { side(W, l), side(H, l), 1 };
			CHECK(rwa_texture_read(t, l, 0, origin, ext, px, 0, why, sizeof why) == 0);
			for (unsigned i = 0; i < ext[0] * ext[1]; i++) {
				const float *p = px + 4 * i;
				bool ok = l == level
				    ? p[0] == (float)ext[0] && p[1] == (float)ext[1] && fabsf(p[2] - sinf(angle)) < 1e-3f &&
				      fabsf(p[3] - cosf(angle)) < 1e-3f
				    : p[0] == -1.0f - (float)l && p[3] == -1.0f - (float)l;
				if (!ok) {
					printf("FAIL: wrote level %u; level %u texel %u is %g %g %g %g\n", level, l, i,
					    p[0], p[1], p[2], p[3]);
					return 1;
				}
			}
		}
		rwa_buffer_destroy(b[0]);
		rwa_buffer_destroy(b[1]);
		rwa_texture_destroy(t);
	}
	printf("PASS on %s\n", rwa_device_name(dev));
	rwa_compute_destroy(k);
	rwa_device_close(dev);
	return 0;
}
