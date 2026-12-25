/* SPDX-License-Identifier: BSD-2-Clause */
/*
 * Prints everything MTLRenderPipelineReflection and MTLComputePipelineReflection say of
 * reflection.metal's functions: Metal's own ("metal") or the driver's classes over
 * rwa_module_reflection ("ours"). tests/test_metal_reflection.py compares the two texts.
 *   reflection_test LIBHAKIOSAIR metal|ours SOURCE.metal
 */
#import <Metal/Metal.h>
#import <objc/message.h>
#import <objc/runtime.h>
#include <dlfcn.h>
#define rw_print(...) fprintf(stderr, __VA_ARGS__)
#include "reflection.inc"

static void say_type(id t, int in);

static void
say_struct(MTLStructType *s, int in)
{
	for (MTLStructMember *m in s.members) {
		printf("%*s.%s at %lu type %lu id %lu\n", in, "", m.name.UTF8String, m.offset, m.dataType, m.argumentIndex);
		if ([[s memberByName:m.name] offset] != m.offset)
			printf("memberByName is wrong\n");
		say_type(m.structType, in + 2);
		say_type(m.arrayType, in + 2);
		say_type(m.pointerType, in + 2);
		say_type(m.textureReferenceType, in + 2);
	}
}

static void
say_type(id t, int in)
{
	if ([t isKindOfClass:[MTLStructType class]])
		say_struct(t, in);
	if ([t isKindOfClass:[MTLArrayType class]]) {
		MTLArrayType *a = t;
		printf("%*s[%lu] of %lu stride %lu ids %lu\n", in, "", a.arrayLength, a.elementType, a.stride, a.argumentIndexStride);
		say_type(a.elementStructType, in + 2);
		say_type(a.elementArrayType, in + 2);
		say_type(a.elementPointerType, in + 2);
		say_type(a.elementTextureReferenceType, in + 2);
	}
	if ([t isKindOfClass:[MTLPointerType class]]) {
		MTLPointerType *p = t;
		printf("%*s* to %lu access %lu align %lu size %lu set %d\n", in, "", p.elementType, p.access, p.alignment, p.dataSize,
		    p.elementIsArgumentBuffer);
		say_type(p.elementStructType, in + 2);
		say_type(p.elementArrayType, in + 2);
	}
	if ([t isKindOfClass:[MTLTextureReferenceType class]]) {
		MTLTextureReferenceType *x = t;
		printf("%*stexture of %lu type %lu access %lu depth %d\n", in, "", x.textureDataType, x.textureType, x.access, x.isDepthTexture);
	}
}

static void
say_bindings(const char *stage, NSArray *all)
{
	printf("%s\n", stage);
	for (id<MTLBinding> b in all) {
		if (!b.argument)
			continue;	/* a vertex descriptor's buffer */
		printf(" %s kind %ld index %lu access %lu used %d\n", b.name.UTF8String, b.type, b.index, b.access, b.used);
		/* told apart by protocol, as an application does */
		if ([b conformsToProtocol:@protocol(MTLBufferBinding)]) {
			id<MTLBufferBinding> x = (id)b;
			printf("  buffer align %lu size %lu type %lu\n", x.bufferAlignment, x.bufferDataSize, x.bufferDataType);
			say_type(x.bufferStructType, 4);
			say_type(x.bufferPointerType, 4);
		}
		if ([b conformsToProtocol:@protocol(MTLTextureBinding)]) {
			id<MTLTextureBinding> x = (id)b;
			printf("  texture type %lu of %lu depth %d array %lu\n", x.textureType, x.textureDataType, x.depthTexture, x.arrayLength);
		}
		if ([b conformsToProtocol:@protocol(MTLThreadgroupBinding)]) {
			id<MTLThreadgroupBinding> x = (id)b;
			printf("  threadgroup align %lu size %lu\n", x.threadgroupMemoryAlignment, x.threadgroupMemoryDataSize);
		}
	}
}

int
main(int argc, char **argv)
{
	@autoreleasepool {
		void *lib = argc > 3 ? dlopen(argv[1], RTLD_NOW) : NULL;
		id<MTLDevice> gpu = MTLCreateSystemDefaultDevice();
		BOOL ours = lib && !strcmp(argv[2], "ours");
		NSError *error = nil;

		if (!lib)
			return 1;
		if (!gpu) {
			puts("SKIPPED: no Metal device");
			return 77;
		}
		*(void **)&mesa.module_reflection = dlsym(lib, "rwa_module_reflection");
		*(void **)&mesa.reflection_free = dlsym(lib, "rwa_reflection_free");
		id<MTLLibrary> library = [gpu newLibraryWithSource:[NSString stringWithContentsOfFile:@(argv[3])
		    encoding:NSUTF8StringEncoding error:nil] options:nil error:&error];
		MTLFunctionConstantValues *values = [MTLFunctionConstantValues new];
		bool yes = true, no = false;
		[values setConstantValue:&yes type:MTLDataTypeBool atIndex:0];
		[values setConstantValue:&no type:MTLDataTypeBool atIndex:1];
		id<MTLFunction> f[3];
		static NSString *const names[3] = { @"reflect_vertex", @"reflect_fragment", @"reflect_kernel" };
		for (unsigned i = 0; i < 3; i++) {
			if (!(f[i] = [library newFunctionWithName:names[i] constantValues:values error:&error])) {
				puts(error.description.UTF8String);
				return 1;
			}
		}
		MTLRenderPipelineReflection *render = nil;
		MTLComputePipelineReflection *compute = nil;
		const NSUInteger options = MTLPipelineOptionBindingInfo | MTLPipelineOptionBufferTypeInfo;
		if (ours) {
			render = [[B2LRenderReflection alloc] initWithVertex:f[0] fragment:f[1]];
			compute = [[B2LComputeReflection alloc] initWithKernel:f[2]];
			if ([render vertexBindings] != [render vertexArguments] || !render.description || !compute.description)
				return 1;
		} else {
			MTLVertexDescriptor *v = [MTLVertexDescriptor new];
			v.attributes[0].format = MTLVertexFormatFloat3;
			v.attributes[0].bufferIndex = 20;
			v.attributes[3].format = MTLVertexFormatFloat2;
			v.attributes[3].bufferIndex = 20;
			v.layouts[20].stride = 20;
			MTLRenderPipelineDescriptor *d = [MTLRenderPipelineDescriptor new];
			d.vertexFunction = f[0];
			d.fragmentFunction = f[1];
			d.vertexDescriptor = v;
			d.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
			if (![gpu newRenderPipelineStateWithDescriptor:d options:options reflection:&render error:&error] ||
			    ![gpu newComputePipelineStateWithFunction:f[2] options:options reflection:&compute error:&error]) {
				puts(error.description.UTF8String);
				return 1;
			}
		}
		say_bindings("vertex", render.vertexBindings);
		say_bindings("fragment", render.fragmentBindings);
		say_bindings("kernel", compute.bindings);
	}
	return 0;
}
