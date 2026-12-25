/* SPDX-License-Identifier: BSD-2-Clause */
/*
 * empty_slots.metal through the library: pixels on softpipe, descriptors on the model of the Mali
 * (B2L_METAL_FAKE=1 B2L_DRM_FAKE_CHECK=1). With "memory" as the third argument the Mali's model runs out of memory
 * after 0, 1, 2 ... buffers: work may be left out then, but nothing may crash, and what follows has to be drawn.
 *   empty_slots_test LIBHAKIOSAIR SOURCE.metal [memory]
 */
#import <Metal/Metal.h>
#include <dlfcn.h>
#include "air_metal.h"

@interface NSObject (empty_slots_test)
- (id)bitcodeData;
@end

#define USE(name) __typeof__(&name) p_##name = (__typeof__(&name))dlsym(lib, #name)
#define CHECK(x) do { if (!(x)) { printf("FAIL line %d: %s: %s\n", __LINE__, #x, why); return 1; } } while (0)

int
main(int argc, char **argv)
{
	@autoreleasepool {
		char why[512] = "";
		void *lib = argc > 2 ? dlopen(argv[1], RTLD_NOW) : NULL;
		id<MTLDevice> gpu = MTLCreateSystemDefaultDevice();
		const bool fake = getenv("B2L_METAL_FAKE") != NULL, memory = argc > 3;

		CHECK(lib);
		if (!gpu) {
			puts("SKIPPED: no Metal device");
			return 77;
		}
		USE(rwa_device_open); USE(rwa_compute_create); USE(rwa_buffer_create); USE(rwa_buffer_map); USE(rwa_buffer_destroy);
		USE(rwa_dispatch_threads); USE(rwa_finish); USE(rwa_texture_create); USE(rwa_texture_write); USE(rwa_texture_read);
		USE(rwa_sampler_create); USE(rwa_render_create); USE(rwa_render_draw);
		NSError *error = nil;
		id<MTLLibrary> library = [gpu newLibraryWithSource:
		    [NSString stringWithContentsOfFile:@(argv[2]) encoding:NSUTF8StringEncoding error:nil] options:nil error:&error];
		if (!library) {
			puts(error.description.UTF8String);
			return 1;
		}
		NSData *(^code)(NSString *) = ^(NSString *name) { return (NSData *)[(id)[library newFunctionWithName:name] bitcodeData]; };
		struct rwa_device *dev = p_rwa_device_open(why, sizeof why);
		CHECK(dev);

		const unsigned zero[3] = { 0 }, one[3] = { 1, 1, 1 };
		const struct rwa_texture_shape small = { .pixel_format = 125, .type = 2, .width = 1, .height = 1, .depth = 1,
		    .array_length = 1, .mip_levels = 1, .sample_count = 1, .usage = 1 };
		const struct rwa_texture_shape target = { .pixel_format = 125, .type = 2, .width = 64, .height = 64, .depth = 1,
		    .array_length = 1, .mip_levels = 1, .sample_count = 1, .usage = 5 };
		struct rwa_texture *there = p_rwa_texture_create(dev, &small, why, sizeof why);
		struct rwa_buffer *out = p_rwa_buffer_create(dev, 64, why, sizeof why);
		const struct rwa_sampler_state ss = { .max_anisotropy = 1, .normalized_coordinates = 1, .lod_max = 1000 };
		struct rwa_sampler *sampler = p_rwa_sampler_create(dev, &ss, why, sizeof why);
		CHECK(there && out && sampler);
		CHECK(p_rwa_texture_write(there, 0, 0, zero, one, (float[4]){ 1, 2, 3, 4 }, 16, why, sizeof why) == 0);

		struct rwa_compute_info ci = { 0 };
		NSData *kc = code(@"fetch_and_sample"), *vc = code(@"corners"), *bc = code(@"both"), *pc = code(@"plain");
		struct rwa_compute *kernel = p_rwa_compute_create(dev, kc.bytes, kc.length, "fetch_and_sample", &ci, why, sizeof why);
		CHECK(kernel);
		const struct rwa_render_shape shape = { .color_format = { 125 }, .color_count = 1 };
		struct rwa_render_info ri[2];
		memset(ri, 0, sizeof ri);
		struct rwa_render *render[2] = {
			p_rwa_render_create(dev, vc.bytes, vc.length, "corners", pc.bytes, pc.length, "plain", &shape, &ri[0], why, sizeof why),
			p_rwa_render_create(dev, vc.bytes, vc.length, "corners", bc.bytes, bc.length, "both", &shape, &ri[1], why, sizeof why),
		};
		CHECK(render[0] && render[1]);

		struct rwa_texture *textures[2] = { NULL, there };
		struct rwa_sampler *samplers[2] = { NULL, sampler };
		const struct rwa_bindings both = { .buffers = &out, .buffer_count = 1, .textures = textures, .texture_count = 2,
		    .samplers = samplers, .sampler_count = 2 };
		const struct rwa_bindings alone = { .textures = &there, .texture_count = 1 };
		const float clear[4] = { 0 };
		unsigned wrong = 0, left_out = 0;

		for (int room = memory ? 0 : -1; room < (memory ? 40 : 0); room++) {
			if (memory) {	/* empty the cache of idle buffers first, or it would supply them */
				setenv("B2L_DRM_FAKE_CREATES", "0", 1);
				CHECK(!p_rwa_buffer_create(dev, 64 << 20, why, sizeof why));
				setenv("B2L_DRM_FAKE_CREATES", [NSString stringWithFormat:@"%d", room].UTF8String, 1);
				struct rwa_texture *t = p_rwa_texture_create(dev, &target, why, sizeof why);
				for (unsigned k = 0; t && k < 4; k++) {
					const struct rwa_draw draw = { .color = &t, .color_count = 1, .clear_color = clear, .primitive = 4,
					    .vertex_count = 4, .fragment = k & 1 ? both : alone };
					left_out += p_rwa_render_draw(render[k & 1], &draw, why, sizeof why) != 0;
				}
				left_out += !t;
				left_out += p_rwa_dispatch_threads(kernel, &both, NULL, 0, one, one, why, sizeof why) != 0;
				p_rwa_finish(dev, why, sizeof why);
				unsetenv("B2L_DRM_FAKE_CREATES");
			}
			/* and with memory: everything works */
			memset(p_rwa_buffer_map(out), 0, 64);
			CHECK(p_rwa_dispatch_threads(kernel, &both, NULL, 0, one, one, why, sizeof why) == 0);
			CHECK(p_rwa_finish(dev, why, sizeof why) == 0);
			const float *got = p_rwa_buffer_map(out);
			for (unsigned i = 0; !fake && i < 8; i++)
				if (got[i] != (i < 4 ? 0 : i - 3) && i != 3 && wrong++ < 12)	/* a missing texture's alpha is anyone's */
					printf("FAIL kernel value %u: %g\n", i, got[i]);
			struct rwa_texture *t = p_rwa_texture_create(dev, &target, why, sizeof why);
			CHECK(t);
			for (unsigned k = 0; k < 3; k++) {	/* the shader changes and the target stays: one batch, one after the other */
				const struct rwa_draw draw = { .color = &t, .color_count = 1, .clear_color = clear, .primitive = 4,
				    .vertex_count = 4, .fragment = k & 1 ? both : alone };
				CHECK(p_rwa_render_draw(render[k & 1], &draw, why, sizeof why) == 0);
				if (fake)
					continue;
				static float px[64 * 64 * 4];
				CHECK(p_rwa_finish(dev, why, sizeof why) == 0);
				CHECK(p_rwa_texture_read(t, 0, 0, zero, (unsigned[3]){ 64, 64, 1 }, px, 64 * 16, why, sizeof why) == 0);
				for (unsigned i = 0; i < 64 * 64 * 4; i++)
					if (px[i] != 1 + i % 4 && wrong++ < 12)
						printf("FAIL draw %u value %u: %g\n", k, i, px[i]);
			}
			CHECK(p_rwa_finish(dev, why, sizeof why) == 0);
		}
		if (wrong)
			return 1;
		printf("PASS, %u calls refused for want of memory\n", left_out);
		return 0;
	}
}
