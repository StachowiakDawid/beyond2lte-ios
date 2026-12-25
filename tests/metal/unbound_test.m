/* SPDX-License-Identifier: BSD-2-Clause */
/*
 * unbound.metal through the library: with everything bound and with what may be missing left out,
 * against values worked out here; the packed formats against the Mac's own GPU; a pipeline without a fragment function.
 * B2L_METAL_FAKE: compile and submit only.
 *   unbound_test LIBHAKIOSAIR SOURCE.metal
 */
#import <Metal/Metal.h>
#include <dlfcn.h>
#include "air_metal.h"

@interface NSObject (unbound_test)
- (id)bitcodeData;
@end

struct rwa_texture *rwa_texture_view_range(struct rwa_texture *, unsigned, unsigned, unsigned, unsigned, unsigned, char *, size_t);

#define USE(name) __typeof__(&name) p_##name = (__typeof__(&name))dlsym(lib, #name)
#define CHECK(x) do { if (!(x)) { printf("FAIL line %d: %s: %s\n", __LINE__, #x, why); return 1; } } while (0)
#define WORDS 6u
/* one field at a time, then a mixture: 92 and 93 */
static const uint32_t words[2][WORDS] = {
	{ 0x3c0, 0x3c0 << 11, 0x1e0u << 22, 0x340 | 0x300 << 11 | 0x1f0u << 22, 0x7bf | 1 << 11, 0x123u << 22 | 0x55 },
	{ 0x100 | 0x10u << 27, 0x100 << 9 | 0x10u << 27, 0x100 << 18 | 0x10u << 27, 0x1ff | 0x80 << 9 | 3 << 18 | 0x0fu << 27, 1 | 0x1fu << 27, 0x155 << 9 },
};
static const unsigned zero[3] = { 0 };

static int
theirs(id<MTLDevice> gpu, id<MTLLibrary> library, float *read, uint32_t *drawn)
{
	id<MTLComputePipelineState> p = [gpu newComputePipelineStateWithFunction:[library newFunctionWithName:@"packed_read"] error:nil];
	id<MTLBuffer> out = [gpu newBufferWithLength:WORDS * 32 options:0], bytes = [gpu newBufferWithLength:4096 options:0];
	id<MTLCommandBuffer> cb = [[gpu newCommandQueue] commandBuffer];
	id<MTLComputeCommandEncoder> e = [cb computeCommandEncoder];
	[e setComputePipelineState:p];
	for (unsigned k = 0; k < 2; k++) {
		MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:92 + k width:WORDS height:1 mipmapped:NO];
		id<MTLTexture> t = [gpu newTextureWithDescriptor:d];
		[t replaceRegion:MTLRegionMake2D(0, 0, WORDS, 1) mipmapLevel:0 withBytes:words[k] bytesPerRow:WORDS * 4];
		[e setTexture:t atIndex:k];
	}
	[e setBuffer:out offset:0 atIndex:0];
	[e dispatchThreads:MTLSizeMake(WORDS, 1, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
	[e endEncoding];
	MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:92 width:4 height:4 mipmapped:NO];
	d.usage = MTLTextureUsageRenderTarget;
	d.storageMode = MTLStorageModePrivate;
	id<MTLTexture> t = [gpu newTextureWithDescriptor:d];
	MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
	pass.colorAttachments[0].texture = t;
	pass.colorAttachments[0].loadAction = MTLLoadActionClear;
	pass.colorAttachments[0].storeAction = MTLStoreActionStore;
	pass.colorAttachments[0].clearColor = MTLClearColorMake(0.5, 0.25, 1.5, 1);
	[[cb renderCommandEncoderWithDescriptor:pass] endEncoding];
	id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
	[blit copyFromTexture:t sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(4, 4, 1)
	    toBuffer:bytes destinationOffset:0 destinationBytesPerRow:256 destinationBytesPerImage:1024];
	[blit endEncoding];
	[cb commit];
	[cb waitUntilCompleted];
	memcpy(read, out.contents, WORDS * 32);
	*drawn = *(uint32_t *)bytes.contents;
	return cb.status == MTLCommandBufferStatusCompleted;
}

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
		USE(rwa_dispatch_threads); USE(rwa_finish); USE(rwa_texture_create); USE(rwa_texture_write); USE(rwa_texture_read);
		USE(rwa_sampler_create); USE(rwa_argbuf_encode_buffer); USE(rwa_argbuf_encode_texture); USE(rwa_argbuf_encode_sampler);
		USE(rwa_texture_view_range); USE(rwa_render_create); USE(rwa_render_draw);
		USE(rwa_module_argbufs); USE(rwa_depth_stencil_create); USE(rwa_depth_read);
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

		struct rwa_buffer *set = p_rwa_buffer_create(dev, 256, why, sizeof why), *full = p_rwa_buffer_create(dev, 64, why, sizeof why);
		struct rwa_buffer *out = p_rwa_buffer_create(dev, WORDS * 32, why, sizeof why);
		CHECK(set && full && out);
		for (unsigned i = 0; i < 16; i++)
			((float *)p_rwa_buffer_map(full))[i] = 100 + i;
		const struct rwa_texture_shape two = { .pixel_format = 125, .type = 2, .width = 1, .height = 1, .depth = 1,
		    .array_length = 1, .mip_levels = 1, .sample_count = 1, .usage = 1 };
		const struct rwa_texture_shape lines = { .pixel_format = 125, .type = 1, .width = 2, .height = 1, .depth = 1,
		    .array_length = 3, .mip_levels = 1, .sample_count = 1, .usage = 1 };
		struct rwa_texture *tex = p_rwa_texture_create(dev, &two, why, sizeof why);
		CHECK(tex);
		struct rwa_texture *array = p_rwa_texture_create(dev, &lines, why, sizeof why);
		CHECK(array);
		CHECK(p_rwa_texture_write(tex, 0, 0, zero, (unsigned[3]){ 1, 1, 1 }, (float[4]){ 1, 2, 3, 4 }, 16, why, sizeof why) == 0);
		for (unsigned i = 0; i < 3; i++) {
			const float row[8] = { 0, 0, 0, 0, 10 * i, 10 * i + 1, 10 * i + 2, 10 * i + 3 };
			CHECK(p_rwa_texture_write(array, 0, i, zero, (unsigned[3]){ 2, 1, 1 }, row, 32, why, sizeof why) == 0);
		}
		struct rwa_texture *line = p_rwa_texture_view_range(array, 125, 0, 1, 2, 1, why, sizeof why);
		CHECK(line);
		const struct rwa_sampler_state ss = { .max_anisotropy = 1, .normalized_coordinates = 1, .lod_max = 1000 };
		struct rwa_sampler *sampler = p_rwa_sampler_create(dev, &ss, why, sizeof why);
		CHECK(sampler);

		struct rwa_compute_info ci = { 0 };
		NSData *kernel_code = code(@"unbound");
		struct rwa_compute *kernel = p_rwa_compute_create(dev, kernel_code.bytes, kernel_code.length, "unbound", &ci, why, sizeof why);
		CHECK(kernel);
		const unsigned one[3] = { 1, 1, 1 };
		unsigned wrong = 0;
		for (unsigned bound = 0; bound < 3; bound++) {	/* nothing, everything, nothing again */
			struct rwa_buffer *opt = bound == 1 ? full : NULL;
			CHECK(p_rwa_argbuf_encode_texture(set, 0, 0, NULL, why, sizeof why) == 0);
			CHECK(p_rwa_argbuf_encode_texture(set, 0, 1, tex, why, sizeof why) == 0);
			CHECK(p_rwa_argbuf_encode_sampler(set, 0, 2, NULL, why, sizeof why) == 0);
			CHECK(p_rwa_argbuf_encode_buffer(set, 0, 3, NULL, 0, why, sizeof why) == 0);
			CHECK(p_rwa_argbuf_encode_buffer(set, 0, 4, opt, 0, why, sizeof why) == 0);
			struct rwa_buffer *b[4] = { set, opt, opt, out };
			const struct rwa_buffer_bind at[4] = { { set, 0 }, { opt, 0 }, { opt, 0 }, { out, 0 } };
			const struct rwa_bindings bind = { .buffers = b, .buffer_count = 4, .textures = &line, .texture_count = 1 };
			CHECK(p_rwa_dispatch_threads(kernel, &bind, at, 4, one, one, why, sizeof why) == 0);
			CHECK(p_rwa_finish(dev, why, sizeof why) == 0);
			const float want[8][4] = {
				{ bound != 1, bound != 1, bound != 1, bound == 1 },
				{ bound == 1 ? 100 : -1, bound == 1 ? 101 : -1, bound == 1 ? 102 : -1, bound == 1 ? 103 : -1 },
				{ bound == 1 ? 104 : -2, bound == 1 ? 105 : -2, bound == 1 ? 106 : -2, bound == 1 ? 107 : -2 },
				{ bound == 1 ? 100 : -3, bound == 1 ? 101 : -3, bound == 1 ? 102 : -3, bound == 1 ? 103 : -3 },
				{ 0 }, { 1, 2, 3, 4 }, { 0 }, { 20, 21, 22, 23 },
			};
			const float *got = p_rwa_buffer_map(out);
			for (unsigned i = 0; !fake && i < 32; i++)
				if (got[i] != want[i / 4][i % 4] && !(i / 4 == 4 && i % 4 == 3) && wrong++ < 12)	/* a null texture's alpha is anyone's */
					printf("FAIL round %u value %u.%u: %g, not %g\n", bound, i / 4, i % 4, got[i], want[i / 4][i % 4]);
		}

		/* named, not bound, and not always read; what is written to has to be there */
		NSData *named_code = code(@"named");
		struct rwa_compute *named = p_rwa_compute_create(dev, named_code.bytes, named_code.length, "named", &ci, why, sizeof why);
		CHECK(named);
		struct rwa_buffer *mode = p_rwa_buffer_create(dev, 16, why, sizeof why), *empty = p_rwa_buffer_create(dev, 64, why, sizeof why);
		CHECK(mode && empty);
		CHECK(p_rwa_argbuf_encode_buffer(empty, 0, 0, NULL, 0, why, sizeof why) == 0);
		for (unsigned m = 0; m < 4; m++) {
			*(uint32_t *)p_rwa_buffer_map(mode) = m;
			struct rwa_buffer *b[4] = { mode, NULL, empty, out };
			const struct rwa_buffer_bind at[4] = { { mode, 0 }, { NULL, 0 }, { empty, 0 }, { out, 0 } };
			struct rwa_bindings bind = { .buffers = b, .buffer_count = 4 };
			CHECK(p_rwa_dispatch_threads(named, &bind, at, 4, one, one, why, sizeof why) == 0);
			CHECK(p_rwa_finish(dev, why, sizeof why) == 0);
			const float *got = p_rwa_buffer_map(out);
			if (!fake && (got[0] != (m & 1 ? 0 : 5) || got[4] != (m & 2 ? 0 : 6)) && wrong++ < 12)
				printf("FAIL named %u: %g %g\n", m, got[0], got[4]);
			b[3] = NULL;
			CHECK(p_rwa_dispatch_threads(named, &bind, at, 4, one, one, why, sizeof why) != 0);
		}

		/* what a set looks like does not wait for a function that is linked in later; a pipeline does */
		NSData *needs = code(@"needs_link"), *plain = code(@"optional_colours");
		struct rwa_argbuf_layout layout[2];
		unsigned sets = 0;
		memset(layout, 0, sizeof layout);
		CHECK(p_rwa_module_argbufs(dev, needs.bytes, needs.length, "needs_link", layout, 2, &sets, why, sizeof why) == 0);
		CHECK(sets == 1 && layout[0].metal_index == 4 && layout[0].member_count == 3 && layout[0].encoded_length == 32);
		CHECK(layout[0].members[0].kind == RWA_ARGBUF_BUFFER && layout[0].members[1].kind == RWA_ARGBUF_TEXTURE &&
		    layout[0].members[2].kind == RWA_ARGBUF_VALUE && layout[0].members[2].offset == 16);
		struct rwa_render_info unlinked;
		memset(&unlinked, 0, sizeof unlinked);
		CHECK(!p_rwa_render_create(dev, plain.bytes, plain.length, "optional_colours", needs.bytes, needs.length, "needs_link",
		    &(struct rwa_render_shape){ .color_format = { 80 }, .color_count = 1 }, &unlinked, why, sizeof why));

		/* the packed formats, read and drawn into */
		static float mac[WORDS * 8];
		uint32_t mac_drawn = 0;
		CHECK(theirs(gpu, library, mac, &mac_drawn));
		struct rwa_texture *packed[2];
		for (unsigned k = 0; k < 2; k++) {
			const struct rwa_texture_shape ps = { .pixel_format = 92 + k, .type = 2, .width = WORDS, .height = 1, .depth = 1,
			    .array_length = 1, .mip_levels = 1, .sample_count = 1, .usage = 1 };
			CHECK((packed[k] = p_rwa_texture_create(dev, &ps, why, sizeof why)));
			CHECK(p_rwa_texture_write(packed[k], 0, 0, zero, (unsigned[3]){ WORDS, 1, 1 }, words[k], WORDS * 4, why, sizeof why) == 0);
		}
		NSData *read_code = code(@"packed_read");
		struct rwa_compute *reader = p_rwa_compute_create(dev, read_code.bytes, read_code.length, "packed_read", &ci, why, sizeof why);
		CHECK(reader);
		const struct rwa_bindings rb = { .buffers = &out, .buffer_count = 1, .textures = packed, .texture_count = 2 };
		CHECK(p_rwa_dispatch_threads(reader, &rb, NULL, 0, (unsigned[3]){ WORDS, 1, 1 }, one, why, sizeof why) == 0);
		CHECK(p_rwa_finish(dev, why, sizeof why) == 0);
		const float *got = p_rwa_buffer_map(out);
		for (unsigned i = 0; !fake && i < WORDS * 8; i++)
			if (got[i] != mac[i] && wrong++ < 12)
				printf("FAIL format %u word %u channel %u: %g, the Mac %g\n", 92 + i / 4 % 2, i / 8, i % 4, got[i], mac[i]);

		/* the draw: the vertex shader's own colour without the buffer, the buffer's with it */
		const struct rwa_render_shape shape = { .color_format = { 92 }, .color_count = 1 };
		struct rwa_render_info ri;
		memset(&ri, 0, sizeof ri);
		NSData *vs = code(@"optional_colours"), *fs = code(@"pass_colours");
		struct rwa_render *render = p_rwa_render_create(dev, vs.bytes, vs.length, "optional_colours", fs.bytes, fs.length,
		    "pass_colours", &shape, &ri, why, sizeof why);
		CHECK(render);
		for (unsigned bound = 0; bound < 2; bound++) {
			const struct rwa_texture_shape ts = { .pixel_format = 92, .type = 2, .width = 4, .height = 4, .depth = 1,
			    .array_length = 1, .mip_levels = 1, .sample_count = 1, .usage = 5 };
			struct rwa_texture *t = p_rwa_texture_create(dev, &ts, why, sizeof why);
			CHECK(t);
			for (unsigned i = 0; i < 4; i++)
				((float *)p_rwa_buffer_map(full))[i] = (float[4]){ 1.5, 0.5, 0.25, 1 }[i];
			struct rwa_buffer *b[6] = { NULL, NULL, NULL, NULL, NULL, bound ? full : NULL };
			const float clear[4] = { 0 };
			const struct rwa_draw draw = { .color = &t, .color_count = 1, .clear_color = clear, .primitive = 4, .vertex_count = 4,
			    .vertex = { .buffers = b, .buffer_count = 6 } };
			CHECK(p_rwa_render_draw(render, &draw, why, sizeof why) == 0);
			CHECK(p_rwa_finish(dev, why, sizeof why) == 0);
			uint32_t px[16] = { 0 }, want = bound ? 0x3e0 | 0x380 << 11 | 0x1a0u << 22 : mac_drawn;
			CHECK(p_rwa_texture_read(t, 0, 0, zero, (unsigned[3]){ 4, 4, 1 }, px, 16, why, sizeof why) == 0);
			for (unsigned i = 0; !fake && i < 16; i++)
				if (px[i] != want && wrong++ < 12)
					printf("FAIL drawn %u pixel %u: %08x, not %08x\n", bound, i, px[i], want);
		}
		/* no fragment function: the depth of every vertex is written, the colour attachment keeps its clear; also without colour */
		for (unsigned colours = 0; colours < 2; colours++) {
			const struct rwa_render_shape only = { .color_format = { colours ? 80 : 0 }, .color_count = colours, .depth_format = 252 };
			struct rwa_render *depth_only = p_rwa_render_create(dev, vs.bytes, vs.length, "optional_colours", NULL, 0, NULL,
			    &only, &ri, why, sizeof why);
			CHECK(depth_only);
			struct rwa_texture_shape ts = { .pixel_format = 80, .type = 2, .width = 4, .height = 4, .depth = 1,
			    .array_length = 1, .mip_levels = 1, .sample_count = 1, .usage = 5 };
			struct rwa_texture *t = p_rwa_texture_create(dev, &ts, why, sizeof why);
			CHECK(t);
			ts.pixel_format = 252;
			struct rwa_texture *z = p_rwa_texture_create(dev, &ts, why, sizeof why);
			CHECK(z);
			struct rwa_depth_stencil *dss = p_rwa_depth_stencil_create(dev, &(struct rwa_depth_stencil_state){
			    .depth_compare_function = 1, .depth_write_enabled = 1, .front = { .compare_function = 7 },
			    .back = { .compare_function = 7 } }, why, sizeof why);
			CHECK(dss);
			const float clear[4] = { 0, 1, 0, 1 }, far = 1;
			struct rwa_buffer *b[6] = { NULL };
			const struct rwa_draw draw = { .color = colours ? &t : NULL, .color_count = colours, .clear_color = clear, .depth = z,
			    .clear_depth = &far, .depth_stencil = dss, .primitive = 4, .vertex_count = 4,
			    .vertex = { .buffers = b, .buffer_count = 6 } };
			CHECK(p_rwa_render_draw(depth_only, &draw, why, sizeof why) == 0);
			CHECK(p_rwa_finish(dev, why, sizeof why) == 0);
			float deep[16] = { 0 };
			uint32_t px[16] = { 0 };
			CHECK(p_rwa_depth_read(z, 0, 0, zero, (unsigned[3]){ 4, 4, 1 }, deep, NULL, why, sizeof why) == 0);
			if (colours)
				CHECK(p_rwa_texture_read(t, 0, 0, zero, (unsigned[3]){ 4, 4, 1 }, px, 16, why, sizeof why) == 0);
			for (unsigned i = 0; !fake && i < 16; i++)
				if ((deep[i] != 0.5f || (colours && px[i] != 0xff00ff00)) && wrong++ < 12)
					printf("FAIL no fragment, %u colours, pixel %u: depth %g colour %08x\n", colours, i, deep[i], px[i]);
		}
		CHECK(!wrong);
		puts("PASS");
	}
	return 0;
}
