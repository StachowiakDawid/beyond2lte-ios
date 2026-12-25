/* SPDX-License-Identifier: BSD-2-Clause */
/*
 * The kernels of functions.metal on this Mac's own GPU and through libhakiosair: the same
 * words must come out of both. With B2L_METAL_FAKE they are only compiled and submitted.
 *   functions_test LIBHAKIOSAIR SOURCE.metal
 */
#import <Metal/Metal.h>
#include <dlfcn.h>
#include "air_metal.h"

@interface NSObject (functions_test)
- (id)bitcodeData;
@end

#define USE(name) __typeof__(&name) p_##name = (__typeof__(&name))dlsym(lib, #name)
#define CHECK(x) do { if (!(x)) { printf("FAIL line %d: %s: %s\n", __LINE__, #x, why); return 1; } } while (0)
#define N 84u	/* every pair of a palette's entry and a seed */
#define BUFFERS 3u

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
		USE(rwa_dispatch); USE(rwa_finish); USE(rwa_texture_create); USE(rwa_texture_write); USE(rwa_sampler_create);
		NSError *error = nil;
		MTLCompileOptions *options = [MTLCompileOptions new];
		options.preprocessorMacros = @{ @"WIDE" : fake ? @0 : @1 };
		id<MTLLibrary> library = [gpu newLibraryWithSource:
		    [NSString stringWithContentsOfFile:@(argv[2]) encoding:NSUTF8StringEncoding error:nil]
		    options:options error:&error];
		if (!library) {
			puts(error.description.UTF8String);
			return 1;
		}
		struct rwa_device *dev = p_rwa_device_open(why, sizeof why);
		CHECK(dev);

		/* two textures of 4x4 floats, the program's own at 3 and the kernel's at 0 */
		float texels[2][16][4];
		for (unsigned i = 0; i < 128; i++)
			texels[i / 64][i / 4 % 16][i % 4] = i * 0.25f + 1;
		const unsigned slot[2] = { 3, 0 };
		id<MTLTexture> theirs[2];
		struct rwa_texture *textures[4] = { NULL };
		MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA32Float
		    width:4 height:4 mipmapped:NO];
		const struct rwa_texture_shape ts = { .pixel_format = 125, .type = 2, .width = 4, .height = 4, .depth = 1,
		    .array_length = 1, .mip_levels = 1, .sample_count = 1, .usage = 1 };
		for (unsigned t = 0; t < 2; t++) {
			const unsigned origin[3] = { 0, 0, 0 }, extent[3] = { 4, 4, 1 };
			theirs[t] = [gpu newTextureWithDescriptor:td];
			[theirs[t] replaceRegion:MTLRegionMake2D(0, 0, 4, 4) mipmapLevel:0 withBytes:texels[t] bytesPerRow:64];
			CHECK((textures[slot[t]] = p_rwa_texture_create(dev, &ts, why, sizeof why)));
			CHECK(p_rwa_texture_write(textures[slot[t]], 0, 0, origin, extent, texels[t], 64, why, sizeof why) == 0);
		}
		id<MTLSamplerState> their_sampler = [gpu newSamplerStateWithDescriptor:[MTLSamplerDescriptor new]];
		const struct rwa_sampler_state ss = { .max_anisotropy = 1, .normalized_coordinates = 1, .lod_max = 1000 };
		struct rwa_sampler *samplers[4] = { NULL };
		CHECK((samplers[3] = p_rwa_sampler_create(dev, &ss, why, sizeof why)));

		id<MTLCommandQueue> queue = [gpu newCommandQueue];
		unsigned kernels = 0;
		for (NSString *name in @[ @"whole", @"table", @"shorts", @"palettes", @"scoped" ]) {
			id<MTLFunction> function = [library newFunctionWithName:name];
			NSData *air = [(id)function bitcodeData];
			struct rwa_compute_info info = { 0 };
			struct rwa_compute *k = p_rwa_compute_create(dev, air.bytes, air.length, name.UTF8String, &info, why,
			    sizeof why);
			CHECK(k);
			id<MTLComputePipelineState> pipe = [gpu newComputePipelineStateWithFunction:function error:&error];
			CHECK(pipe);
			id<MTLCommandBuffer> cb = [queue commandBuffer];
			id<MTLComputeCommandEncoder> e = [cb computeCommandEncoder];
			[e setComputePipelineState:pipe];
			id<MTLBuffer> want[BUFFERS];
			struct rwa_buffer *got[BUFFERS];
			const size_t bytes = N * 32;
			for (unsigned b = 0; b < BUFFERS; b++) {
				want[b] = [gpu newBufferWithLength:bytes options:MTLResourceStorageModeShared];
				CHECK((got[b] = p_rwa_buffer_create(dev, bytes, why, sizeof why)));
				unsigned *w = want[b].contents;
				for (unsigned i = 0; i < bytes / 4; i++)
					w[i] = b == 1 ? i * 2654435761u >> 7 : 0;
				if (!fake)
					memcpy(p_rwa_buffer_map(got[b]), w, bytes);
				[e setBuffer:want[b] offset:0 atIndex:b];
			}
			for (unsigned t = 0; t < 2; t++)
				[e setTexture:theirs[t] atIndex:slot[t]];
			[e setSamplerState:their_sampler atIndex:3];
			[e dispatchThreads:MTLSizeMake(N, 1, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
			[e endEncoding];
			[cb commit];
			[cb waitUntilCompleted];
			CHECK(cb.status == MTLCommandBufferStatusCompleted);

			const struct rwa_bindings bind = { .buffers = got, .buffer_count = BUFFERS, .textures = textures,
			    .texture_count = 4, .samplers = samplers, .sampler_count = 4 };
			const unsigned groups[3] = { N, 1, 1 }, one[3] = { 1, 1, 1 };
			CHECK(p_rwa_dispatch(k, &bind, groups, one, why, sizeof why) == 0);
			CHECK(p_rwa_finish(dev, why, sizeof why) == 0);
			for (unsigned b = 0; b < BUFFERS && !fake; b++) {
				const unsigned *w = want[b].contents, *g = p_rwa_buffer_map(got[b]);
				for (unsigned i = 0; i < bytes / 4; i++)
					if (w[i] != g[i]) {
						printf("FAIL %s: buffer %u thread %u word %u is %#x, Metal has %#x\n", name.UTF8String,
						    b, i / 8, i % 8, g[i], w[i]);
						return 1;
					}
			}
			kernels++;
		}
		printf("PASS %u kernels%s\n", kernels, fake ? " built and submitted" : ", every word as Metal has it");
		return 0;
	}
}
