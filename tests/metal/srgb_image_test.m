/* SPDX-License-Identifier: BSD-2-Clause */
/*
 * What a kernel writes into an sRGB texture, by Metal on this Mac and by the library: the same
 * bytes, one apart at most, for each pair of an sRGB and a linear texture. B2L_METAL_FAKE:
 * compile and submit only. FORMAT0 FORMAT1 are the two textures' pixel formats.
 *   srgb_image_test LIBHAKIOSAIR SOURCE.metal FORMAT0 FORMAT1
 */
#import <Metal/Metal.h>
#include <dlfcn.h>
#include "air_metal.h"

@interface NSObject (srgb_image_test)
- (id)bitcodeData;
@end

#define N 16u
#define USE(name) __typeof__(&name) p_##name = (__typeof__(&name))dlsym(lib, #name)
#define CHECK(x) do { if (!(x)) { printf("FAIL line %d: %s: %s\n", __LINE__, #x, why); return 1; } } while (0)

int
main(int argc, char **argv)
{
	@autoreleasepool {
		char why[512] = "";
		void *lib = argc > 4 ? dlopen(argv[1], RTLD_NOW) : NULL;
		id<MTLDevice> gpu = MTLCreateSystemDefaultDevice();
		CHECK(lib);
		if (!gpu || ![gpu supportsFamily:MTLGPUFamilyApple4]) {
			puts("SKIPPED: no Metal device that writes sRGB textures");
			return 77;
		}
		USE(rwa_device_open); USE(rwa_compute_create); USE(rwa_buffer_create); USE(rwa_buffer_map);
		USE(rwa_texture_create); USE(rwa_texture_read); USE(rwa_dispatch); USE(rwa_finish);
		NSError *error = nil;
		id<MTLLibrary> library = [gpu newLibraryWithSource:
		    [NSString stringWithContentsOfFile:@(argv[2]) encoding:NSUTF8StringEncoding error:nil]
		    options:nil error:&error];
		id<MTLFunction> f = [library newFunctionWithName:@"srgb_image"];
		id<MTLComputePipelineState> pipeline = f ? [gpu newComputePipelineStateWithFunction:f error:&error] : nil;
		if (!pipeline) {
			puts(error.description.UTF8String);
			return 1;
		}
		struct rwa_device *dev = p_rwa_device_open(why, sizeof why);
		CHECK(dev);
		struct rwa_compute_info info = { 0 };
		NSData *air = [(id)f bitcodeData];
		struct rwa_compute *k = p_rwa_compute_create(dev, air.bytes, air.length, "srgb_image", &info, why, sizeof why);
		CHECK(k);

		const uint32_t lod = 1;
		id<MTLTexture> metal[2];
		struct rwa_texture *ours[2];
		for (unsigned t = 0; t < 2; t++) {
			unsigned format = atoi(argv[3 + t]);
			MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:format
			    width:N height:N mipmapped:t];
			d.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
			d.storageMode = MTLStorageModeShared;
			metal[t] = [gpu newTextureWithDescriptor:d];
			const struct rwa_texture_shape shape = { .pixel_format = format, .type = 2, .width = N, .height = N,
			    .depth = 1, .array_length = 1, .mip_levels = t ? 5 : 1, .sample_count = 1, .usage = 3 };
			ours[t] = p_rwa_texture_create(dev, &shape, why, sizeof why);
			CHECK(metal[t] && ours[t]);
		}
		id<MTLCommandBuffer> commands = [[gpu newCommandQueue] commandBuffer];
		id<MTLComputeCommandEncoder> e = [commands computeCommandEncoder];
		[e setComputePipelineState:pipeline];
		[e setTexture:metal[0] atIndex:0];
		[e setTexture:metal[1] atIndex:1];
		[e setBytes:&lod length:4 atIndex:0];
		[e dispatchThreads:MTLSizeMake(N, N, 1) threadsPerThreadgroup:MTLSizeMake(4, 4, 1)];
		[e endEncoding];
		[commands commit];
		[commands waitUntilCompleted];

		struct rwa_buffer *b = p_rwa_buffer_create(dev, 256, why, sizeof why);
		CHECK(b);
		memcpy(p_rwa_buffer_map(b), &lod, 4);
		const struct rwa_bindings bind = { .buffers = &b, .buffer_count = 1, .textures = ours, .texture_count = 2 };
		const unsigned groups[3] = { N / 4, N / 4, 1 }, four[3] = { 4, 4, 1 }, origin[3] = { 0, 0, 0 };
		CHECK(p_rwa_dispatch(k, &bind, groups, four, why, sizeof why) == 0);
		CHECK(p_rwa_finish(dev, why, sizeof why) == 0);
		if (getenv("B2L_METAL_FAKE")) {
			puts("PASS compiled and submitted");
			return 0;
		}
		for (unsigned t = 0; t < 2; t++) {
			static uint8_t want[N * N * 4], got[N * N * 4];
			unsigned side = t ? N / 2 : N;
			const unsigned extent[3] = { side, side, 1 };
			[metal[t] getBytes:want bytesPerRow:side * 4 fromRegion:MTLRegionMake2D(0, 0, side, side) mipmapLevel:t ? lod : 0];
			CHECK(p_rwa_texture_read(ours[t], t ? lod : 0, 0, origin, extent, got, side * 4, why, sizeof why) == 0);
			for (unsigned i = 0; i < side * side * 4; i++)
				if (abs(want[i] - got[i]) > 1) {
					printf("FAIL texture %u byte %u: %u, Metal has %u\n", t, i, got[i], want[i]);
					return 1;
				}
			CHECK(want[side * 4 * 3 + 4] != 0);
		}
		puts("PASS");
		return 0;
	}
}
