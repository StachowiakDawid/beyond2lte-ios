/* SPDX-License-Identifier: BSD-2-Clause */
/*
 * Grids that do not divide into their threadgroups, run by Metal on this Mac and by the
 * library: the same threads run, and each is told the same. B2L_METAL_FAKE: compile and
 * submit only.
 *   partial_groups_test LIBHAKIOSAIR SOURCE.metal
 */
#import <Metal/Metal.h>
#include <dlfcn.h>
#include "air_metal.h"

@interface NSObject (partial_groups_test)
- (id)bitcodeData;
@end

#define USE(name) __typeof__(&name) p_##name = (__typeof__(&name))dlsym(lib, #name)
#define CHECK(x) do { if (!(x)) { printf("FAIL line %d: %s: %s\n", __LINE__, #x, why); return 1; } } while (0)

static const unsigned group[3] = { 8, 4, 2 };
static const unsigned grids[][3] = {
	{ 16, 8, 2 }, { 17, 8, 2 }, { 16, 9, 2 }, { 16, 8, 3 }, { 15, 7, 1 }, { 1, 1, 1 }, { 3, 1, 1 }, { 23, 13, 5 },
};

int
main(int argc, char **argv)
{
	@autoreleasepool {
		char why[512] = "";
		void *lib = argc > 2 ? dlopen(argv[1], RTLD_NOW) : NULL;
		id<MTLDevice> gpu = MTLCreateSystemDefaultDevice();
		bool fake = getenv("B2L_METAL_FAKE") != NULL;

		CHECK(lib);
		if (!gpu || ![gpu supportsFamily:MTLGPUFamilyApple4]) {
			puts("SKIPPED: no Metal device with non-uniform threadgroups");
			return 77;
		}
		USE(rwa_device_open); USE(rwa_compute_create); USE(rwa_buffer_create); USE(rwa_buffer_map);
		USE(rwa_dispatch_threads); USE(rwa_finish);
		CHECK(p_rwa_dispatch_threads);

		NSError *error = nil;
		id<MTLLibrary> library = [gpu newLibraryWithSource:
		    [NSString stringWithContentsOfFile:@(argv[2]) encoding:NSUTF8StringEncoding error:nil]
		    options:nil error:&error];
		id<MTLFunction> f = [library newFunctionWithName:@"partial_groups"];
		id<MTLComputePipelineState> pipeline = f ? [gpu newComputePipelineStateWithFunction:f error:&error] : nil;
		if (!pipeline) {
			puts(error.description.UTF8String);
			return 1;
		}
		struct rwa_device *dev = p_rwa_device_open(why, sizeof why);
		CHECK(dev);
		struct rwa_compute_info info = { 0 };
		NSData *air = [(id)f bitcodeData];
		struct rwa_compute *k = p_rwa_compute_create(dev, air.bytes, air.length, "partial_groups", &info, why, sizeof why);
		CHECK(k);

		id<MTLCommandQueue> queue = [gpu newCommandQueue];
		unsigned wrong = 0, threads = 0;
		for (unsigned pass = 0; pass < 2; pass++)   /* the second time from the kept variants */
		for (unsigned g = 0; g < sizeof grids / sizeof *grids; g++) {
			const unsigned *n = grids[g];
			size_t rows = 1;
			for (unsigned i = 0; i < 3; i++)
				rows *= (n[i] + group[i] - 1) / group[i] * group[i];
			size_t bytes = rows * 80;

			id<MTLBuffer> out = [gpu newBufferWithLength:bytes options:MTLResourceStorageModeShared];
			id<MTLBuffer> runs = [gpu newBufferWithLength:4 options:MTLResourceStorageModeShared];
			memset(out.contents, 0x5a, bytes);
			id<MTLCommandBuffer> commands = [queue commandBuffer];
			id<MTLComputeCommandEncoder> e = [commands computeCommandEncoder];
			[e setComputePipelineState:pipeline];
			[e setBuffer:out offset:0 atIndex:0];
			[e setBuffer:runs offset:0 atIndex:1];
			[e dispatchThreads:MTLSizeMake(n[0], n[1], n[2]) threadsPerThreadgroup:MTLSizeMake(group[0], group[1], group[2])];
			[e endEncoding];
			[commands commit];
			[commands waitUntilCompleted];

			struct rwa_buffer *b[2] = { p_rwa_buffer_create(dev, bytes, why, sizeof why),
			    p_rwa_buffer_create(dev, 4, why, sizeof why) };
			CHECK(b[0] && b[1]);
			memset(p_rwa_buffer_map(b[0]), 0x5a, bytes);
			memset(p_rwa_buffer_map(b[1]), 0, 4);
			const struct rwa_bindings bind = { .buffers = b, .buffer_count = 2 };
			CHECK(p_rwa_dispatch_threads(k, &bind, NULL, 0, n, group, why, sizeof why) == 0);
			CHECK(p_rwa_finish(dev, why, sizeof why) == 0);
			if (fake)
				continue;

			const uint32_t *metal = out.contents, *ours = p_rwa_buffer_map(b[0]);
			uint32_t ran = *(const uint32_t *)p_rwa_buffer_map(b[1]), should = *(const uint32_t *)runs.contents;
			CHECK(should == n[0] * n[1] * n[2]);
			threads += ran;
			if (ran != should && ++wrong)
				printf("FAIL grid %ux%ux%u: %u threads ran, Metal runs %u\n", n[0], n[1], n[2], ran, should);
			for (size_t i = 0; i < bytes / 4; i++)
				if (metal[i] != ours[i] && wrong++ < 12)
					printf("FAIL grid %ux%ux%u row %zu word %zu: %u, Metal has %u\n", n[0], n[1], n[2],
					       i / 20, i % 20, ours[i], metal[i]);
		}

		/* a barrier: whole groups run, a partial one is refused by name */
		air = [(id)[library newFunctionWithName:@"waits"] bitcodeData];
		void (*memory)(struct rwa_compute *, unsigned) = dlsym(lib, "rwa_set_threadgroup_memory");
		k = p_rwa_compute_create(dev, air.bytes, air.length, "waits", &info, why, sizeof why);
		CHECK(k && memory);
		struct rwa_buffer *b = p_rwa_buffer_create(dev, 256, why, sizeof why);
		const struct rwa_bindings bind = { .buffers = &b, .buffer_count = 1 };
		const unsigned eight[3] = { 8, 1, 1 }, whole[3] = { 16, 1, 1 }, part[3] = { 17, 1, 1 };
		memory(k, 32);
		CHECK(p_rwa_dispatch_threads(k, &bind, NULL, 0, whole, eight, why, sizeof why) == 0);
		CHECK(p_rwa_dispatch_threads(k, &bind, NULL, 0, part, eight, why, sizeof why) != 0 && strstr(why, "barrier"));

		/* a barrier of the SIMD group: a partial group runs too */
		air = [(id)[library newFunctionWithName:@"in_step"] bitcodeData];
		k = p_rwa_compute_create(dev, air.bytes, air.length, "in_step", &info, why, sizeof why);
		CHECK(k);
		memset(p_rwa_buffer_map(b), 0, 256);
		CHECK(p_rwa_dispatch_threads(k, &bind, NULL, 0, part, eight, why, sizeof why) == 0);
		CHECK(p_rwa_finish(dev, why, sizeof why) == 0);
		for (unsigned i = 0; !fake && i < 64; i++) {
			uint32_t v = ((const uint32_t *)p_rwa_buffer_map(b))[i], should = i < part[0] ? i * 3 + 6 : 0;

			if (v != should && ++wrong)
				printf("FAIL in_step thread %u: %u instead of %u\n", i, v, should);
		}

		if (fake) {
			puts("PASS compiled and submitted");
			return 0;
		}
		printf("%s %u threads in %zu grids, %u wrong\n", wrong ? "FAIL" : "PASS", threads, 2 * sizeof grids / sizeof *grids, wrong);
		return wrong != 0;
	}
}
