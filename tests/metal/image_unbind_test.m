/* SPDX-License-Identifier: BSD-2-Clause */
/*
 * A kernel that writes three textures, then one that writes a single texture: nothing of
 * the first may be left bound for the second (B2L_METAL_FAKE: compile and submit only).
 *   image_unbind_test LIBHAKIOSAIR SOURCE.metal
 */
#import <Metal/Metal.h>
#include <dlfcn.h>
#include "air_metal.h"

@interface NSObject (image_unbind_test)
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
		bool fake = getenv("B2L_METAL_FAKE") != NULL;

		CHECK(lib);
		if (!gpu) {
			puts("SKIPPED: no Metal device");
			return 77;
		}
		USE(rwa_device_open); USE(rwa_compute_create); USE(rwa_texture_create); USE(rwa_texture_destroy);
		USE(rwa_texture_read); USE(rwa_dispatch); USE(rwa_finish);
		NSError *error = nil;
		id<MTLLibrary> library = [gpu newLibraryWithSource:
		    [NSString stringWithContentsOfFile:@(argv[2]) encoding:NSUTF8StringEncoding error:nil]
		    options:nil error:&error];
		if (!library) {
			puts(error.description.UTF8String);
			return 1;
		}
		struct rwa_device *dev = p_rwa_device_open(why, sizeof why);
		CHECK(dev);
		struct rwa_compute *k[2];
		const char *names[2] = { "three_images", "one_image" };
		for (unsigned i = 0; i < 2; i++) {
			struct rwa_compute_info info = { 0 };
			NSData *air = [(id)[library newFunctionWithName:@(names[i])] bitcodeData];
			k[i] = p_rwa_compute_create(dev, air.bytes, air.length, names[i], &info, why, sizeof why);
			CHECK(k[i]);
		}
		const struct rwa_texture_shape shape = { .pixel_format = 125, .type = 2, .width = 8, .height = 8, .depth = 1,
		    .array_length = 1, .mip_levels = 1, .sample_count = 1, .usage = 3 };
		const unsigned groups[3] = { 8, 8, 1 }, one[3] = { 1, 1, 1 }, origin[3] = { 0, 0, 0 }, ext[3] = { 8, 8, 1 };

		for (unsigned pass = 0; pass < 4; pass++) {
			struct rwa_texture *t[3];
			float px[8 * 8 * 4];
			for (unsigned i = 0; i < 3; i++)
				CHECK((t[i] = p_rwa_texture_create(dev, &shape, why, sizeof why)));
			const struct rwa_bindings all = { .textures = t, .texture_count = 3 };
			const struct rwa_bindings first = { .textures = t, .texture_count = 1 };
			CHECK(p_rwa_dispatch(k[0], &all, groups, one, why, sizeof why) == 0);
			CHECK(p_rwa_dispatch(k[1], &first, groups, one, why, sizeof why) == 0);
			CHECK(p_rwa_finish(dev, why, sizeof why) == 0);
			for (unsigned i = 0; i < 3 && !fake; i++) {
				CHECK(p_rwa_texture_read(t[i], 0, 0, origin, ext, px, 0, why, sizeof why) == 0);
				for (unsigned p = 0; p < 8 * 8 * 4; p++)
					CHECK(px[p] == (i ? i + 1.0f : 4.0f));
			}
			for (unsigned i = 0; i < 3; i++)
				p_rwa_texture_destroy(t[i]);
		}
		puts(fake ? "PASS compiled and submitted" : "PASS every texel");
		return 0;
	}
}
