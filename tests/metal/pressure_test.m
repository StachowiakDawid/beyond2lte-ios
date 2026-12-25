/* SPDX-License-Identifier: BSD-2-Clause */
/* pressure.metal compiled for the Mali (B2L_METAL_FAKE).  pressure_test LIBHAKIOSAIR SOURCE.metal */
#import <Metal/Metal.h>
#include <dlfcn.h>
#include "air_metal.h"

@interface NSObject (pressure_test)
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

		CHECK(lib);
		if (!gpu) {
			puts("SKIPPED: no Metal device");
			return 77;
		}
		USE(rwa_device_open); USE(rwa_compute_create); USE(rwa_buffer_create); USE(rwa_texture_create); USE(rwa_dispatch);
		NSError *error = nil;
		id<MTLLibrary> library = [gpu newLibraryWithSource:
		    [NSString stringWithContentsOfFile:@(argv[2]) encoding:NSUTF8StringEncoding error:nil]
		    options:nil error:&error];
		NSData *air = [(id)[library newFunctionWithName:@"pressure"] bitcodeData];
		if (!air) {
			puts(error.description.UTF8String);
			return 1;
		}
		struct rwa_device *dev = p_rwa_device_open(why, sizeof why);
		CHECK(dev);
		struct rwa_compute_info info = { 0 };
		struct rwa_compute *k = p_rwa_compute_create(dev, air.bytes, air.length, "pressure", &info, why, sizeof why);
		CHECK(k);
		const struct rwa_texture_shape shape = { .pixel_format = MTLPixelFormatRGBA32Float, .type = 2, .width = 8,
		    .height = 8, .depth = 1, .array_length = 1, .mip_levels = 1, .sample_count = 1, .usage = 1 };
		struct rwa_texture *t = p_rwa_texture_create(dev, &shape, why, sizeof why);
		struct rwa_buffer *b[2] = { p_rwa_buffer_create(dev, 1024, why, sizeof why),
		    p_rwa_buffer_create(dev, 1024, why, sizeof why) };
		CHECK(t && b[0] && b[1]);
		const struct rwa_bindings bind = { .buffers = b, .buffer_count = 2, .textures = &t, .texture_count = 1 };
		const unsigned one[3] = { 1, 1, 1 }, group[3] = { 8, 8, 1 };
		CHECK(p_rwa_dispatch(k, &bind, one, group, why, sizeof why) == 0);
		puts("PASS");
		return 0;
	}
}
