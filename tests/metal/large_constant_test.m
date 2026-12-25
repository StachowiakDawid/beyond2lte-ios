/* SPDX-License-Identifier: BSD-2-Clause */
/*
 * large_constant.metal through the library: `constant` arrays of 110976 and 122884
 * bytes, read past 64 KiB by a kernel, a vertex and a fragment shader, at an offset
 * of 4, and past their end (zeros). B2L_METAL_FAKE: compile and submit only.
 *   large_constant_test LIBHAKIOSAIR SOURCE.metal
 */
#import <Metal/Metal.h>
#include <dlfcn.h>
#include "air_metal.h"

@interface NSObject (large_constant_test)
- (id)bitcodeData;
@end

#define USE(name) __typeof__(&name) p_##name = (__typeof__(&name))dlsym(lib, #name)
#define CHECK(x) do { if (!(x)) { printf("FAIL line %d: %s: %s\n", __LINE__, #x, why); return 1; } } while (0)
#define POINTS 6936u
#define N 16u

struct point { float at[2]; float shade; uint32_t number; };
struct known { float tint[4]; uint32_t step, first, pad[2]; };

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
		USE(rwa_dispatch_threads); USE(rwa_finish); USE(rwa_render_create); USE(rwa_render_draw);
		USE(rwa_texture_create); USE(rwa_texture_read);
		NSError *error = nil;
		id<MTLLibrary> library = [gpu newLibraryWithSource:
		    [NSString stringWithContentsOfFile:@(argv[2]) encoding:NSUTF8StringEncoding error:nil]
		    options:nil error:&error];
		if (!library) {
			puts(error.description.UTF8String);
			return 1;
		}
		NSData *(^air)(NSString *) = ^(NSString *name) { return (NSData *)[(id)[library newFunctionWithName:name] bitcodeData]; };
		struct rwa_device *dev = p_rwa_device_open(why, sizeof why);
		CHECK(dev);

		/* the points begin 4 bytes into their buffer, which no uniform buffer may */
		struct rwa_buffer *points = p_rwa_buffer_create(dev, 4 + POINTS * sizeof(struct point), why, sizeof why);
		struct rwa_buffer *out = p_rwa_buffer_create(dev, 64 * 16, why, sizeof why);
		struct rwa_buffer *known = p_rwa_buffer_create(dev, sizeof(struct known), why, sizeof why);
		struct rwa_buffer *table = p_rwa_buffer_create(dev, N * 512 * 16, why, sizeof why);
		CHECK(points && out && known && table);
		struct point *p = (void *)((char *)p_rwa_buffer_map(points) + 4);
		struct known *k = p_rwa_buffer_map(known);
		float *t = p_rwa_buffer_map(table);
		for (unsigned i = 0; i < POINTS; i++) {
			p[i] = (struct point){ { -1, -1 }, i, i + 1 };
			if (i >= 6000)		/* the strip drawn: the whole target */
				p[i].at[0] = i & 1 ? 1 : -1, p[i].at[1] = i & 2 ? 1 : -1;
		}
		for (unsigned x = 0; x < N; x++)
			for (unsigned c = 0; c < 4; c++)
				t[x * 512 * 4 + c] = x * 10 + c;
		unsigned wrong = 0;
		NSData *code = air(@"gather");
		struct rwa_compute_info ci = { 0 };
		struct rwa_compute *kernel = p_rwa_compute_create(dev, code.bytes, code.length, "gather", &ci, why, sizeof why);
		CHECK(kernel);
		struct rwa_buffer *b[4] = { points, out, known, points };
		const struct rwa_bindings bind = { .buffers = b, .buffer_count = 4 };
		const struct rwa_buffer_bind at[4] = { { points, 4 }, { out, 0 }, { known, 0 }, { points, 4 } };
		static const unsigned firsts[] = { 0, 4064, 6904 };	/* across vertex 4096; across the end */
		const unsigned grid[3] = { 64, 1, 1 }, group[3] = { 8, 1, 1 };
		for (unsigned i = 0; i < 3; i++) {
			*k = (struct known){ { 1, 1, 1, 1 }, 1, firsts[i], { 0 } };
			memset(p_rwa_buffer_map(out), 0x5a, 64 * 16);
			CHECK(p_rwa_dispatch_threads(kernel, &bind, at, 4, grid, group, why, sizeof why) == 0);
			CHECK(p_rwa_finish(dev, why, sizeof why) == 0);
			for (unsigned id = 0; !fake && id < 64; id++) {
				const uint32_t *got = (const uint32_t *)p_rwa_buffer_map(out) + 4 * id;
				const struct point none = { { 0 } }, *q = firsts[i] + id < POINTS ? p + firsts[i] + id : &none;
				if ((got[0] != q->number || memcmp(got + 1, &q->shade, 4) || memcmp(got + 2, &q->at[1], 4) ||
				    got[3] != ((const uint32_t *)p)[id]) && wrong++ < 8)
					printf("FAIL gather from %u, thread %u: %u %08x %08x %08x\n", firsts[i], id, got[0], got[1], got[2], got[3]);
			}
		}

		NSData *vs = air(@"patch_vertex"), *fs = air(@"patch_fragment");
		const struct rwa_render_shape shape = { .color_format = { 125 /* RGBA32Float */ }, .color_count = 1 };
		struct rwa_render_info ri = { 0 };
		struct rwa_render *r = p_rwa_render_create(dev, vs.bytes, vs.length, "patch_vertex", fs.bytes, fs.length,
		    "patch_fragment", &shape, &ri, why, sizeof why);
		CHECK(r);
		const struct rwa_texture_shape ts = { .pixel_format = 125, .type = 2, .width = N, .height = N, .depth = 1,
		    .array_length = 1, .mip_levels = 1, .sample_count = 1, .usage = 5 };
		struct rwa_texture *target = p_rwa_texture_create(dev, &ts, why, sizeof why);
		CHECK(target);
		*k = (struct known){ { 2, 1, 1, 1 }, 0, 0, { 0 } };
		const float clear[4] = { -1, -1, -1, -1 };
		struct rwa_buffer *vb[2] = { points, known };
		const struct rwa_buffer_bind vt[2] = { { points, 4 }, { known, 0 } }, ft[1] = { { table, 0 } };
		const struct rwa_draw draw = { .color = &target, .color_count = 1, .clear_color = clear, .primitive = 4,
		    .vertex_start = 6000, .vertex_count = 4, .vertex = { .buffers = vb, .buffer_count = 2 },
		    .fragment = { .buffers = &table, .buffer_count = 1 }, .vertex_buffer_table = vt,
		    .vertex_buffer_table_count = 2, .fragment_buffer_table = ft, .fragment_buffer_table_count = 1 };
		CHECK(p_rwa_render_draw(r, &draw, why, sizeof why) == 0);
		CHECK(p_rwa_finish(dev, why, sizeof why) == 0);
		if (fake) {
			puts("PASS compiled and submitted");
			return 0;
		}
		static float px[N * N * 4];
		const unsigned origin[3] = { 0, 0, 0 }, extent[3] = { N, N, 1 };
		CHECK(p_rwa_texture_read(target, 0, 0, origin, extent, px, 0, why, sizeof why) == 0);
		for (unsigned i = 0; i < N * N; i++) {
			const float *c = px + 4 * i;
			unsigned x = i % N;
			if ((c[0] < 12000 || c[0] > 12006 || c[1] != x * 10 || c[2] != x * 10 + 1 || c[3] != x * 10 + 2) && wrong++ < 8)
				printf("FAIL pixel %u,%u: %g %g %g %g\n", x, i / N, c[0], c[1], c[2], c[3]);
		}
		printf("%s %u wrong\n", wrong ? "FAIL" : "PASS", wrong);
		return wrong != 0;
	}
}
