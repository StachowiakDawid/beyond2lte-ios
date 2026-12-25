/* SPDX-License-Identifier: BSD-2-Clause */
/*
 * Scion's device itself, on the Mac over softpipe:
 *  - memoryless multisample textures of one shape share their memory, get their own when a pass uses two of them, and
 *    every pass is taken;
 *  - a draw the library refuses is left out and the rest of the command buffer runs, with the pass's clear;
 *  - a BGRA surface as words and as groups of four pixels, which is how VideoToolbox copies a picture.
 * B2L_METAL_FAKE: the Mali's compiler and submission without a GPU, so no pixels are looked at; softpipe has no
 * multisampling, so the first point is looked at only there.
 *   driver_test LIBHAKIOSMETAL SOURCE.metal
 */
#import <IOSurface/IOSurfaceObjC.h>
#import <Metal/Metal.h>
#include <dlfcn.h>

@interface NSObject (driver_test)
- (instancetype)initWithAcceleratorPort:(mach_port_t)port;
- (void *)mesaTexture;
- (id<MTLTexture>)newTextureWithDescriptor:(MTLTextureDescriptor *)d iosurface:(IOSurfaceRef)s plane:(NSUInteger)p;
@end

#define CHECK(x) do { if (!(x)) { printf("FAIL line %d: %s\n", __LINE__, #x); return 1; } } while (0)
enum { W = 64, H = 32 };

static id<MTLTexture>
texture(id<MTLDevice> d, MTLPixelFormat format, unsigned samples, MTLStorageMode mode)
{
	MTLTextureDescriptor *t = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:format width:W height:H mipmapped:NO];
	t.usage = MTLTextureUsageRenderTarget | (mode == MTLStorageModeMemoryless ? 0 : MTLTextureUsageShaderRead);
	t.storageMode = mode;
	if (samples > 1) {
		t.textureType = MTLTextureType2DMultisample;
		t.sampleCount = samples;
	}
	return [d newTextureWithDescriptor:t];
}

static id<MTLTexture>
plane(id d, IOSurface *s, NSUInteger p, MTLPixelFormat format, NSUInteger width, NSUInteger height, MTLTextureUsage usage)
{
	MTLTextureDescriptor *t = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:format width:width height:height mipmapped:NO];
	t.usage = usage;
	return [d newTextureWithDescriptor:t iosurface:(__bridge IOSurfaceRef)s plane:p];
}

static id<MTLTexture>
over(id d, IOSurface *s, MTLPixelFormat format, NSUInteger width, NSUInteger height, MTLTextureUsage usage)
{
	return plane(d, s, 0, format, width, height, usage);
}

static MTLRenderPassDescriptor *
pass_over(id<MTLTexture> const __strong *color, id<MTLTexture> const __strong *resolve, unsigned n, id<MTLTexture> depth, float clear)
{
	MTLRenderPassDescriptor *p = [MTLRenderPassDescriptor renderPassDescriptor];
	for (unsigned i = 0; i < n; i++) {
		p.colorAttachments[i].texture = color[i];
		p.colorAttachments[i].loadAction = MTLLoadActionClear;
		p.colorAttachments[i].clearColor = MTLClearColorMake(clear, clear, clear, 1);
		p.colorAttachments[i].storeAction = resolve ? MTLStoreActionMultisampleResolve : MTLStoreActionStore;
		if (resolve)
			p.colorAttachments[i].resolveTexture = resolve[i];
	}
	if (depth) {
		p.depthAttachment.texture = depth;
		p.depthAttachment.loadAction = MTLLoadActionClear;
		p.depthAttachment.storeAction = MTLStoreActionDontCare;
	}
	return p;
}

static uint32_t
middle(id<MTLTexture> t)
{
	uint32_t v = 0;
	[t getBytes:&v bytesPerRow:4 fromRegion:MTLRegionMake2D(W / 2, H / 2, 1, 1) mipmapLevel:0];
	return v;
}

int
main(int argc, char **argv)
{
	@autoreleasepool {
		BOOL fake = getenv("B2L_METAL_FAKE") != NULL;
		id<MTLDevice> mac = MTLCreateSystemDefaultDevice();
		if (!mac) {
			puts("SKIPPED: no Metal device");
			return 77;
		}
		if (argc < 3 || !dlopen(argv[1], RTLD_NOW)) {
			puts(dlerror() ?: "usage");
			return 1;
		}
		id<MTLDevice> d = (id)[[NSClassFromString(@"HakiosMetalDevice") alloc] initWithAcceleratorPort:0];
		CHECK(d);
		NSError *error = nil;
		id<MTLLibrary> lib = [mac newLibraryWithSource:[NSString stringWithContentsOfFile:@(argv[2]) encoding:NSUTF8StringEncoding error:nil]
						       options:nil error:&error];
		CHECK(lib);
		id<MTLCommandQueue> queue = [d newCommandQueue];
		CHECK(queue);

		id<MTLRenderPipelineState> state[2][2] = { { nil } };	/* one or two targets, 1 or 4 samples */
		for (unsigned k = 0; k < 4; k++) {
			MTLRenderPipelineDescriptor *p = [MTLRenderPipelineDescriptor new];
			p.vertexFunction = [lib newFunctionWithName:@"whole"];
			p.fragmentFunction = [lib newFunctionWithName:k & 1 ? @"both" : @"paint"];
			p.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
			if (k & 1)
				p.colorAttachments[1].pixelFormat = MTLPixelFormatRGBA8Unorm;
			p.rasterSampleCount = k & 2 && fake ? 4 : 1;
			if (k == 2)
				p.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
			state[k & 1][k >> 1] = [d newRenderPipelineStateWithDescriptor:p error:&error];
			if (!state[k & 1][k >> 1])
				puts(error.description.UTF8String);
			CHECK(state[k & 1][k >> 1]);
		}

		enum { LOOKS = 6 };	/* six pairs, as the six looks of the Unity wallpaper */
		id<MTLCommandBuffer> cb;
		if (fake) {
			id<MTLTexture> color[LOOKS], depth[LOOKS], out[LOOKS];
			for (unsigned i = 0; i < LOOKS; i++) {
				color[i] = texture(d, MTLPixelFormatRGBA8Unorm, 4, MTLStorageModeMemoryless);
				depth[i] = texture(d, MTLPixelFormatDepth32Float, 4, MTLStorageModeMemoryless);
				out[i] = texture(d, MTLPixelFormatRGBA8Unorm, 1, MTLStorageModeShared);
				CHECK(color[i] && depth[i] && out[i]);
				CHECK([(id)color[i] mesaTexture] == [(id)color[0] mesaTexture]);
				CHECK([(id)depth[i] mesaTexture] == [(id)depth[0] mesaTexture]);
			}
			CHECK([(id)color[0] mesaTexture] != [(id)depth[0] mesaTexture]);
			CHECK([(id)texture(d, MTLPixelFormatRGBA8Unorm, 4, MTLStorageModePrivate) mesaTexture] != [(id)color[0] mesaTexture]);
			cb = [queue commandBuffer];
			for (unsigned i = 0; i < LOOKS; i++) {
				const float c[4] = { i / 5.0f, 1 - i / 5.0f, 0, 1 };
				id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:pass_over(&color[i], &out[i], 1, depth[i], 0)];
				[e setRenderPipelineState:state[0][1]];
				[e setFragmentBytes:c length:16 atIndex:0];
				[e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
				[e endEncoding];
			}
			[cb commit];
			[cb waitUntilCompleted];
			CHECK(cb.status == MTLCommandBufferStatusCompleted);
			/* two of one shape in one pass */
			{
				const float c[4] = { 1, 0, 0.2f, 0.6f };
				cb = [queue commandBuffer];
				id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:pass_over(color, out, 2, nil, 0)];
				CHECK([(id)color[1] mesaTexture] != [(id)color[0] mesaTexture]);
				CHECK([(id)color[2] mesaTexture] == [(id)color[0] mesaTexture]);
				[e setRenderPipelineState:state[1][1]];
				[e setFragmentBytes:c length:16 atIndex:0];
				[e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
				[e endEncoding];
				[cb commit];
				[cb waitUntilCompleted];
				CHECK(cb.status == MTLCommandBufferStatusCompleted);
			}
			/* the owners go in any order, and the memory is there for whoever is left */
			for (unsigned i = 0; i < LOOKS - 1; i++)
				color[i] = depth[i] = nil;
			CHECK([(id)texture(d, MTLPixelFormatRGBA8Unorm, 4, MTLStorageModeMemoryless) mesaTexture] == [(id)color[LOOKS - 1] mesaTexture]);
		}

		/* the Collections wallpaper's tile and picture: a surface 1380 pixels wide in rows of 6144 bytes */
		if (fake) {
			int (*add)(uint32_t, uint64_t) = dlsym(RTLD_DEFAULT, "b2l_drm_fake_add_surface");
			IOSurface *s[2];
			for (unsigned i = 0; i < 2; i++) {
				s[i] = [[IOSurface alloc] initWithProperties:@{ IOSurfacePropertyKeyWidth: i ? @1380 : @512,
				    IOSurfacePropertyKeyHeight: i ? @492 : @512, IOSurfacePropertyKeyBytesPerElement: @4,
				    IOSurfacePropertyKeyBytesPerRow: i ? @6144 : @2048, IOSurfacePropertyKeyPixelFormat: @((unsigned)'BGRA') }];
				CHECK(s[i] && add && add(IOSurfaceGetID((__bridge IOSurfaceRef)s[i]), s[i].allocationSize) == 0);
			}
			id<MTLTexture> from = over(d, s[0], MTLPixelFormatR32Uint, 512, 512, MTLTextureUsageShaderRead);
			id<MTLTexture> to = over(d, s[1], MTLPixelFormatRGBA32Uint, 345, 492, MTLTextureUsageShaderWrite);
			CHECK(from && to && to.width == 345 && to.pixelFormat == MTLPixelFormatRGBA32Uint);
			CHECK(!over(d, s[1], MTLPixelFormatRGBA32Uint, 385, 492, MTLTextureUsageShaderWrite));	/* 6160 bytes a row */
			id<MTLComputePipelineState> copy = [d newComputePipelineStateWithFunction:[lib newFunctionWithName:@"four"] error:&error];
			CHECK(copy);
			cb = [queue commandBuffer];
			id<MTLComputeCommandEncoder> e = [cb computeCommandEncoder];
			[e setComputePipelineState:copy];
			[e setTexture:from atIndex:0];
			[e setTexture:to atIndex:1];
			[e dispatchThreadgroups:MTLSizeMake(16, 64, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
			[e endEncoding];
			[cb commit];
			[cb waitUntilCompleted];
			CHECK(cb.status == MTLCommandBufferStatusCompleted);
		}

		/* a video frame, as QuartzCore samples it: luma and chroma as two textures over one surface */
		if (fake) {
			int (*add)(uint32_t, uint64_t) = dlsym(RTLD_DEFAULT, "b2l_drm_fake_add_surface");
			IOSurface *s = [[IOSurface alloc] initWithProperties:@{ IOSurfacePropertyKeyWidth: @640, IOSurfacePropertyKeyHeight: @360,
			    IOSurfacePropertyKeyPixelFormat: @((unsigned)'420v'), IOSurfacePropertyKeyPlaneInfo: @[
			    @{ IOSurfacePropertyKeyPlaneWidth: @640, IOSurfacePropertyKeyPlaneHeight: @360, IOSurfacePropertyKeyPlaneBytesPerElement: @1,
			       IOSurfacePropertyKeyPlaneBytesPerRow: @640, IOSurfacePropertyKeyPlaneOffset: @0, IOSurfacePropertyKeyPlaneSize: @(640 * 360) },
			    @{ IOSurfacePropertyKeyPlaneWidth: @320, IOSurfacePropertyKeyPlaneHeight: @180, IOSurfacePropertyKeyPlaneBytesPerElement: @2,
			       IOSurfacePropertyKeyPlaneBytesPerRow: @640, IOSurfacePropertyKeyPlaneOffset: @(640 * 360), IOSurfacePropertyKeyPlaneSize: @(640 * 180) } ] }];
			CHECK(s && [s baseAddressOfPlaneAtIndex:1] == (char *)s.baseAddress + 640 * 360);
			CHECK(add && add(IOSurfaceGetID((__bridge IOSurfaceRef)s), s.allocationSize) == 0);
			id<MTLTexture> luma = plane(d, s, 0, MTLPixelFormatR8Unorm, 640, 360, MTLTextureUsageShaderRead);
			id<MTLTexture> chroma = plane(d, s, 1, MTLPixelFormatRG8Unorm, 320, 180, MTLTextureUsageShaderRead);
			CHECK(luma && chroma && luma.width == 640 && chroma.width == 320 && chroma.height == 180);
			CHECK(!plane(d, s, 1, MTLPixelFormatR8Unorm, 320, 180, MTLTextureUsageShaderRead));	/* two bytes a pixel */
			CHECK(!plane(d, s, 1, MTLPixelFormatRG8Unorm, 640, 360, MTLTextureUsageShaderRead));	/* the size of luma */
			CHECK(!plane(d, s, 2, MTLPixelFormatRG8Unorm, 320, 180, MTLTextureUsageShaderRead));
			CHECK(!plane(d, s, 0, (MTLPixelFormat)500, 640, 360, MTLTextureUsageShaderRead));
		}

		/* a shared event without a listener: Metal answers nil for one the kernel did not register */
		{
			id<MTLSharedEvent> event = [d newSharedEvent];
			dispatch_semaphore_t called = dispatch_semaphore_create(0);
			__block uint64_t first = 0, second = 0;
			MTLSharedEventListener *none = nil, *one = [[MTLSharedEventListener alloc] init];
			dispatch_time_t soon = dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC);
			CHECK(event && one);
			[event notifyListener:none atValue:3 block:^(id<MTLSharedEvent> e, uint64_t v) { first = v; dispatch_semaphore_signal(called); }];
			CHECK(dispatch_semaphore_wait(called, dispatch_time(DISPATCH_TIME_NOW, 50 * NSEC_PER_MSEC)) != 0);
			event.signaledValue = 3;
			CHECK(dispatch_semaphore_wait(called, soon) == 0 && first == 3);
			[event notifyListener:one atValue:2 block:^(id<MTLSharedEvent> e, uint64_t v) { second = v; dispatch_semaphore_signal(called); }];
			CHECK(dispatch_semaphore_wait(called, soon) == 0 && second == 3);
		}

		/* a draw that is refused, first in its pass and in the middle */
		{
			const float blue[4] = { 0, 0, 1, 1 };
			id<MTLTexture> t[3];
			cb = [queue commandBuffer];
			for (unsigned i = 0; i < 3; i++) {
				t[i] = texture(d, MTLPixelFormatRGBA8Unorm, 1, MTLStorageModeShared);
				id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:pass_over(&t[i], NULL, 1, nil, 1)];
				if (i < 2) {	/* its pipeline was made with a depth attachment, and the pass has none */
					[e setRenderPipelineState:state[0][1]];
					[e setFragmentBytes:blue length:16 atIndex:0];
					[e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
				}
				if (i > 0) {
					[e setRenderPipelineState:state[0][0]];
					[e setFragmentBytes:blue length:16 atIndex:0];
					[e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
				}
				[e endEncoding];
			}
			[cb commit];
			[cb waitUntilCompleted];
			printf("refused: %08x %08x %08x status %lu\n", middle(t[0]), middle(t[1]), middle(t[2]), (unsigned long)cb.status);
			CHECK(cb.status == MTLCommandBufferStatusCompleted);
			CHECK(fake || middle(t[0]) == 0xffffffffu && middle(t[1]) == 0xffff0000u && middle(t[2]) == 0xffff0000u);
		}
		/* command buffers made and never committed (Health, once a frame) must not use up the queue's 64 slots; one that
		 * was dropped can still be committed late (QuartzCore) */
		{
			id<MTLCommandQueue> few = [d newCommandQueue];
			__unsafe_unretained id<MTLCommandBuffer> late = nil;
			double start = CFAbsoluteTimeGetCurrent();
			for (unsigned i = 0; i < 200; i++)
				@autoreleasepool {
					id<MTLCommandBuffer> none = [few commandBuffer];
					CHECK(none);
					if (i == 0)
						late = none;
				}
			double took = CFAbsoluteTimeGetCurrent() - start;
			printf("200 dropped command buffers: %.2f s\n", took);
			CHECK(took < 2);
			[late commit];
			[late waitUntilCompleted];
			CHECK(late.status == MTLCommandBufferStatusCompleted);
			for (unsigned i = 0; i < 100; i++)
				@autoreleasepool {
					cb = [few commandBuffer];
					[cb commit];
					[cb waitUntilCompleted];
					CHECK(cb.status == MTLCommandBufferStatusCompleted);
				}
		}
		puts("PASS");
	}
	return 0;
}
