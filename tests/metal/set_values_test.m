/* SPDX-License-Identifier: BSD-2-Clause */
/*
 * set_values.metal through the library: the layout of each set against the Mac's own
 * MTLArgumentEncoder, then the kernel's results against values worked out here.
 * B2L_METAL_FAKE: compile and submit only.
 *   set_values_test LIBHAKIOSAIR SOURCE.metal
 */
#import <Metal/Metal.h>
#include <dlfcn.h>
#include "air_metal.h"

@interface NSObject (set_values_test)
- (id)bitcodeData;
@end

#define USE(name) __typeof__(&name) p_##name = (__typeof__(&name))dlsym(lib, #name)
#define CHECK(x) do { if (!(x)) { printf("FAIL line %d: %s: %s\n", __LINE__, #x, why); return 1; } } while (0)
#define THREADS 6u

static const struct rwa_argbuf_member *
member(const struct rwa_argbuf_layout *l, unsigned id)
{
	for (unsigned i = 0; i < l->member_count; i++)
		if (l->members[i].id == id)
			return &l->members[i];
	printf("FAIL no member %u in the set at %u\n", id, l->metal_index);
	exit(1);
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
		USE(rwa_dispatch_threads); USE(rwa_finish); USE(rwa_texture_create); USE(rwa_texture_write);
		USE(rwa_sampler_create); USE(rwa_module_argbufs); USE(rwa_argbuf_encode_buffer);
		USE(rwa_argbuf_encode_texture); USE(rwa_argbuf_encode_sampler);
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
		id<MTLFunction> function = [library newFunctionWithName:@"values"];
		NSData *code = [(id)function bitcodeData];
		struct rwa_device *dev = p_rwa_device_open(why, sizeof why);
		CHECK(code && dev);

		/* the layouts: length, and where each plain value is, as the Mac answers */
		static struct rwa_argbuf_layout sets[4];
		unsigned count = 0;
		CHECK(p_rwa_module_argbufs(dev, code.bytes, code.length, "values", sets, 4, &count, why, sizeof why) == 0);
		CHECK(count == 3);
		const struct rwa_argbuf_layout *scene = NULL, *material = NULL;
		static const unsigned plain[2][8] = { { 0, 1 }, { 0, 1, 5, 40, 41, 50 } };
		static const unsigned plains[2] = { 2, 6 };
		for (unsigned i = 0; i < count; i++) {
			unsigned which = sets[i].metal_index == 0 ? 0 : 1;
			if (sets[i].metal_index == 11)
				continue;
			*(which ? &material : &scene) = &sets[i];
			id<MTLArgumentEncoder> theirs = [function newArgumentEncoderWithBufferIndex:sets[i].metal_index];
			id<MTLBuffer> store = [gpu newBufferWithLength:theirs.encodedLength options:0];
			[theirs setArgumentBuffer:store offset:0];
			if (sets[i].encoded_length != theirs.encodedLength || sets[i].alignment > theirs.alignment) {
				printf("FAIL set %u: %u bytes at %u, the Mac %lu at %lu\n", sets[i].metal_index, sets[i].encoded_length,
				    sets[i].alignment, theirs.encodedLength, theirs.alignment);
				return 1;
			}
			for (unsigned k = 0; k < plains[which]; k++) {
				size_t at = (char *)[theirs constantDataAtIndex:plain[which][k]] - (char *)store.contents;
				const struct rwa_argbuf_member *m = member(&sets[i], plain[which][k]);
				if (m->offset != at || m->kind != RWA_ARGBUF_VALUE) {
					printf("FAIL id %u is at %u, the Mac's at %zu\n", m->id, m->offset, at);
					return 1;
				}
			}
		}
		CHECK(scene && material);

		/* a second encoding further into each buffer, so that the set's own offset counts */
		const size_t sat = 64, mat = 256;
		struct rwa_buffer *sb = p_rwa_buffer_create(dev, 512, why, sizeof why), *mb = p_rwa_buffer_create(dev, 1024, why, sizeof why);
		struct rwa_buffer *lights = p_rwa_buffer_create(dev, 64, why, sizeof why), *more = p_rwa_buffer_create(dev, 64, why, sizeof why);
		struct rwa_buffer *header = p_rwa_buffer_create(dev, 64, why, sizeof why), *out = p_rwa_buffer_create(dev, THREADS * 8 * 16, why, sizeof why);
		struct rwa_buffer *seen = p_rwa_buffer_create(dev, 64, why, sizeof why);
		CHECK(sb && mb && lights && more && header && out && seen);
		memset(p_rwa_buffer_map(sb), 0x5a, 512);
		memset(p_rwa_buffer_map(mb), 0x5a, 1024);
		memset(p_rwa_buffer_map(out), 0, THREADS * 8 * 16);
		for (unsigned i = 0; i < 16; i++) {
			((float *)p_rwa_buffer_map(lights))[i] = 1000 + i;
			((float *)p_rwa_buffer_map(more))[i] = 2000 + i;
			((uint32_t *)p_rwa_buffer_map(header))[i] = i;
		}
		char *sv = (char *)p_rwa_buffer_map(sb) + sat, *mv = (char *)p_rwa_buffer_map(mb) + mat;
		*(float *)(sv + member(scene, 0)->offset) = 0.5f;
		*(float *)(sv + member(scene, 1)->offset) = 7.25f;
		for (unsigned i = 0; i < 16; i++)
			((float *)(mv + member(material, 0)->offset))[i] = i;
		*(uint32_t *)(mv + member(material, 1)->offset) = 201;
		memcpy(mv + member(material, 5)->offset, (float[3]){ 1, 2.5f, 3 }, 12);
		*(uint32_t *)(mv + member(material, 40)->offset) = 40000;
		*(uint32_t *)(mv + member(material, 41)->offset) = 41;
		for (unsigned i = 0; i < 12; i++)
			((uint32_t *)(mv + member(material, 50)->offset))[i] = 60000 + i;

		struct rwa_texture *tex[4], *depth;
		const struct rwa_texture_shape ts = { .pixel_format = 125, .type = 2, .width = 1, .height = 1, .depth = 1,
		    .array_length = 1, .mip_levels = 1, .sample_count = 1, .usage = 1 };
		const struct rwa_texture_shape ds = { .pixel_format = 252 /* Depth32Float */, .type = 2, .width = 24, .height = 10,
		    .depth = 1, .array_length = 1, .mip_levels = 3, .sample_count = 1, .usage = 5 };
		const unsigned origin[3] = { 0 }, extent[3] = { 1, 1, 1 };
		for (unsigned i = 0; i < 4; i++) {
			const float texel[4] = { i + 1, 10 * i, 0.5f, -1.0f * i };
			CHECK((tex[i] = p_rwa_texture_create(dev, &ts, why, sizeof why)));
			CHECK(p_rwa_texture_write(tex[i], 0, 0, origin, extent, texel, 16, why, sizeof why) == 0);
		}
		CHECK((depth = p_rwa_texture_create(dev, &ds, why, sizeof why)));
		const struct rwa_sampler_state ss = { .max_anisotropy = 1, .normalized_coordinates = 1, .lod_max = 1000 };
		struct rwa_sampler *sampler = p_rwa_sampler_create(dev, &ss, why, sizeof why);
		CHECK(sampler);

#define PUT(kind, set, at, id, ...) CHECK(p_rwa_argbuf_encode_##kind(set == scene ? sb : mb, at, member(set, id)->offset / 8, __VA_ARGS__, why, sizeof why) == 0)
		PUT(buffer, scene, sat, 10, lights, 0);
		PUT(texture, scene, sat, 21, tex[0]);	/* 20 and 22 are never read, and never set */
		PUT(buffer, scene, sat, 33, more, 16);
		PUT(sampler, material, mat, 200, sampler);
		PUT(texture, material, mat, 201, tex[1]);
		PUT(texture, material, mat, 230, tex[2]);
		PUT(buffer, material, mat, 240, seen, 0);

		struct rwa_compute_info ci = { 0 };
		struct rwa_compute *kernel = p_rwa_compute_create(dev, code.bytes, code.length, "values", &ci, why, sizeof why);
		CHECK(kernel);
		struct rwa_buffer *b[6] = { sb, NULL, mb, NULL, header, out };
		const struct rwa_buffer_bind at[6] = { { sb, sat }, { NULL, 0 }, { mb, mat }, { NULL, 0 }, { header, 0 }, { out, 0 } };
		const struct rwa_bindings bind = { .buffers = b, .buffer_count = 6, .textures = &depth, .texture_count = 1 };
		const unsigned grid[3] = { THREADS, 1, 1 }, group[3] = { THREADS, 1, 1 };
		CHECK(p_rwa_dispatch_threads(kernel, &bind, at, 6, grid, group, why, sizeof why) == 0);
		CHECK(p_rwa_finish(dev, why, sizeof why) == 0);

		unsigned wrong = 0;
		for (unsigned id = 0; !fake && id < THREADS; id++) {
			const float *got = (const float *)p_rwa_buffer_map(out) + id * 8 * 4;
			float want[6][4] = { { 0.5f, 7.25f, 201, 2.5f } };
			for (unsigned c = 0; c < 4; c++) {
				want[1][c] = (id & 3) * 4 + c + 1000 + (id & 1) * 4 + c;
				const float t1[4] = { 2, 10, 0.5f, -1 }, t2[4] = { 3, 20, 0.5f, -2 }, t0[4] = { 1, 0, 0.5f, 0 };
				want[3][c] = t1[c] + 10 * t2[c];
				want[4][c] = t0[c] + 2000 + 4 + 4 + c;	/* bound 16 bytes in, element 1 */
			}
			memcpy(want[2], (float[4]){ 40000, 41, 60000 + 4 * (id % 3), 60001 + 4 * (id % 3) }, 16);
			memcpy(want[5], (float[4]){ 24, 10, 12, 5 }, 16);
			for (unsigned i = 0; i < 24; i++)
				if (got[i] != want[i / 4][i % 4] && wrong++ < 12)
					printf("FAIL thread %u value %u.%u: %g, not %g\n", id, i / 4, i % 4, got[i], want[i / 4][i % 4]);
			if (((uint32_t *)p_rwa_buffer_map(seen))[id] != id + 100 && wrong++ < 12)
				printf("FAIL thread %u through the set's device buffer\n", id);
		}
		CHECK(!wrong);
		puts("PASS");
	}
	return 0;
}
