/* SPDX-License-Identifier: BSD-2-Clause
 * One draw with a fragment shader given as bitcode, into a target of SAMPLES
 * samples, for tests/test_metal_fetch.py and test_metal_tables.py. The Mali's compiler prints the code
 * (BIFROST_MESA_DEBUG=shaders); the fake device runs nothing.
 *   draw_once FILE.bc FUNCTION SAMPLES */
#include <stdio.h>
#include <stdlib.h>
#include "air_metal.h"

int main(int argc, char **argv)
{
	static unsigned char code[1 << 20];
	static const float zero[4];
	char why[512] = "";
	struct rwa_render_info info = { 0 };
	struct rwa_buffer *buffers[31];
	struct rwa_texture *textures[31], *target;
	struct rwa_sampler *samplers[31];
	unsigned samples = argc > 3 ? (unsigned)atoi(argv[3]) : 0;
	FILE *f = argc > 3 ? fopen(argv[1], "rb") : NULL;
	size_t size = f ? fread(code, 1, sizeof(code), f) : 0;
	struct rwa_device *device = size ? rwa_device_open(why, sizeof(why)) : NULL;

	if (!device) {
		printf("no device: %s\n", why);
		return 1;
	}
	struct rwa_render_shape shape = { .color_format = { 81 /* BGRA8Unorm_sRGB, as Maps */ }, .color_count = 1,
		.sample_count = samples };
	struct rwa_render *render = rwa_render_create(device, NULL, 0, NULL, code, size, argv[2], &shape, &info,
	    why, sizeof(why));
	if (!render) {
		printf("no pipeline: %s\n", why);
		return 1;
	}
	struct rwa_texture_shape ts = { .pixel_format = 81, .type = samples > 1 ? 4 : 2, .width = 64, .height = 64,
		.depth = 1, .array_length = 1, .mip_levels = 1, .sample_count = samples, .usage = 4 };
	target = rwa_texture_create(device, &ts, why, sizeof(why));
	ts = (struct rwa_texture_shape){ .pixel_format = 80, .type = 2, .width = 8, .height = 8, .depth = 1,
		.array_length = 1, .mip_levels = 1, .sample_count = 1, .usage = 1 };
	const struct rwa_sampler_state ss = { .max_anisotropy = 1, .normalized_coordinates = 1 };
	for (unsigned i = 0; i < 31; i++) {
		buffers[i] = rwa_buffer_create(device, 4096, why, sizeof(why));
		textures[i] = rwa_texture_create(device, &ts, why, sizeof(why));
		samplers[i] = rwa_sampler_create(device, &ss, why, sizeof(why));
		if (!target || !buffers[i] || !textures[i] || !samplers[i]) {
			printf("no resource: %s\n", why);
			return 1;
		}
	}
	const struct rwa_draw draw = { .color = &target, .color_count = 1, .clear_color = zero, .primitive = 4,
		.vertex_count = 4, .fragment = { .buffers = buffers, .buffer_count = info.fragment_buffers,
		.textures = textures, .texture_count = info.fragment_textures,
		.samplers = samplers, .sampler_count = info.fragment_samplers } };
	int bad = rwa_render_draw(render, &draw, why, sizeof(why));
	rwa_flush(device);
	printf("draw: %s\n", bad ? why : "done");
	return bad != 0;
}
