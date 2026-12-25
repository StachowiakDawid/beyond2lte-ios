/* SPDX-License-Identifier: BSD-2-Clause
 * branch_flags.ll drawn with no depth attachment: its depth store goes, the
 * branch flags in its local variables stay, and every pixel has its colour.
 * branch_flags_test FILE.bc (tests/test_metal_branches.py). */
#include <math.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "air_metal.h"

#define N 16u
#define CHECK(x) do { if (!(x)) { printf("FAIL line %d: %s: %s\n", __LINE__, #x, why); return 1; } } while (0)

int main(int argc, char **argv)
{
	static unsigned char code[1 << 16];
	static float px[N * N * 4];
	char why[512] = "";
	FILE *f = argc > 1 ? fopen(argv[1], "rb") : NULL;
	CHECK(f);
	size_t size = fread(code, 1, sizeof code, f);
	fclose(f);
	struct rwa_device *dev = rwa_device_open(why, sizeof why);
	CHECK(dev);
	const struct rwa_render_shape shape = { .color_format = { 125 /* RGBA32Float */ }, .color_count = 1 };
	struct rwa_render_info info;
	memset(&info, 0, sizeof info);
	struct rwa_render *r = rwa_render_create(dev, NULL, 0, NULL, code, size, "branch_flags", &shape, &info, why, sizeof why);
	CHECK(r);
	CHECK(!info.fragment_writes_depth);
	const struct rwa_texture_shape ts = { .pixel_format = 125, .type = 2, .width = N, .height = N, .depth = 1,
	    .array_length = 1, .mip_levels = 1, .sample_count = 1, .usage = 5 };
	struct rwa_texture *t = rwa_texture_create(dev, &ts, why, sizeof why);
	CHECK(t);
	const float clear[4] = { -1, -1, -1, -1 };
	const struct rwa_draw draw = { .color = &t, .color_count = 1, .clear_color = clear, .primitive = 4,
	    .vertex_count = 4 };
	CHECK(rwa_render_draw(r, &draw, why, sizeof why) == 0);
	CHECK(rwa_finish(dev, why, sizeof why) == 0);
	if (!getenv("B2L_METAL_FAKE")) {
		const unsigned origin[3] = { 0, 0, 0 }, extent[3] = { N, N, 1 };
		CHECK(rwa_texture_read(t, 0, 0, origin, extent, px, 0, why, sizeof why) == 0);
		for (unsigned i = 0; i < N * N; i++) {
			float x = i % N + 0.5f, y = i / N + 0.5f;
			bool hit = x < 4 || y < 4;
			const float want[4] = { hit ? x / 16 : 0.25f, hit ? y / 16 : 0, hit ? 0.5f : 0, 1 };
			for (unsigned c = 0; c < 4; c++)
				if (!(fabsf(px[4 * i + c] - want[c]) < 1e-5f)) {
					printf("FAIL: pixel %u,%u (%s) channel %u is %g, not %g\n", i % N, i / N,
					    hit ? "hit" : "missed", c, px[4 * i + c], want[c]);
					return 1;
				}
		}
	}
	printf("PASS on %s\n", rwa_device_name(dev));
	rwa_texture_destroy(t);
	rwa_render_destroy(r);
	rwa_device_close(dev);
	return 0;
}
