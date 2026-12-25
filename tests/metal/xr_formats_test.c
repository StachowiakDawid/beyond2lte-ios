/* SPDX-License-Identifier: BSD-2-Clause
 * blend.ll's kind of draw into Metal's extended-range formats 552-555, which this library serves as eight bits a
 * channel in B, G, R, A order: the bytes are checked, the sRGB pair's encoded, a value above 1.0 cut off.
 * xr_formats_test FILE.bc (tests/test_xr_formats.py). */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "air_metal.h"

#define N 8u
#define CHECK(x) do { if (!(x)) { printf("FAIL line %d: %s: %s\n", __LINE__, #x, why); return 1; } } while (0)

int main(int argc, char **argv)
{
	static unsigned char code[1 << 16], px[N * N * 4];
	/* the shader returns 0.5, 0.25, 1.5, 0.75 */
	static const struct { unsigned format; unsigned char bgra[4]; int alpha; } want[] = {
		{ 552, { 255, 64, 128, 191 }, 1 }, { 553, { 255, 137, 188, 191 }, 1 },
		{ 554, { 255, 64, 128, 0 }, 0 }, { 555, { 255, 137, 188, 0 }, 0 },
	};
	char why[512] = "";
	FILE *f = argc > 1 ? fopen(argv[1], "rb") : NULL;
	CHECK(f);
	size_t size = fread(code, 1, sizeof code, f);
	fclose(f);
	struct rwa_device *dev = rwa_device_open(why, sizeof why);
	CHECK(dev);
	for (unsigned k = 0; k < sizeof want / sizeof want[0]; k++) {
		const struct rwa_render_shape shape = { .color_format = { want[k].format }, .color_count = 1 };
		struct rwa_render_info info;
		memset(&info, 0, sizeof info);
		struct rwa_render *r = rwa_render_create(dev, NULL, 0, NULL, code, size, "xr_formats", &shape, &info, why, sizeof why);
		CHECK(r);
		const struct rwa_texture_shape ts = { .pixel_format = want[k].format, .type = 2, .width = N, .height = N,
		    .depth = 1, .array_length = 1, .mip_levels = 1, .sample_count = 1, .usage = 5 };
		struct rwa_texture *t = rwa_texture_create(dev, &ts, why, sizeof why);
		CHECK(t);
		const float clear[4] = { 0, 0, 0, 0 };
		const struct rwa_draw draw = { .color = &t, .color_count = 1, .clear_color = clear, .primitive = 4, .vertex_count = 4 };
		CHECK(rwa_render_draw(r, &draw, why, sizeof why) == 0);
		CHECK(rwa_finish(dev, why, sizeof why) == 0);
		if (!getenv("B2L_METAL_FAKE")) {
			const unsigned origin[3] = { 0, 0, 0 }, extent[3] = { N, N, 1 };
			CHECK(rwa_texture_read(t, 0, 0, origin, extent, px, 0, why, sizeof why) == 0);
			for (unsigned i = 0; i < N * N * 4; i++)
				if ((i % 4 != 3 || want[k].alpha) && abs(px[i] - want[k].bgra[i % 4]) > 1) {
					printf("FAIL: format %u, byte %u is %u, not %u\n", want[k].format, i, px[i], want[k].bgra[i % 4]);
					return 1;
				}
		}
		rwa_texture_destroy(t);
		rwa_render_destroy(r);
	}
	printf("PASS on %s\n", rwa_device_name(dev));
	rwa_device_close(dev);
	return 0;
}
