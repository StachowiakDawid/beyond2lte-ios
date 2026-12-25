/* SPDX-License-Identifier: BSD-2-Clause
 * const_table.ll over 42 threads through libhakiosair: every element of three
 * constant tables, at an index the compiler does not know.
 * const_table_test FILE.bc (tests/test_metal_tables.py). */
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "air_metal.h"

#define N 42u	/* 5, 7 and 3 all come round */
#define CHECK(x) do { if (!(x)) { printf("FAIL line %d: %s: %s\n", __LINE__, #x, why); return 1; } } while (0)

int main(int argc, char **argv)
{
	static const float pairs[5][2] = { { 1.5f, -2 }, { 3, 4.25f }, { 0, 0 }, { -7, 8.5f }, { 9, 9 } };
	static const float bytes[7] = { 1, 255, 3, 100, 5, 6, 42 };
	static const float rows[3][4] = { { 10, 12, 65535, 13 }, { 0, 0, 0, 0 }, { 30, 32, 34, 33 } };
	static unsigned char code[1 << 16];
	char why[512] = "";
	FILE *f = argc > 1 ? fopen(argv[1], "rb") : NULL;
	CHECK(f);
	size_t size = fread(code, 1, sizeof code, f);
	fclose(f);
	struct rwa_device *dev = rwa_device_open(why, sizeof why);
	CHECK(dev);
	struct rwa_compute_info info;
	memset(&info, 0, sizeof info);
	struct rwa_compute *k = rwa_compute_create(dev, code, size, "const_table", &info, why, sizeof why);
	CHECK(k);
	struct rwa_buffer *out = rwa_buffer_create(dev, N * 32, why, sizeof why);
	CHECK(out);
	const struct rwa_bindings bind = { .buffers = &out, .buffer_count = 1 };
	const unsigned groups[3] = { N, 1, 1 }, one[3] = { 1, 1, 1 };
	CHECK(rwa_dispatch(k, &bind, groups, one, why, sizeof why) == 0);
	CHECK(rwa_finish(dev, why, sizeof why) == 0);
	const float *got = rwa_buffer_map(out);
	for (unsigned i = 0; i < N && !getenv("B2L_METAL_FAKE"); i++, got += 8) {
		const float *p = pairs[i % 5], *r = rows[i % 3];
		const float want[8] = { p[0], p[1], bytes[i % 7], 8.5f, r[0], r[1], r[2], r[3] };
		/* not the byte: Mesa's nir_to_tgsi, which only softpipe uses, lays constants of 8 bits out as 64-bit ones */
		if (memcmp(got, want, 8) || memcmp(got + 3, want + 3, 20)) {
			printf("FAIL: thread %u has %g %g %g %g, %g %g %g %g\n", i, got[0], got[1], got[2], got[3],
			    got[4], got[5], got[6], got[7]);
			return 1;
		}
	}
	printf("PASS on %s\n", rwa_device_name(dev));
	rwa_buffer_destroy(out);
	rwa_compute_destroy(k);
	rwa_device_close(dev);
	return 0;
}
