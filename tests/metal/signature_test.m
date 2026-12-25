/* SPDX-License-Identifier: BSD-2-Clause */
/*
 * rwa_module_signature against Metal itself: every function of a stitchable source is
 * compiled by Metal on this Mac, and what the library reads out of its bitcode must be
 * what Metal's own -arguments and -returnType say, type by type and member by member.
 *   signature_test LIBHAKIOSAIR SOURCE.metal
 */
#import <Metal/Metal.h>
#include <dlfcn.h>
#include "air_metal.h"

@interface NSObject (signature_test)
- (id)bitcodeData;
- (id)returnType;
- (id)dataTypeDescription;
- (NSString *)typeName;
@end

static int bad;
static unsigned compared;

static void
same(const char *f, const char *what, unsigned long ours, unsigned long metal)
{
	compared++;
	if (ours != metal) {
		bad++;
		printf("%s: %s is %lu, Metal says %lu\n", f, what, ours, metal);
	}
}

static void
same_name(const char *f, const char *what, const char *ours, NSString *metal)
{
	compared++;
	if (strcmp(ours, metal ? metal.UTF8String : "")) {
		bad++;
		printf("%s: %s is %s, Metal says %s\n", f, what, ours, metal.UTF8String);
	}
}

static void
same_type(const char *f, const char *what, const struct rwa_signature_type *ours, id metal)
{
	same(f, what, ours->data_type, [metal dataType]);
	if (ours->data_type != MTLDataTypeStruct || [metal dataType] != MTLDataTypeStruct)
		return;
	NSArray *members = [metal members];

	same_name(f, what, ours->name, [metal typeName]);
	same(f, "a member count", ours->member_count, members.count);
	for (unsigned i = 0; i < ours->member_count && i < members.count; i++) {
		MTLStructMember *m = members[i];

		same_name(f, "a member's name", ours->members[i].name, m.name);
		same(f, m.name.UTF8String, ours->members[i].data_type, m.dataType);
		same(f, "a member's offset", ours->members[i].offset, m.offset);
	}
}

int
main(int argc, char **argv)
{
	@autoreleasepool {
		void *lib = argc > 2 ? dlopen(argv[1], RTLD_NOW) : NULL;
		__typeof__(&rwa_module_signature) signature =
		    lib ? (__typeof__(&rwa_module_signature))dlsym(lib, "rwa_module_signature") : NULL;
		NSError *error = nil;
		id<MTLDevice> device = MTLCreateSystemDefaultDevice();

		if (!signature) {
			printf("%s\n", lib ? "no rwa_module_signature" : dlerror());
			return 1;
		}
		if (!device) {
			puts("SKIPPED: no Metal device");
			return 77;
		}
		id<MTLLibrary> library = [device newLibraryWithSource:
		    [NSString stringWithContentsOfFile:@(argv[2]) encoding:NSUTF8StringEncoding error:nil]
		    options:nil error:&error];
		if (!library) {
			puts(error.description.UTF8String);
			return 1;
		}
		static struct rwa_signature s;
		unsigned functions = 0, refused = 0;

		for (NSString *name in library.functionNames) {
			id f = [library newFunctionWithName:name];
			NSData *air = [f bitcodeData];
			NSArray *arguments = [f arguments];
			char why[256] = "";
			const char *n = name.UTF8String;

			if (signature(air.bytes, air.length, n, &s, why, sizeof(why)) != 0) {
				/* right only where Metal has no answer either */
				printf("%s: %s\n", n, why);
				refused++;
				bad += arguments.count != 0 || [f returnType] != nil;
				continue;
			}
			functions++;
			same_type(n, "what it returns", &s.returns, [f returnType]);
			same(n, "the argument count", s.argument_count, arguments.count);
			for (unsigned i = 0; i < s.argument_count && i < arguments.count; i++) {
				MTLArgument *a = arguments[i];

				same_name(n, "an argument's name", s.arguments[i].name, a.name);
				if (a.type == MTLArgumentTypeSampler)   /* Metal describes no sampler */
					same(n, "a sampler", s.arguments[i].type.data_type, MTLDataTypeSampler);
				else
					same_type(n, a.name.UTF8String, &s.arguments[i].type,
						  [(id)a dataTypeDescription]);
			}
		}
		printf("%u functions, %u values compared, %u refused, %d wrong\n", functions, compared,
		       refused, bad);
		return bad != 0;
	}
}
