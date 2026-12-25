/* SPDX-License-Identifier: BSD-2-Clause */
/*
 * pointer_struct.metal run by Metal on this Mac and by the library, on the same textures,
 * samplers and transforms: every float must be the same. Nearest filtering and texel
 * centres, so there is no rounding to allow for. B2L_METAL_FAKE: compile and submit only.
 *   pointer_struct_test LIBHAKIOSAIR SOURCE.metal
 */
#import <Metal/Metal.h>
#include <dlfcn.h>
#include "air_metal.h"

@interface NSObject (pointer_struct_test)
- (id)bitcodeData;
@end

#define N 8u
#define USE(name) __typeof__(&name) p_##name = (__typeof__(&name))dlsym(lib, #name)
#define CHECK(x) do { if (!(x)) { printf("FAIL line %d: %s: %s\n", __LINE__, #x, why); return 1; } } while (0)

/* float3x3 as MSL has it, column by column: one that turns by a quarter, one that moves */
static const float transforms[2][12] = {
	{ 1, 0, 0, 0,   0, 1, 0, 0,   0.375f, 0, 1, 0 },
	{ 0, -1, 0, 0,  1, 0, 0, 0,   0, 1, 1, 0 },
};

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
		USE(rwa_device_open); USE(rwa_compute_create); USE(rwa_texture_create); USE(rwa_texture_write);
		USE(rwa_sampler_create); USE(rwa_buffer_create); USE(rwa_buffer_map); USE(rwa_dispatch); USE(rwa_finish);

		NSError *error = nil;
		id<MTLLibrary> library = [gpu newLibraryWithSource:
		    [NSString stringWithContentsOfFile:@(argv[2]) encoding:NSUTF8StringEncoding error:nil]
		    options:nil error:&error];
		id<MTLFunction> f = [library newFunctionWithName:@"pointer_struct"];
		id<MTLComputePipelineState> pipeline = f ? [gpu newComputePipelineStateWithFunction:f error:&error] : nil;
		if (!pipeline) {
			puts(error.description.UTF8String);
			return 1;
		}
		NSData *air = [(id)f bitcodeData];
		struct rwa_device *dev = p_rwa_device_open(why, sizeof why);
		CHECK(dev);
		struct rwa_compute_info info = { 0 };
		struct rwa_compute *k = p_rwa_compute_create(dev, air.bytes, air.length, "pointer_struct", &info, why, sizeof why);
		CHECK(k);

		static float texels[2][N * N * 4];
		id<MTLTexture> mt[2];
		id<MTLSamplerState> ms[2];
		struct rwa_texture *rt[2];
		struct rwa_sampler *rs[2];
		for (unsigned i = 0; i < 2; i++) {
			for (unsigned p = 0; p < N * N * 4; p++)
				texels[i][p] = (float)((i + 1) * 1024 + p);
			MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:
			    MTLPixelFormatRGBA32Float width:N height:N mipmapped:NO];
			mt[i] = [gpu newTextureWithDescriptor:d];
			[mt[i] replaceRegion:MTLRegionMake2D(0, 0, N, N) mipmapLevel:0 withBytes:texels[i] bytesPerRow:N * 16];
			const struct rwa_texture_shape shape = { .pixel_format = MTLPixelFormatRGBA32Float, .type = 2,
			    .width = N, .height = N, .depth = 1, .array_length = 1, .mip_levels = 1, .sample_count = 1, .usage = 1 };
			const unsigned origin[3] = { 0, 0, 0 }, size[3] = { N, N, 1 };
			rt[i] = p_rwa_texture_create(dev, &shape, why, sizeof why);
			CHECK(rt[i]);
			CHECK(p_rwa_texture_write(rt[i], 0, 0, origin, size, texels[i], 0, why, sizeof why) == 0);

			MTLSamplerAddressMode mode = i ? MTLSamplerAddressModeRepeat : MTLSamplerAddressModeClampToEdge;
			MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
			sd.sAddressMode = sd.tAddressMode = mode;
			ms[i] = [gpu newSamplerStateWithDescriptor:sd];
			const struct rwa_sampler_state state = { .address = { (unsigned)mode, (unsigned)mode, (unsigned)mode },
			    .max_anisotropy = 1, .normalized_coordinates = 1, .lod_max = 1000 };
			rs[i] = p_rwa_sampler_create(dev, &state, why, sizeof why);
			CHECK(rs[i]);
		}

		id<MTLBuffer> out = [gpu newBufferWithLength:N * N * 16 options:MTLResourceStorageModeShared];
		id<MTLCommandBuffer> commands = [[gpu newCommandQueue] commandBuffer];
		id<MTLComputeCommandEncoder> e = [commands computeCommandEncoder];
		[e setComputePipelineState:pipeline];
		[e setTextures:mt withRange:NSMakeRange(0, 2)];
		[e setSamplerStates:ms withRange:NSMakeRange(0, 2)];
		[e setBytes:transforms length:sizeof transforms atIndex:0];
		[e setBuffer:out offset:0 atIndex:1];
		[e dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(N, N, 1)];
		[e endEncoding];
		[commands commit];
		[commands waitUntilCompleted];

		struct rwa_buffer *b[2] = { p_rwa_buffer_create(dev, 256, why, sizeof why),
		    p_rwa_buffer_create(dev, N * N * 16, why, sizeof why) };
		CHECK(b[0] && b[1]);
		memcpy(p_rwa_buffer_map(b[0]), transforms, sizeof transforms);
		memset(p_rwa_buffer_map(b[1]), 0x5a, N * N * 16);
		const struct rwa_bindings bind = { .buffers = b, .buffer_count = 2, .textures = rt, .texture_count = 2,
		    .samplers = rs, .sampler_count = 2 };
		const unsigned one[3] = { 1, 1, 1 }, group[3] = { N, N, 1 };
		CHECK(p_rwa_dispatch(k, &bind, one, group, why, sizeof why) == 0);
		CHECK(p_rwa_finish(dev, why, sizeof why) == 0);
		if (getenv("B2L_METAL_FAKE")) {
			puts("PASS compiled and submitted");
			return 0;
		}

		const float *metal = out.contents, *ours = p_rwa_buffer_map(b[1]);
		unsigned wrong = 0, different = 0;
		for (unsigned i = 0; i < N * N * 4; i++) {
			different += i && metal[i] != metal[0];
			if (metal[i] != ours[i] && wrong++ < 8)
				printf("FAIL thread %u,%u component %u: %g, Metal has %g\n", i / 4 % N, i / 4 / N, i % 4,
				       (double)ours[i], (double)metal[i]);
		}
		printf("%s %u floats, %u wrong\n", wrong || !different ? "FAIL" : "PASS", N * N * 4, wrong);
		return wrong || !different;
	}
}
