/* SPDX-License-Identifier: BSD-2-Clause */
/*
 * The driver's -arguments and -returnType of a stitchable function, with the call that
 * killed SBRendererService: +[CIKernel kernelsWithString:]. Metal's own lookup is turned
 * into the nothing it is on the phone, where there is no compiler to ask; signature.inc is
 * the driver's own code, cut out of hakiosmetal_air.m by tests/test_metal_signature.py.
 *   signature_objects_test LIBHAKIOSAIR on|off|metal
 * "off" is the phone without the driver's answer, "metal" is this Mac with nothing changed.
 */
#import <CoreImage/CoreImage.h>
#import <Metal/Metal.h>
#include <dlfcn.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <stdio.h>

#define rw_print printf
#define HakiosMetalDevice NSObject
#include "signature.inc"

@interface NSObject (signature_objects_test)
- (id)arguments;
- (id)returnType;
@end

static void nothing(id self, SEL cmd) { (void)self; (void)cmd; }

int
main(int argc, char **argv)
{
	@autoreleasepool {
		id<MTLDevice> device = MTLCreateSystemDefaultDevice();
		void *lib = argc > 2 ? dlopen(argv[1], RTLD_NOW) : NULL;

		if (device == nil) {
			puts("SKIPPED: no Metal device");
			return 77;
		}
		*(void **)&mesa.module_signature = lib ? dlsym(lib, "rwa_module_signature") : NULL;
		if (argc > 2 && strcmp(argv[2], "metal")) {
			class_replaceMethod(objc_lookUpClass("_MTLFunctionInternal"),
					    sel_getUid("initializeStitchableFunctionMetadata"), (IMP)nothing, "v@:");
		}
		if (argc > 2 && !strcmp(argv[2], "on")) {
			ensure_function_signature();
		}

		NSError *error = nil;
		id<MTLLibrary> library = [device newLibraryWithSource:
		    @"[[stitchable]] float4 f(float4 a, float k) { return a * k; }\n"
		    @"[[visible]] float4 g(float4 a) { return a; }\n"
		    @"kernel void h(device float *b [[buffer(3)]]) { b[0] = 1; }" options:nil error:&error];
		id f = [library newFunctionWithName:@"f"], g = [library newFunctionWithName:@"g"],
		   h = [library newFunctionWithName:@"h"];

		printf("f: %lu arguments, returns %lu; again the same objects: %d; bindings: %lu\n",
		       (unsigned long)[[f arguments] count], (unsigned long)[[f returnType] dataType],
		       [f arguments] == [f arguments] && [f returnType] == [f returnType],
		       (unsigned long)[[f performSelector:sel_getUid("bindings")] count]);
		printf("g: %lu arguments; h: %lu\n", (unsigned long)[[g arguments] count],
		       (unsigned long)[[h arguments] count]);
		fflush(stdout);

		NSArray *kernels = [CIKernel kernelsWithString:
		    @"kernel vec4 mix2(sampler a, __sample b, float k, vec3 t) { return mix(sample(a, samplerCoord(a)), b, k) + t.xyzz; }\n"
		    @"kernel vec2 move(vec2 d, __color c) { return destCoord() + d * c.x; }\n"
		    @"kernel vec4 tint(__sample s, __color c, __table sampler lut) { return s * c * sample(lut, vec2(0.5)); }"];

		printf("%lu kernels:", (unsigned long)[kernels count]);
		for (CIKernel *k in kernels) {
			printf(" %s %s %s;", object_getClassName(k), [[k name] UTF8String],
			       [[[k valueForKey:@"parameters"] description] ?: @"-" UTF8String]);
		}
		printf("\n");
	}
	return 0;
}
