/* SPDX-License-Identifier: BSD-2-Clause */
/*
 * A kernel with threadgroup memory: two dispatches in one batch, the second with more
 * memory than the first. On softpipe every value is checked; with B2L_METAL_FAKE the grid
 * is VideoToolbox's (2x1452 groups, 16 KiB each) and the jobs are only built.
 *   shared_memory_test LIBHAKIOSAIR SOURCE.metal
 */
#import <Metal/Metal.h>
#include <dlfcn.h>
#include "air_metal.h"

@interface NSObject (shared_memory_test)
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
		USE(rwa_device_open); USE(rwa_compute_create); USE(rwa_buffer_create); USE(rwa_buffer_map);
		USE(rwa_dispatch); USE(rwa_finish);
		void (*memory)(struct rwa_compute *, unsigned) = dlsym(lib, "rwa_set_threadgroup_memory");
		CHECK(memory);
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
		struct rwa_compute_info info = { 0 };
		NSData *air = [(id)[library newFunctionWithName:@"mirror"] bitcodeData];
		struct rwa_compute *k = p_rwa_compute_create(dev, air.bytes, air.length, "mirror", &info, why, sizeof why);
		CHECK(k);
		const unsigned size[2][3] = { { 16, 1, 1 }, { 128, 1, 1 } }, bytes[2] = { 16 * 16, fake ? 16384 : 128 * 16 };
		const unsigned groups[3] = { 2, fake ? 1452 : 9, 1 };
		struct rwa_buffer *out[2];

		for (unsigned i = 0; i < 2; i++) {
			CHECK((out[i] = p_rwa_buffer_create(dev, (size_t)size[i][0] * groups[0] * groups[1] * 4, why, sizeof why)));
			const struct rwa_bindings bind = { .buffers = &out[i], .buffer_count = 1 };
			memory(k, bytes[i]);
			CHECK(p_rwa_dispatch(k, &bind, groups, size[i], why, sizeof why) == 0);
		}
		CHECK(p_rwa_finish(dev, why, sizeof why) == 0);
		for (unsigned i = 0; i < 2 && !fake; i++) {
			const unsigned *got = p_rwa_buffer_map(out[i]), n = size[i][0];
			for (unsigned t = 0; t < n * groups[0] * groups[1]; t++)
				CHECK(got[t] == t / n * n + n - 1 - t % n);
		}
		/* Without a length: runs when the variant leaves the buffer alone, refused when it does not. */
		for (int uses = 0; uses < 2 && !getenv("ONLY_MIRROR"); uses++) {
			MTLFunctionConstantValues *v = [MTLFunctionConstantValues new];
			bool on = uses;
			[v setConstantValue:&on type:MTLDataTypeBool atIndex:66];
			NSData *b = [(id)[library newFunctionWithName:@"maybe" constantValues:v error:nil] bitcodeData];
			struct rwa_compute *m = p_rwa_compute_create(dev, b.bytes, b.length, "maybe", &info, why, sizeof why);
			CHECK(m);
			const struct rwa_bindings bind = { .buffers = &out[0], .buffer_count = 1 };
			if (!fake)
				memset(p_rwa_buffer_map(out[0]), 0, (size_t)size[0][0] * groups[0] * groups[1] * 4);
			int rc = p_rwa_dispatch(m, &bind, groups, size[0], why, sizeof why);
			CHECK(uses ? rc != 0 && strstr(why, "none was given") : rc == 0);
			if (uses) {   /* and the same pipeline works once it has one */
				memory(m, bytes[0]);
				CHECK(p_rwa_dispatch(m, &bind, groups, size[0], why, sizeof why) == 0);
			}
			CHECK(p_rwa_finish(dev, why, sizeof why) == 0);
			const unsigned *got = p_rwa_buffer_map(out[0]), n = size[0][0];
			for (unsigned t = 0; t < n * groups[0] * groups[1] && !fake; t++)
				CHECK(got[t] == t / n * n + n - 1 - t % n);
		}
		puts(fake ? "PASS built and submitted" : "PASS every thread");
		return 0;
	}
}
