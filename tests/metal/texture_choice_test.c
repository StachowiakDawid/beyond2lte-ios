/* SPDX-License-Identifier: BSD-2-Clause
 * texture_choice.ll with every choice, each texture bound and the last one also
 * not: the texel has to come from the texture chosen, and a missing texture has
 * to be known as missing. texture_choice_test FILE.bc (tests/test_metal_choice.py). */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "air_metal.h"

#define N 4u
#define CHECK(x) do { if (!(x)) { printf("FAIL line %d: %s: %s\n", __LINE__, #x, why); return 1; } } while (0)

struct out { float seen[4]; int32_t null[4], ints[4]; };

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
	struct rwa_compute *k = rwa_compute_create(dev, code, size, "texture_choice", &info, why, sizeof why);
	CHECK(k);
	CHECK(info.textures == 4);	/* the null texture is no slot */
	const struct rwa_texture_shape shape = { .pixel_format = 125, .type = 2, .width = N, .height = N, .depth = 1,
	    .array_length = 1, .mip_levels = 1, .sample_count = 1, .usage = 1 };
	const unsigned origin[3] = { 0, 0, 0 }, ext[3] = { N, N, 1 }, one[3] = { 1, 1, 1 };
	struct rwa_texture *t[4];
	for (unsigned i = 0; i < 4; i++) {
		float px[N * N * 4];
		t[i] = rwa_texture_create(dev, &shape, why, sizeof why);
		CHECK(t[i]);
		for (unsigned p = 0; p < N * N * 4; p++) px[p] = 1000.0f * (float)(i + 1) + (float)p;
		CHECK(rwa_texture_write(t[i], 0, 0, origin, ext, px, 0, why, sizeof why) == 0);
	}
	unsigned runs = 0;
	for (unsigned missing = 0; missing < 2; missing++) {
		for (int32_t pick = 0; pick < 6; pick++, runs++) {
			struct rwa_texture *bound[4] = { t[0], t[1], t[2], missing ? NULL : t[3] };
			struct rwa_buffer *b[2] = { rwa_buffer_create(dev, 256, why, sizeof why),
			    rwa_buffer_create(dev, 256, why, sizeof why) };
			CHECK(b[0] && b[1]);
			memcpy(rwa_buffer_map(b[0]), &pick, 4);
			memset(rwa_buffer_map(b[1]), 0x5a, 256);
			const struct rwa_bindings bind = { .buffers = b, .buffer_count = 2, .textures = bound,
			    .texture_count = 4 };
			CHECK(rwa_dispatch(k, &bind, one, one, why, sizeof why) == 0);
			CHECK(rwa_finish(dev, why, sizeof why) == 0);
			struct out o;
			memcpy(&o, rwa_buffer_map(b[1]), sizeof o);
			bool none = pick > 3 || (pick == 3 && missing);
			for (unsigned c = 0; c < 4 && !model; c++) {
				float want = none ? -1.0f : 1000.0f * (float)(pick + 1) + (float)((2 * N + 1) * 4 + c);
				if (o.seen[c] != want) {
					printf("FAIL pick %d missing %u component %u: %g, wants %g\n", pick, missing, c,
					    (double)o.seen[c], (double)want);
					return 1;
				}
			}
			int32_t off = pick - 2;
			CHECK(model || (o.null[0] == 0 && o.null[1] == (int32_t)missing));
			CHECK(model || (o.ints[0] == (off > 0 ? off : 0) && o.ints[1] == (off < 0 ? off : 0)));
			CHECK(model || (uint32_t)o.ints[2] == ((uint32_t)off > 1 ? (uint32_t)off : 1));
			CHECK(model || o.ints[3] == abs(off));
			rwa_buffer_destroy(b[0]);
			rwa_buffer_destroy(b[1]);
		}
	}
	for (unsigned i = 0; i < 4; i++) rwa_texture_destroy(t[i]);
	printf("PASS %s: %u runs%s\n", rwa_device_name(dev), runs, model ? " compiled and submitted" : ", every value checked");
	return 0;
}
