/* SPDX-License-Identifier: BSD-2-Clause */
/*
 * A compute pipeline made again from the same bitcode is the same one, another function constant makes another one, and
 * neither the unused ones thrown out on the way nor the closed device leave anything behind that a dispatch trips over.
 * B2L_METAL_FAKE: compile and submit only.
 *   kept_compute_test LIBHAKIOSAIR SOURCE.metal
 */
#import <Metal/Metal.h>
#include <dlfcn.h>
#include "air_metal.h"

@interface NSObject (kept_compute_test)
- (id)bitcodeData;
@end

#define USE(name) __typeof__(&name) p_##name = (__typeof__(&name))dlsym(lib, #name)
#define CHECK(x) do { if (!(x)) { printf("FAIL line %d: %s: %s\n", __LINE__, #x, why); return 1; } } while (0)
enum { KINDS = 40, THREADS = 64 };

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
		USE(rwa_device_open); USE(rwa_device_close); USE(rwa_compute_create); USE(rwa_compute_destroy);
		USE(rwa_buffer_create); USE(rwa_buffer_map); USE(rwa_buffer_destroy); USE(rwa_dispatch); USE(rwa_finish);
		NSError *error = nil;
		id<MTLLibrary> library = [gpu newLibraryWithSource:
		    [NSString stringWithContentsOfFile:@(argv[2]) encoding:NSUTF8StringEncoding error:nil]
		    options:nil error:&error];
		if (!library) {
			puts(error.description.UTF8String);
			return 1;
		}
		NSData *air[KINDS];
		for (unsigned k = 0; k < KINDS; k++) {
			MTLFunctionConstantValues *v = [MTLFunctionConstantValues new];
			unsigned add = k * 1000;
			[v setConstantValue:&add type:MTLDataTypeUInt atIndex:0];
			air[k] = [(id)[library newFunctionWithName:@"count" constantValues:v error:nil] bitcodeData];
			CHECK(air[k].length);
		}
		struct rwa_device *dev = p_rwa_device_open(why, sizeof why);
		CHECK(dev);
		struct rwa_buffer *out = p_rwa_buffer_create(dev, THREADS * 4, why, sizeof why);
		CHECK(out);
		const struct rwa_bindings bind = { .buffers = &out, .buffer_count = 1 };
		const unsigned groups[2][3] = { { 4, 1, 1 }, { 8, 1, 1 } }, size[2][3] = { { 16, 1, 1 }, { 8, 1, 1 } };
		struct rwa_compute_info info[2];
#define MAKE(k, i) p_rwa_compute_create(dev, air[k].bytes, air[k].length, "count", &info[i], why, sizeof why)
#define RUNS(c, k, g) do { \
		CHECK(p_rwa_dispatch(c, &bind, groups[g], size[g], why, sizeof why) == 0 && p_rwa_finish(dev, why, sizeof why) == 0); \
		for (unsigned t = 0; t < THREADS && !fake; t++) CHECK(((unsigned *)p_rwa_buffer_map(out))[t] == t + (k) * 1000); } while (0)

		/* two users of one, and one of them goes */
		struct rwa_compute *a = MAKE(1, 0), *b = MAKE(1, 1), *c = MAKE(2, 1);
		CHECK(a && a == b && c && c != a);
		b = MAKE(1, 1);
		CHECK(b == a && !memcmp(&info[0], &info[1], sizeof info[0]));
		p_rwa_compute_destroy(b);
		p_rwa_compute_destroy(b);
		RUNS(a, 1, 0);
		RUNS(c, 2, 1);
		RUNS(a, 1, 1);
		/* and the last one goes: still there for the next */
		p_rwa_compute_destroy(a);
		CHECK(MAKE(1, 0) == a);
		RUNS(a, 1, 0);
		/* more than are kept, twice, while two are in use */
		for (unsigned round = 0; round < 2; round++)
			for (unsigned k = 3; k < KINDS; k++) {
				struct rwa_compute *x = MAKE(k, 1);
				CHECK(x && x != a && x != c);
				RUNS(x, k, k & 1);
				p_rwa_compute_destroy(x);
			}
		RUNS(a, 1, 1);
		RUNS(c, 2, 0);
		/* another name, or bytes that are no module, are not this one */
		CHECK(!p_rwa_compute_create(dev, air[1].bytes, air[1].length, "other", &info[1], why, sizeof why));
		CHECK(!p_rwa_compute_create(dev, air[1].bytes, air[1].length / 2, "count", &info[1], why, sizeof why));
		p_rwa_compute_destroy(a);
		p_rwa_compute_destroy(c);
		p_rwa_buffer_destroy(out);
		p_rwa_device_close(dev);
		puts(fake ? "PASS compiled and submitted" : "PASS every value");
		return 0;
	}
}
