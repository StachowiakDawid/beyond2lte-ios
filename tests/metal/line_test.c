/* SPDX-License-Identifier: BSD-2-Clause
 * line_vertex.ll and line_fragment.ll through libhakiosair: four horizontal
 * lines, as QuartzCore draws the spans of a filled path, then four points.
 * line_test VERTEX.bc FRAGMENT.bc (tests/test_metal_lines.py). */
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "air_metal.h"

#define N 16u
#define CHECK(x) do { if (!(x)) { printf("FAIL line %d: %s: %s\n", __LINE__, #x, why); return 1; } } while (0)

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
	struct rwa_render *r = rwa_render_create(dev, code[0], size[0], "line_vertex", code[1], size[1], "line_fragment",
	    &shape, &info, why, sizeof why);
	CHECK(r);
	const struct rwa_texture_shape ts = { .pixel_format = 125, .type = 2, .width = N, .height = N, .depth = 1,
	    .array_length = 1, .mip_levels = 1, .sample_count = 1, .usage = 5 };
	const float clear[4] = { 0, 0, 0, 0 };
	for (unsigned primitive = 0; primitive < 2; primitive++) {
		struct rwa_texture *t = rwa_texture_create(dev, &ts, why, sizeof why);
		CHECK(t);
		const struct rwa_draw draw = { .color = &t, .color_count = 1, .clear_color = clear,
		    .primitive = primitive /* MTLPrimitiveTypePoint, MTLPrimitiveTypeLine */, .vertex_count = 8 };
		CHECK(rwa_render_draw(r, &draw, why, sizeof why) == 0);
		CHECK(rwa_finish(dev, why, sizeof why) == 0);
		if (primitive == 1 && !getenv("B2L_METAL_FAKE")) {
			const unsigned origin[3] = { 0, 0, 0 }, extent[3] = { N, N, 1 };
			CHECK(rwa_texture_read(t, 0, 0, origin, extent, px, 0, why, sizeof why) == 0);
			for (unsigned y = 0; y < N; y++)
				for (unsigned x = 0; x < N; x++) {
					bool in = y < 8 && (y & 1) && x >= 3 && x < 11;
					if (px[4 * (y * N + x)] != (in ? 1.0f : 0.0f)) {
						printf("FAIL: pixel %u,%u is %g\n", x, y, px[4 * (y * N + x)]);
						return 1;
					}
				}
		}
		rwa_texture_destroy(t);
	}
	printf("PASS on %s\n", rwa_device_name(dev));
	rwa_render_destroy(r);
	rwa_device_close(dev);
	return 0;
}
