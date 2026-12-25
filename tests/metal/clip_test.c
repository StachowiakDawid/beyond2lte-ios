/* SPDX-License-Identifier: BSD-2-Clause
 * clip_vertex.ll and clip_fragment.ll over a 16x16 target through libhakiosair:
 * two clip distances cut a rectangle out of it, and each pixel left holds four
 * bytes of pack_float_to_unorm4x8's word.
 * clip_test VERTEX.bc FRAGMENT.bc (tests/test_metal_clip.py). */
#include <math.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "air_metal.h"

#define N 16u
#define CHECK(x) do { if (!(x)) { printf("FAIL line %d: %s: %s\n", __LINE__, #x, why); return 1; } } while (0)

static float byte(float v) { return rintf(v * 255.0f); }

int main(int argc, char **argv)
{
	static unsigned char code[2][1 << 16];
	static float px[N * N * 4];
	size_t size[2] = { 0, 0 };
	char why[512] = "";
	for (int i = 0; i < 2 && i + 1 < argc; i++) {
		FILE *f = fopen(argv[i + 1], "rb");
		CHECK(f);
		size[i] = fread(code[i], 1, sizeof code[i], f);
		fclose(f);
	}
	struct rwa_device *dev = rwa_device_open(why, sizeof why);
	CHECK(dev);
	const struct rwa_render_shape shape = { .color_format = { 125 /* RGBA32Float */ }, .color_count = 1 };
	struct rwa_render_info info;
	memset(&info, 0, sizeof info);
	struct rwa_render *r = rwa_render_create(dev, code[0], size[0], "clip_vertex", code[1], size[1], "clip_fragment",
	    &shape, &info, why, sizeof why);
	CHECK(r);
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
		unsigned kept = 0;
		CHECK(rwa_texture_read(t, 0, 0, origin, extent, px, 0, why, sizeof why) == 0);
		for (unsigned y = 0; y < N; y++)
			for (unsigned x = 0; x < N; x++) {
				const float *p = px + 4 * (y * N + x), u = x + 0.5f, v = y + 0.5f;
				bool in = u / 8 - 1 >= -0.5f && 1 - v / 8 <= 0.25f;	/* y up in clip space */
				const float want[4] = { 255, byte(u / 16), byte(v / 16), byte(0.2f) };
				bool ok = true;
				for (unsigned c = 0; c < 4; c++)
					ok = ok && fabsf(p[c] - (in ? want[c] : -1)) < 1e-5f;
				if (!ok) {
					printf("FAIL: pixel %u,%u (%s) is %g %g %g %g\n", x, y, in ? "kept" : "cut",
					    p[0], p[1], p[2], p[3]);
					return 1;
				}
				kept += in;
			}
		CHECK(kept == 12 * 10);
	}
	printf("PASS on %s\n", rwa_device_name(dev));
	rwa_texture_destroy(t);
	rwa_render_destroy(r);
	rwa_device_close(dev);
	return 0;
}
