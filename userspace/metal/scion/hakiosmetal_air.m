/*
 * The device object of a Metal driver for this port, as a real library.
 *
 * What Metal demands of a plugin's device class was measured rather than guessed
 * (docs/metal.md section 10): `MTLAddDevice` (0x181a1875c) wants an object that comes back
 * non-nil from -initWithAcceleratorPort:, conforms to MTLDevice and MTLDeviceSPI -- both
 * asserted, both fatal -- and answers -featureProfile, -maxBufferLength and
 * -supportsVertexAmplificationCount:. Four methods. Everything else in the registration
 * path, including the 64-field limits table and the 42 feature queries, _MTLDevice fills
 * in itself once -featureProfile answers.
 *
 * Three decisions in how this is written, each for a measured reason:
 *
 *   - The class is declared in SOURCE, not built with objc_allocateClassPair as the probes
 *     did. That needs the private class symbol at link time, and it is bindable: IOGPU
 *     itself imports `_OBJC_CLASS_$__MTLDevice` together with its metaclass. Only the name
 *     is declared here -- nothing about Apple's 36 ivars or their offsets, which belong to
 *     Metal 306.6.4 and are nowhere written down. Our own ivars are placed by the runtime
 *     after Apple's, which is what the non-fragile ABI is for.
 *   - `<MTLDeviceSPI>` is declared at RUNTIME, with class_addProtocol. The protocol is
 *     private and requires 337 instance methods; writing that declaration out would mean
 *     copying 337 signatures we do not implement, and the only thing the two assertions in
 *     MTLAddDevice read is conformsToProtocol:. One call says the same thing truthfully.
 *     MTLDeviceSPI adopts MTLDevice, so one declaration satisfies both.
 *   - -initWithAcceleratorPort: opens this port's OWN gpu service, `HakiosGPU`, the way
 *     Mesa's shim does (tools/mesa/hakios-drm/hakios.drm.c: IOServiceOpen with type 0,
 *     then msm-shaped requests through IOConnectCallStructMethod). That is the road the
 *     resource layer will take, and it already carries Mesa's own dispatches today. The
 *     IOGPU road was measured shut: IOServiceOpen on our IOAcceleratorES service with
 *     Apple's type 1 answers kIOReturnUnsupported.
 *
 * The first resource is here too. A Metal buffer on this port is a GEM allocation of the
 * kernel's own gpu driver, made and mapped exactly the way Mesa's shim makes and maps one
 * (tools/mesa/hakios-drm/hakios.drm.c): kMsmGemNew (0x42) for the memory, MSM_INFO_GET_IOVA
 * through kMsmGemInfo (0x43) for the address the GPU sees, IOConnectMapMemory64 for the
 * address the processor sees, kDrmGemClose (0x09) to give it back. The kernel makes that
 * memory write-combined, with no cache of this processor between the program and what the
 * GPU reads, which is also why -didModifyRange: has nothing to do.
 *
 * Metal.framework has no `_MTLBuffer` to inherit -- only `_MTLResource`, a thin base over
 * `_MTLObjectWithLabel` -- so the buffer class is ours, as it is in Apple's own drivers
 * (`IOGPUMetalBuffer`, `AGXA11FamilyBuffer`).
 *
 * The compute path is here too, and it is where subsystem (1) finally carries something.
 * Metal hands a driver one function's LLVM module through -[_MTLFunction bitcodeData], and
 * those bytes were checked against our own AIR reader over all eleven functions of
 * AV1SW.metallib -- same lengths, same checksums (docs/metal.md 10.12). The front end that
 * reads them lives in Mesa, so the compiling and the dispatching are asked of
 * /redwood/lib/libhakiosair.dylib through the contract in tools/mesa/air/air_metal.h.
 *
 * That library is loaded with dlopen rather than linked, for a measured reason: the device
 * object must exist even when there is no GPU. The port starts the Adreno only with the
 * boot argument gpu=1, and a device that refuses to be created at all would take Metal's
 * whole discovery down with it; a device that answers its name and its limits and refuses
 * to make a pipeline is the truthful object in that case.
 *
 * Ordering is Metal's, not Gallium's: an encoder RECORDS its dispatches and the command
 * buffer runs them when it is committed. Dispatching as they are encoded would be less
 * code and would quietly reorder work an application committed in a particular order.
 *
 * Depth and stencil are here, and what that amounts to is four things: a texture of a depth
 * pixel format, an MTLDepthStencilState over the private _MTLDepthStencilState (whose SPI
 * has four methods Apple leaves answering NO, overridden here with the truth about the
 * descriptor), the render pass descriptor's depth and stencil attachments, and the
 * depth-range half of -setViewport:, which is the only thing in Metal that moves this
 * driver's quad in z at all.
 *
 * ARGUMENT BUFFERS are here, and what they are here is a RECORDER: Metal's encoder writes
 * 8-byte handles into a buffer and those are an Apple GPU's descriptors, so this driver
 * records (resource, Metal id) against (destination buffer, destination offset) instead
 * and the draw binds every member the pipeline's shaders declare. The buffer's contents
 * are never read, and an argument buffer the application did not fill through an encoder
 * is refused BY NAME (docs/air.md 8.2, and the MTLArgumentEncoder implementation at the
 * end of this file).
 *
 * BUFFER OFFSETS are honoured, which they were not: Metal's own `offset:` is recorded at
 * the encoder and judged at the draw, where the pipeline says whether an index is a
 * stream, a set or a buffer argument. A `constant` one is served at any offset -- the
 * compiler library uploads the block when the GPU cannot fetch from that offset -- and a
 * `device` one the GPU cannot fetch from is refused by name, because the shader may write
 * it and a copy would lose the writes.
 *
 * What is NOT here, and is not pretended: heaps, blit encoders, events, multisample
 * resolve, and the rectangle half of a viewport -- the rest of docs/metal.md 10.8.
 *
 * Every line this file writes carries the PROCESS it was written by
 * (`hakiosmetal[progname pid]:`, see rw_print): a driver is a library, four or five
 * Metal clients are alive in one boot of this port, and a refusal nobody can attribute
 * is half a refusal.
 */

#import <Foundation/Foundation.h>
#import <Metal/Metal.h>          /* for MTLSize and the public enumerations, nothing private */
#import <objc/message.h>
#import <objc/runtime.h>
#include <pthread.h>   /* B2L (B1L-0109) */
#define B2L_QUIET 1   /* B2L (B1L-0110): the repeated diagnostic lines (blend, vertex descriptor, B2L fc) off */
#include <IOKit/IOKitLib.h>
#include <IOSurface/IOSurfaceRef.h>   /* B2L (B1L-0132) */
#include <dlfcn.h>
#include <ptrauth.h>

#include "hakios.drawable.h"
#include "b2l_texture_layout.h"   /* B2L */
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/sysctl.h>
#include <mach/mach.h>   /* B2L (B1L-0238): vm_region_64 */
#include <libkern/OSCacheControl.h>   /* B2L (B1L-0345): sys_icache_invalidate */
#include <unistd.h>
#include <sys/stat.h>   /* B1L-0456 */
#include <errno.h>      /* B1L-0466 */
#include <setjmp.h>     /* B1L-0470 */
#include <signal.h>     /* B1L-0470 */
#include <pwd.h>
#include "b2l_cache_dir.h"

/* The contract with Mesa's side, copied here rather than included: this file is built by
 * userland/build.sh, which knows nothing of Mesa's tree, and the declarations are few.
 * tools/mesa/air/air_metal.h is the original and explains each call. */
struct rwa_device;
struct rwa_buffer;
struct rwa_texture;
struct rwa_sampler;
struct rwa_compute;
struct rwa_compute_info {
	unsigned max_threads_per_group, thread_execution_width, static_shared_bytes;
	unsigned buffers, textures, samplers;
	/* which of those buffer indices are ARGUMENT BUFFERS, one bit each: Metal has one
	 * buffer table and an index in it is either a set or an argument. Appended, so
	 * every field above keeps the offset this file already reads -- and this file and
	 * the library still have to be rebuilt together. */
	unsigned argbuf_mask;
};
struct rwa_texture_shape {
	unsigned pixel_format, type, width, height, depth;
	unsigned array_length, mip_levels, sample_count, usage;
};
struct rwa_sampler_state {
	unsigned address[3];
	unsigned min_filter, mag_filter, mip_filter, compare_function, max_anisotropy;
	unsigned normalized_coordinates;
	float lod_min, lod_max;
};
struct rwa_bindings {
	struct rwa_buffer *const *buffers;
	unsigned buffer_count;
	struct rwa_texture *const *textures;
	unsigned texture_count;
	struct rwa_sampler *const *samplers;
	unsigned sampler_count;
};
/* ARGUMENT BUFFERS. There is no argument buffer to write on this driver: the frontend
 * resolves every member of a set to a binding while translating, and Metal's 8-byte
 * handles are an Apple GPU's descriptors, which a Gallium driver cannot read. So
 * MTLArgumentEncoder RECORDS (resource, Metal id) against (destination buffer,
 * destination offset) and the draw binds what it finds -- air_metal.h carries the whole
 * of why, including why an argument buffer nobody encoded has to be refused by name. */
#define RWA_MAX_ARGBUF_MEMBERS 64
enum rwa_argbuf_kind {
	RWA_ARGBUF_BUFFER = 0,
	RWA_ARGBUF_TEXTURE = 1,
	RWA_ARGBUF_SAMPLER = 2,
	RWA_ARGBUF_VALUE = 3,    /* B2L: a plain value, written through -constantDataAtIndex: */
};
struct rwa_argbuf_member {
	unsigned id;             /* Metal's [[id(n)]], which the application names */
	unsigned kind;           /* enum rwa_argbuf_kind */
	unsigned index;          /* the flat index the frontend allocated */
	unsigned write;
	unsigned offset;         /* B2L: the member's place in the set, in bytes */
	char name[48];
};
struct rwa_argbuf_layout {
	unsigned metal_index;    /* the [[buffer(n)]] the set is bound at */
	unsigned encoded_length; /* 8 bytes per member the set declares: Apple's own number */
	unsigned alignment;
	unsigned member_count;
	struct rwa_argbuf_member members[RWA_MAX_ARGBUF_MEMBERS];
};
/* B2L: what a stitchable function takes and returns (rwa_module_signature) */
struct rwa_signature_member {
	char name[64];
	unsigned data_type;      /* MTLDataType, 0 for none */
	unsigned offset;
};
struct rwa_signature_type {
	unsigned data_type;
	char name[64];
	unsigned member_count;
	struct rwa_signature_member members[16];
};
struct rwa_signature_argument {
	char name[64];
	struct rwa_signature_type type;
};
struct rwa_signature {
	struct rwa_signature_type returns;
	unsigned argument_count;
	struct rwa_signature_argument arguments[64];
};
/* B2L: the bindings of one stage of a pipeline (rwa_module_reflection; air_metal.h says more) */
struct rwa_reflect_type {
	unsigned data_type;        /* MTLDataType: 1 struct, 2 array, 58 texture, 59 sampler, 60 pointer ... */
	const char *name;          /* a struct member's */
	unsigned offset;           /* a struct member's, bytes */
	unsigned id;               /* a member of an argument buffer: its [[id(n)]], counted from its struct's */
	const struct rwa_reflect_type *next, *inner;
	unsigned count, stride, id_stride;             /* an array's */
	unsigned size, align, access, is_set;    /* a pointer's: of what it points to */
	unsigned texture_type, texture_data_type;      /* a texture's; its access is above */
	unsigned depth;
};
struct rwa_reflect_binding {
	const char *name;
	unsigned kind;             /* MTLBindingType: 0 buffer, 1 threadgroup memory, 2 texture, 3 sampler */
	unsigned index, access, array_length;
	unsigned used;
	const struct rwa_reflect_type *type;   /* a buffer's: the pointer; a texture's */
};
struct rwa_reflection {
	unsigned binding_count;
	struct rwa_reflect_binding *bindings;
};
/* Metal's buffer table for one stage: what is bound at each index AND AT WHAT OFFSET,
 * which `rwa_bindings.buffers` has no room for. One array for both of the things an
 * offset means, because Metal has one -setFragmentBuffer:offset:atIndex: behind both: for
 * an argument buffer it is WHICH ENCODING in that buffer to read, and for a buffer
 * argument it is which block of it the shader's pointer starts at. The library serves a
 * `constant` one at any offset (uploading when the GPU cannot fetch from it) and refuses
 * a `device` one the GPU cannot fetch from, by name -- air_metal.h says why. */
struct rwa_buffer_bind {
	struct rwa_buffer *buffer;   /* what the application bound at this Metal index */
	size_t offset;               /* Metal's own `offset:` */
};
struct rwa_render;
struct rwa_depth_stencil;
/* MTLVertexDescriptor's two arrays, indexed by Metal's own indices: attributes[n] by the
 * shader's [[attribute(n)]] and layouts[k] by the buffer index an attribute names. A
 * format of MTLVertexFormatInvalid (0) is "not configured", which is what a fresh
 * MTLVertexDescriptor holds everywhere, so a zeroed shape carries no layout at all. */
#define RWA_MAX_VERTEX_ATTRIBUTES 31
#define RWA_MAX_VERTEX_BUFFERS    31
struct rwa_vertex_attribute {
	unsigned format, offset, buffer_index;
};
struct rwa_vertex_layout {
	unsigned stride, step_function, step_rate;
};
/* MTLRenderPipelineColorAttachmentDescriptor's blend half, per colour attachment, as
 * Metal's own numbers: the library maps MTLBlendFactor, MTLBlendOperation and
 * MTLColorWriteMask by table and refuses what it cannot serve by name. `write_mask` is
 * MTLColorWriteMask, whose bits run the OTHER WAY from Gallium's colormask (Metal's Red is
 * 1 << 3) -- which is the library's business and not this driver's: this passes the number
 * Metal gave it and reverses nothing. */
struct rwa_color_blend {
	unsigned blending_enabled;
	unsigned rgb_blend_operation, alpha_blend_operation;
	unsigned source_rgb_blend_factor, destination_rgb_blend_factor;
	unsigned source_alpha_blend_factor, destination_alpha_blend_factor;
	unsigned write_mask;
};
struct rwa_render_shape {
	unsigned color_format[8];
	unsigned color_count;
	unsigned depth_format;
	unsigned stencil_format;
	unsigned sample_count;
	struct rwa_vertex_attribute vertex_attribute[RWA_MAX_VERTEX_ATTRIBUTES];
	struct rwa_vertex_layout vertex_layout[RWA_MAX_VERTEX_BUFFERS];
	/* APPENDED, 260 bytes at the END: every field above keeps the offset this driver
	 * already writes. A field inserted in the MIDDLE of a struct shared with the library
	 * has cost this port twice -- a primitive type that arrived as 1871292816, and
	 * struct air_resource growing by eight bytes so that every resource after the first
	 * was read eight bytes early. `color_blend_count` of 0 means this shape carries NO
	 * blend state, which is blending off and all four channels written; a zeroed entry
	 * cannot stand in for that, because MTLColorWriteMaskNone is 0 and Metal's default
	 * writeMask is All. */
	struct rwa_color_blend color_blend[8];
	unsigned color_blend_count;
};
struct rwa_render_info {
	unsigned vertex_buffers, fragment_buffers, fragment_textures, fragment_samplers;
	unsigned generated_vertex_stage;
	unsigned fragment_writes_depth;
	/* what the vertex descriptor became: how many elements were built, the Metal
	 * attribute index of each (in driver_location order, which is the shader's and not
	 * Metal's), how many stream slots a draw must cover and which of them are fetched
	 * from. The mask is what splits Metal's one buffer table at the draw. */
	unsigned vertex_attribute_count;
	unsigned vertex_attribute_index[16];
	unsigned vertex_streams;
	unsigned vertex_stream_mask;
	/* and which buffer indices of each stage are argument buffers. Metal's one table per
	 * stage now holds three things -- a vertex stream, a buffer argument and a set --
	 * and only the shader and the vertex descriptor together say which an index is. */
	unsigned vertex_argbuf_mask;
	unsigned fragment_argbuf_mask;
	/* and what the blend state became: one bit per attachment that ends up blending, and
	 * four bits per attachment of colour write mask in GALLIUM's order (R 0x1 .. A 0x8),
	 * which is MTLColorWriteMask's reversed. Printed rather than trusted: for any mask
	 * but All, None, green|blue and red|alpha these four bits MUST differ from the
	 * writeMask this driver passed, so a log line where they agree is a log line saying
	 * the bits were never reversed. Filled in BY the library, so this struct must not be
	 * shorter than the library's. */
	unsigned blend_enabled_mask;
	unsigned color_write_masks;
};
struct rwa_vertex_stream {
	struct rwa_buffer *buffer;
	size_t offset;
};
struct rwa_stencil_face {
	unsigned compare_function;
	unsigned stencil_fail_operation;
	unsigned depth_fail_operation;
	unsigned depth_stencil_pass_operation;
	unsigned read_mask, write_mask;
};
struct rwa_depth_stencil_state {
	unsigned depth_compare_function;
	unsigned depth_write_enabled;
	struct rwa_stencil_face front, back;
};
struct rwa_draw {
	struct rwa_texture *const *color;
	unsigned color_count;
	const float *clear_color;
	struct rwa_texture *depth;
	const float *clear_depth;
	const unsigned *clear_stencil;
	const struct rwa_depth_stencil *depth_stencil;
	unsigned stencil_reference[2];
	const float *depth_range;
	struct rwa_bindings vertex;
	struct rwa_bindings fragment;
	unsigned primitive;
	unsigned vertex_start, vertex_count;
	/* the indexed forms: -drawIndexedPrimitives: and its instanced ones. Appended, as
	 * air_metal.h says, so that every field above keeps the offset this driver already
	 * reads -- but the library and this file still have to be rebuilt together, and
	 * `vertex_count` is the INDEX count for an indexed draw (there is deliberately no
	 * second count field for the two to disagree in). */
	struct rwa_buffer *index_buffer;
	unsigned index_type;
	size_t index_buffer_offset;
	int base_vertex;
	unsigned instance_count;
	unsigned base_instance;
	/* the vertex streams: -setVertexBuffer:offset:atIndex:, indexed by that index, and
	 * a second array beside `vertex.buffers` because a stream carries an OFFSET and is
	 * checked against the layout rather than against the shader's [[buffer(n)]]. Both
	 * come off the one table Metal has, and the pipeline's vertex_stream_mask says
	 * which index belongs to which side. */
	const struct rwa_vertex_stream *vertex_streams;
	unsigned vertex_stream_count;
	/* Metal's buffer table for each stage: the offsets `vertex.buffers` and
	 * `fragment.buffers` have nowhere to put -- an argument buffer's encoding offset
	 * and a buffer argument's own offset alike. APPENDED rather than put inside
	 * rwa_bindings, which is embedded by value above: a field added there would move
	 * `primitive` and every index field after it, which is how a primitive type once
	 * arrived as 1871292816. */
	const struct rwa_buffer_bind *vertex_buffer_table;
	unsigned vertex_buffer_table_count;
	const struct rwa_buffer_bind *fragment_buffer_table;
	unsigned fragment_buffer_table_count;
	/* B2L (B1L-0099): the viewport's rectangle and the scissor, appended as air_metal.h appends them */
	const float *b2l_viewport;     /* NULL, or { x, y, width, height } */
	const int *b2l_scissor;        /* NULL, or { x, y, width, height } */
	/* B2L (B1L-0129): appended -- Metal's load action is per colour attachment */
	const float *b2l_clear_colors; /* NULL, or 8 x 4 floats */
	unsigned b2l_clear_mask;       /* the attachments to clear, one bit each */
	unsigned b2l_dontcare_mask;    /* B2L (B1L-0485): appended -- DontCare loads: colour 0-7, depth 8, stencil 9 */
	const float *b2l_blend_color;  /* beyond2lte: appended -- NULL, or four floats */
	/* beyond2lte: appended -- the encoder's rasterizer state, zeros being Metal's own defaults */
	unsigned b2l_cull;             /* MTLCullMode: none 0, front 1, back 2 */
	unsigned b2l_winding;          /* MTLWinding of a front face: clockwise 0, counter-clockwise 1 */
	unsigned b2l_depth_clamp;      /* MTLDepthClipMode: clip 0, clamp 1 */
	const float *b2l_depth_bias;   /* NULL, or { bias, slope scale, clamp } */
};

/*
 * The library's MTLVertexFormat table, checked against Apple's own header HERE, where the
 * SDK is in hand: tools/mesa/air/air_metal.c carries those numbers as literals (it has no
 * Metal headers to read them from), this file is compiled against
 * iPhoneOS16.5.sdk/System/Library/Frameworks/Metal.framework/Headers/MTLVertexDescriptor.h,
 * and a disagreement between the two would be a vertex fetched in the wrong format rather
 * than anything that fails. So it is a build failure of this driver instead.
 *
 * Nothing in this file switches on these names; they are asserted and otherwise the
 * numbers pass through as the application gave them, exactly as MTLPixelFormat does.
 */
_Static_assert((int)MTLVertexFormatInvalid == 0 && (int)MTLVertexFormatUChar2 == 1 &&
		   (int)MTLVertexFormatChar2 == 4 &&
		   (int)MTLVertexFormatUChar2Normalized == 7 &&
		   (int)MTLVertexFormatChar2Normalized == 10,
	       "MTLVertexFormat's 8-bit forms are not where air_metal.c's table has them");
_Static_assert((int)MTLVertexFormatUShort2 == 13 && (int)MTLVertexFormatShort2 == 16 &&
		   (int)MTLVertexFormatUShort2Normalized == 19 &&
		   (int)MTLVertexFormatShort2Normalized == 22 &&
		   (int)MTLVertexFormatHalf2 == 25,
	       "MTLVertexFormat's 16-bit forms are not where air_metal.c's table has them");
_Static_assert((int)MTLVertexFormatFloat == 28 && (int)MTLVertexFormatFloat4 == 31 &&
		   (int)MTLVertexFormatInt == 32 && (int)MTLVertexFormatUInt == 36 &&
		   (int)MTLVertexFormatInt1010102Normalized == 40 &&
		   (int)MTLVertexFormatUInt1010102Normalized == 41 &&
		   (int)MTLVertexFormatUChar4Normalized_BGRA == 42,
	       "MTLVertexFormat's 32-bit forms are not where air_metal.c's table has them");
_Static_assert((int)MTLVertexFormatUChar == 45 && (int)MTLVertexFormatChar == 46 &&
		   (int)MTLVertexFormatUCharNormalized == 47 &&
		   (int)MTLVertexFormatCharNormalized == 48 &&
		   (int)MTLVertexFormatUShort == 49 && (int)MTLVertexFormatShort == 50 &&
		   (int)MTLVertexFormatUShortNormalized == 51 &&
		   (int)MTLVertexFormatShortNormalized == 52 &&
		   (int)MTLVertexFormatHalf == 53,
	       "MTLVertexFormat's one-component forms are not where air_metal.c's table "
	       "has them");
_Static_assert((int)MTLVertexStepFunctionConstant == 0 &&
		   (int)MTLVertexStepFunctionPerVertex == 1 &&
		   (int)MTLVertexStepFunctionPerInstance == 2 &&
		   (int)MTLVertexStepFunctionPerPatch == 3 &&
		   (int)MTLVertexStepFunctionPerPatchControlPoint == 4,
	       "MTLVertexStepFunction is not what air_metal.c's refusals name");

/*
 * THE BLEND ENUMERATIONS, asserted for the same reason and with more riding on it: the
 * compiler library maps all three BY TABLE, and if Apple's numbering were not what those
 * tables assume the result would be a composite with the wrong arithmetic in it rather
 * than anything that fails. MTLBlendFactor and pipe_blendfactor agree on only two of
 * nineteen values, so there is no cast to fall back on and no accident that would be
 * harmless.
 *
 * This is one of the two independent sources for the numbering, and it is the one that
 * can be made into a BUILD FAILURE: the SDK header compiled against here is
 * iPhoneOS16.5.sdk's own MTLRenderPipeline.h, the release this driver runs on.
 *
 * MTLColorWriteMask is the one to look at twice. Its bits run from Alpha at 1 << 0 up to
 * Red at 1 << 3, which is the OPPOSITE ORDER from Gallium's colormask, where red is 0x1.
 * Four of the sixteen masks are palindromes and survive the confusion -- None, All,
 * green|blue and red|alpha -- so a driver that got this backwards would still pass any
 * test built out of "write everything" and "write nothing".
 */
_Static_assert((int)MTLBlendFactorZero == 0 && (int)MTLBlendFactorOne == 1 &&
		   (int)MTLBlendFactorSourceColor == 2 &&
		   (int)MTLBlendFactorOneMinusSourceColor == 3 &&
		   (int)MTLBlendFactorSourceAlpha == 4 &&
		   (int)MTLBlendFactorOneMinusSourceAlpha == 5 &&
		   (int)MTLBlendFactorDestinationColor == 6 &&
		   (int)MTLBlendFactorOneMinusDestinationColor == 7 &&
		   (int)MTLBlendFactorDestinationAlpha == 8 &&
		   (int)MTLBlendFactorOneMinusDestinationAlpha == 9 &&
		   (int)MTLBlendFactorSourceAlphaSaturated == 10 &&
		   (int)MTLBlendFactorBlendColor == 11 &&
		   (int)MTLBlendFactorOneMinusBlendColor == 12 &&
		   (int)MTLBlendFactorBlendAlpha == 13 &&
		   (int)MTLBlendFactorOneMinusBlendAlpha == 14,
	       "MTLBlendFactor's served values are not where air_metal.c's table has them");
_Static_assert((int)MTLBlendFactorSource1Color == 15 &&
		   (int)MTLBlendFactorOneMinusSource1Color == 16 &&
		   (int)MTLBlendFactorSource1Alpha == 17 &&
		   (int)MTLBlendFactorOneMinusSource1Alpha == 18,
	       "MTLBlendFactor's refused values are not where air_metal.c's refusals name "
	       "them, so a refusal would name the wrong factor");
_Static_assert((int)MTLBlendOperationAdd == 0 && (int)MTLBlendOperationSubtract == 1 &&
		   (int)MTLBlendOperationReverseSubtract == 2 &&
		   (int)MTLBlendOperationMin == 3 && (int)MTLBlendOperationMax == 4,
	       "MTLBlendOperation is not the identity air_metal.c's table states it is");
_Static_assert((int)MTLColorWriteMaskNone == 0 && (int)MTLColorWriteMaskAlpha == 1 &&
		   (int)MTLColorWriteMaskBlue == 2 && (int)MTLColorWriteMaskGreen == 4 &&
		   (int)MTLColorWriteMaskRed == 8 && (int)MTLColorWriteMaskAll == 0xf,
	       "MTLColorWriteMask's bits are not the reverse of Gallium's colormask, which "
	       "is what air_metal.c's table is");

/*
 * AND THE SHAPE OF THE TWO STRUCTS THIS FILE TYPES OUT BY HAND, which is the bug this
 * port has paid for twice: a primitive type that arrived as 1871292816, and struct
 * air_resource growing by eight bytes so that every resource after the first was read
 * eight bytes early.
 *
 * The numbers below are the same numbers asserted in tools/mesa/air/air_metal.c against
 * the library's own definitions. Neither file can see the other's structs, so this is
 * not a comparison -- it is two independent statements of one agreement, and an edit to
 * one side alone fails to build on that side. The offsets are asserted as well as the
 * sizes, because the whole discipline here is that a new field goes on the END: a field
 * inserted in the middle keeps the size and moves everything after it, which is exactly
 * the failure that is invisible.
 */
_Static_assert(sizeof(struct rwa_color_blend) == 32 &&
		   sizeof(struct rwa_render_shape) == 1052 &&
		   offsetof(struct rwa_render_shape, vertex_attribute) == 48 &&
		   offsetof(struct rwa_render_shape, vertex_layout) == 420 &&
		   offsetof(struct rwa_render_shape, color_blend) == 792 &&
		   offsetof(struct rwa_render_shape, color_blend_count) == 1048,
	       "struct rwa_render_shape here is not the shape air_metal.c asserts: a field "
	       "was added in the middle, or only one of the two copies was rebuilt");
_Static_assert(sizeof(struct rwa_render_info) == 116 &&
		   offsetof(struct rwa_render_info, vertex_argbuf_mask) == 100 &&
		   offsetof(struct rwa_render_info, blend_enabled_mask) == 108,
	       "struct rwa_render_info here is not the shape air_metal.c asserts, and this "
	       "one the LIBRARY writes into: too short is a buffer overrun");

/*
 * WHOSE SENTENCE THIS IS. Every line this driver writes goes through here, and the reason
 * is an attribution that could not be made: a boot's log held
 *
 *     hakiosmetal: fragment buffer 2 at offset 1164: ...
 *     hakiosmetal: no drawable: pixel format 500 is not one ...
 *
 * one after the other, and four or five Metal clients were alive in that boot (backboardd,
 * SpringBoard, chronod and this port's own application). The drawable refusal was pinned on
 * backboardd only by reading QuartzCore's own os_log line beside it, which is a guess, and
 * the offset refusals could not be attributed at all. A driver is a library: its lines are
 * written by somebody else's process, and the process is the first thing a reader needs.
 *
 * So the prefix is `hakiosmetal[progname pid]:`, built once per process -- getprogname()
 * is the name launchd or the shell gave it, which is what the log's other lines carry too.
 *
 * It flushes, for the reason RW_ONCE below flushes: stdio to a console is block-buffered,
 * the processes that reach these sites are the ones that then abort, and a line written and
 * not flushed dies with the process. One flush per sentence costs nothing next to the draw
 * that provoked it.
 */
static void rw_print(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
/* and the one method this driver installs into Metal's own function class, whose reason
 * is a measurement and is written where it is done (the end of this file) */
static void ensure_function_encoder(void);

/* beyond2lte, diagnostic: a driver built with -DB2L_TRACE_PROG='"WeatherPoster"' says every draw of that one process,
 * with what the middle of its target holds afterwards. Never in the driver that stays on the phone: each line reads
 * the texture back and so waits for the GPU. */
#ifdef B2L_TRACE_PROG
static BOOL
b2l_tracing(void)
{
	static int on = -1;
	if (on < 0) {
		on = getprogname() != NULL && strcmp(getprogname(), B2L_TRACE_PROG) == 0;
	}
	return on;
}
#else
#define b2l_tracing() NO
#endif

/* `left` lines more of this kind go to the kernel's log, under `name` (userspace/metal/b2l_metal_say.c) */
static void
rw_vprint(const char *name, unsigned *left, const char *fmt, va_list args)
{
	static char who[96];
	va_list ap;

	if (who[0] == '\0') {
		snprintf(who, sizeof(who), "hakiosmetal[%s %d]", getprogname(), getpid());
	}
	printf("%s: ", who);
	va_copy(ap, args);
	vprintf(fmt, ap);
	va_end(ap);
	fflush(stdout);
	if (*left != 0) {
		char line[440];
		int n = snprintf(line, sizeof(line), "%s: ", who);
		va_copy(ap, args);
		vsnprintf(line + n, sizeof(line) - (size_t)n, fmt, ap);
		va_end(ap);
		size_t len = strlen(line);
		while (len && line[len - 1] == '\n') line[--len] = 0;
		--*left;
		(void)sysctlbyname(name, NULL, NULL, line, len);
	}
}

static void
rw_print(const char *fmt, ...)
{
	/* B2L (B1L-0080): in the window server nobody reads stdout; its first 3000 lines go to the kernel's log.
	 * B2L (B1L-0187): the other processes given a device (the plug-in's list) get 600 lines each */
	static unsigned left;
	static int counted;
	va_list ap;

	if (!counted) {
		counted = 1;
		left = getprogname() != NULL && strcmp(getprogname(), "backboardd") == 0 ? 3000u : b2l_tracing() ? 6000u : 600u;
	}
	va_start(ap, fmt);
	rw_vprint("kern.hakios.say", &left, fmt, ap);
	va_end(ap);
}

/* For what must not go unsaid because ordinary lines have used up the others: the window server has said its share
 * within a minute of the start, and refused a thousand video frames in silence. */
static void __attribute__((format(printf, 1, 2)))
rw_print_kept(const char *fmt, ...)
{
	static unsigned left = 200;
	va_list ap;

	va_start(ap, fmt);
	rw_vprint("kern.hakios.say_kept", &left, fmt, ap);
	va_end(ap);
}

static struct {
	void *handle;
	struct rwa_device *(*device_open)(char *, size_t);
	void (*device_close)(struct rwa_device *);
	const char *(*device_name)(struct rwa_device *);
	struct rwa_buffer *(*buffer_create)(struct rwa_device *, size_t, char *, size_t);
	void *(*buffer_map)(struct rwa_buffer *);
	size_t (*buffer_size)(struct rwa_buffer *);
	void (*buffer_destroy)(struct rwa_buffer *);
	struct rwa_compute *(*compute_create)(struct rwa_device *, const void *, size_t,
					      const char *, struct rwa_compute_info *, char *,
					      size_t);
	void (*compute_destroy)(struct rwa_compute *);
	struct rwa_texture *(*texture_create)(struct rwa_device *,
					      const struct rwa_texture_shape *, char *, size_t);
	int (*texture_write)(struct rwa_texture *, unsigned, unsigned, const unsigned[3],
			     const unsigned[3], const void *, size_t, char *, size_t);
	int (*texture_read)(struct rwa_texture *, unsigned, unsigned, const unsigned[3],
			    const unsigned[3], void *, size_t, char *, size_t);
	int (*depth_read)(struct rwa_texture *, unsigned, unsigned, const unsigned[3],
			  const unsigned[3], float *, uint8_t *, char *, size_t);
	void (*texture_destroy)(struct rwa_texture *);
	/* B2L (B1L-0104): a view in another format over the same memory, optional */
	struct rwa_texture *(*texture_view)(struct rwa_texture *, unsigned, char *, size_t);
	void (*texture_set_swizzle)(struct rwa_texture *, const unsigned char *);   /* beyond2lte: NULL in an older library */
	struct rwa_sampler *(*sampler_create)(struct rwa_device *,
					      const struct rwa_sampler_state *, char *, size_t);
	void (*sampler_destroy)(struct rwa_sampler *);
	int (*dispatch)(struct rwa_compute *, const struct rwa_bindings *,
			const unsigned[3], const unsigned[3], char *, size_t);
	void (*set_threadgroup_memory)(struct rwa_compute *, unsigned);   /* B2L (B1L-0092), optional */
	int (*dispatch_buffers)(struct rwa_compute *, const struct rwa_bindings *,
				const struct rwa_buffer_bind *, unsigned, const unsigned[3],
				const unsigned[3], char *, size_t);
	int (*dispatch_threads)(struct rwa_compute *, const struct rwa_bindings *,
				const struct rwa_buffer_bind *, unsigned, const unsigned[3],
				const unsigned[3], char *, size_t);   /* B2L, optional */
	int (*module_argbufs)(struct rwa_device *, const void *, size_t, const char *,
			      struct rwa_argbuf_layout *, unsigned, unsigned *, char *,
			      size_t);
	int (*module_signature)(const void *, size_t, const char *, struct rwa_signature *,
				char *, size_t);   /* B2L, optional */
	struct rwa_reflection *(*module_reflection)(const void *, size_t, const char *,
						    char *, size_t);   /* B2L, optional */
	void (*reflection_free)(struct rwa_reflection *);
	int (*argbuf_encode_buffer)(struct rwa_buffer *, size_t, unsigned,
				    struct rwa_buffer *, size_t, char *, size_t);
	int (*argbuf_encode_texture)(struct rwa_buffer *, size_t, unsigned,
				     struct rwa_texture *, char *, size_t);
	int (*argbuf_encode_sampler)(struct rwa_buffer *, size_t, unsigned,
				     struct rwa_sampler *, char *, size_t);
	unsigned (*argbuf_encoded_members)(const struct rwa_buffer *, size_t);
	struct rwa_render *(*render_create)(struct rwa_device *, const void *, size_t,
					    const char *, const void *, size_t, const char *,
					    const struct rwa_render_shape *,
					    struct rwa_render_info *, char *, size_t);
	void (*render_destroy)(struct rwa_render *);
	int (*render_draw)(struct rwa_render *, const struct rwa_draw *, char *, size_t);
	/* B2L (B1L-0070): a pass without a draw (rwa_render_clear), NULL in a library without it */
	int (*render_clear)(struct rwa_device *, const struct rwa_draw *, char *, size_t);
	/* beyond2lte: occlusion queries (rwa_visibility_begin and its two), NULL in a library without them */
	void *(*visibility_begin)(struct rwa_device *, int);
	void (*visibility_end)(struct rwa_device *, void *);
	unsigned long long (*visibility_result)(struct rwa_device *, void *, int);
	/* B2L (B1L-0074): submit without waiting (rwa_flush), NULL in a library without it */
	int (*flush)(struct rwa_device *);
	/* B2L (B1L-0105): a fence per command buffer, waited for off the render thread; optional */
	void *(*flush_fence)(struct rwa_device *);
	void (*b2l_set_linked)(unsigned, const void *const *, const size_t *, unsigned);   /* B2L (B1L-0234) */
	int (*fence_wait)(struct rwa_device *, void *, uint64_t);
	void (*fence_release)(struct rwa_device *, void *);
	struct rwa_depth_stencil *(*depth_stencil_create)(struct rwa_device *,
							  const struct rwa_depth_stencil_state *,
							  char *, size_t);
	void (*depth_stencil_destroy)(struct rwa_depth_stencil *);
	int (*finish)(struct rwa_device *, char *, size_t);
	/* B2L (B1L-0122): the blit encoder; optional */
	int (*texture_copy)(struct rwa_texture *, unsigned, unsigned, const unsigned[3], const unsigned[3],
			    struct rwa_texture *, unsigned, unsigned, const unsigned[3], char *, size_t);
	int (*texture_mipmaps)(struct rwa_texture *, char *, size_t);
	int (*texture_discard)(struct rwa_texture *);   /* B2L (B1L-0329), NULL with an older library */
	int (*buffer_copy)(struct rwa_buffer *, size_t, struct rwa_buffer *, size_t, size_t, char *, size_t);
	int (*buffer_fill)(struct rwa_buffer *, size_t, size_t, unsigned, char *, size_t);
	/* B2L (B1L-0123): views of some levels and slices; optional */
	struct rwa_texture *(*texture_view_range)(struct rwa_texture *, unsigned, unsigned, unsigned, unsigned, unsigned,
						  char *, size_t);
} mesa;

/* B2L (B1L-0259): ONE LOCK FOR THE GALLIUM CONTEXT. The library has one pipe_context per device and Gallium
 * contexts are not thread-safe, but SpringBoard draws, builds and frees pipelines from several threads at once:
 * 0258's crashes were panfrost_draw_vbo and jm_launch_draw_v7 reading ctx->prog[PIPE_SHADER_VERTEX] as NULL on
 * two different worker threads, which is what rwa_render_destroy's bind_vs_state(NULL) or another thread's
 * bind_vs_state leaves for an instant. Recursive, because commit's draws call methods that take it too.
 * shortcut: one lock for everything (compiles block draws); split it when the 40 fps work needs it. */
static pthread_mutex_t b2l_mesa_mu = PTHREAD_RECURSIVE_MUTEX_INITIALIZER;
/* B2L (B1L-0267, diagnostic): how long each place HOLDS the lock, outermost take only (the lock is recursive). The
 * table is touched only with the lock held. Said with the 5 s line: the 4 places that held it longest. */
static __thread unsigned b2l_hold_depth;
static __thread const char *b2l_hold_site;
static __thread uint64_t b2l_hold_t0;
static struct { const char *site; uint64_t ns, max_ns; unsigned n; } b2l_holds[64];
static void
b2l_mesa_release(void)
{
	if (b2l_hold_depth > 0 && --b2l_hold_depth == 0) {
		uint64_t d = clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - b2l_hold_t0;
		for (unsigned i = 0; i < 64; i++) {
			if (b2l_holds[i].site == NULL)
				b2l_holds[i].site = b2l_hold_site;
			if (b2l_holds[i].site == b2l_hold_site) {
				b2l_holds[i].ns += d;
				b2l_holds[i].n++;
				if (d > b2l_holds[i].max_ns)
					b2l_holds[i].max_ns = d;
				break;
			}
		}
	}
	pthread_mutex_unlock(&b2l_mesa_mu);
}
static void b2l_mesa_unlock(int *held) { if (*held) b2l_mesa_release(); }
static void
b2l_say_holds(void)
{
	for (unsigned k = 0; k < 4; k++) {
		int best = -1;
		for (unsigned i = 0; i < 64 && b2l_holds[i].site; i++)
			if (b2l_holds[i].n && (best < 0 || b2l_holds[i].ns > b2l_holds[best].ns))
				best = (int)i;
		if (best < 0)
			break;
		char line[200];
		int n = snprintf(line, sizeof(line), "hakiosmetal[%s %d]: B2L HOLD: %s %llu ms in %u, longest %llu ms",
				 getprogname(), getpid(), b2l_holds[best].site,
				 (unsigned long long)(b2l_holds[best].ns / 1000000), b2l_holds[best].n,
				 (unsigned long long)(b2l_holds[best].max_ns / 1000000));
		if (n > 0)
			(void)sysctlbyname("kern.hakios.say", NULL, NULL, line, (size_t)(n < (int)sizeof(line) ? n : (int)sizeof(line) - 1));
		b2l_holds[best].n = 0;   /* said; the rest of the window is cleared below */
	}
	for (unsigned i = 0; i < 64; i++)
		b2l_holds[i].ns = b2l_holds[i].max_ns = b2l_holds[i].n = 0;
}
/* B2L (B1L-0262, diagnostic): how long threads wait for that lock, said every 5 s (20 lines a process) */
static int
b2l_mesa_lock_timed(const char *site)
{
	static uint64_t waited_ns, window_ns, takes;
	static unsigned said;
	uint64_t t0 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);

	pthread_mutex_lock(&b2l_mesa_mu);
	uint64_t t1 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
	if (b2l_hold_depth++ == 0) {   /* B2L (B1L-0267) */
		b2l_hold_site = site;
		b2l_hold_t0 = t1;
	}
	waited_ns += t1 - t0;
	takes++;
	if (window_ns == 0) {
		window_ns = t1;
	} else if (t1 - window_ns > 5000000000ull) {
		if (said < 60) {
			said++;
			char line[160];   /* straight to the kernel's log: rw_print's 600 lines may be spent by then */
			int n = snprintf(line, sizeof(line), "hakiosmetal[%s %d]: B2L LOCK: %llu takes, %llu ms waited in %llu ms",
					 getprogname(), getpid(), (unsigned long long)takes,
					 (unsigned long long)(waited_ns / 1000000), (unsigned long long)((t1 - window_ns) / 1000000));
			if (n > 0)
				(void)sysctlbyname("kern.hakios.say", NULL, NULL, line, (size_t)(n < (int)sizeof(line) ? n : (int)sizeof(line) - 1));
			b2l_say_holds();   /* B2L (B1L-0267) */
		}
		waited_ns = takes = 0;
		window_ns = t1;
	}
	return 1;
}
#define B2L_MESA_SCOPE() \
	__attribute__((cleanup(b2l_mesa_unlock))) int b2l_mesa_held_ = b2l_mesa_lock_timed(__func__)
/* B2L (B1L-0268): rwa_render_create lets the lock go while it translates a pipeline's modules (AIR -> NIR needs no
 * context) and takes it back before panfrost compiles them. Only an outermost hold is let go: a pipeline made under a
 * caller that already holds the lock keeps it, as before. */
static __thread int b2l_mesa_dropped;
static void
b2l_mesa_drop(void)
{
	if (b2l_hold_depth == 1) {
		b2l_mesa_dropped = 1;
		b2l_mesa_release();
	}
}
static void
b2l_mesa_take(void)
{
	if (b2l_mesa_dropped) {
		b2l_mesa_dropped = 0;
		b2l_mesa_lock_timed("rwa_render_create shader compile");
	}
}

/* B2L (B1L-0125): views of some levels or slices, and drawing into a pass attachment's level/slice (B1L-0123). With
 * them on, QuartzCore's mip-chain passes ran, and the GPU faulted (11 at B1L-0123, 46 at B1L-0124, some on freed
 * buffers) and the whole interface flickered. Off until that is understood; the code stays. */
#define B2L_PARTIAL_VIEWS 1   /* B1L-0127: on again, for the fault diagnosis of B1L-0126 only */

/* Loaded once, and its absence is an answer rather than a crash: without the GPU there is
 * no library worth loading, and the device object still has to exist. */
static bool
mesa_available(void)
{
	static bool tried;

	if (tried) {
		return mesa.handle != NULL;
	}
	tried = true;
#if TARGET_OS_OSX
	{   /* B2L (B1L-0466): macOS's /b2l-dump is root's 0700, so WindowServer (uid 88) and the user's apps had no shader
	     * cache ("Failed to create /b2l-dump/mesa-cache") and WindowServer compiled 25 s of shaders at every boot. One
	     * directory per user in /private/var/tmp (1777, kept across boots); set before the library's constructor,
	     * which only sets it when unset. */
		char dir[64];
		snprintf(dir, sizeof(dir), "/private/var/tmp/b2l-mesa-cache-%u", (unsigned)geteuid());
		if (mkdir(dir, 0700) == 0 || errno == EEXIST) {
			setenv("MESA_SHADER_CACHE_DIR", dir, 0);
		}
	}
#else
	{
		/* B1L-0478, after HakiOS's Mali port (panfrost-redwood-perf.patch): every UBO pushed into registers, not read
		 * from memory for each pixel (12-17 ms a full-screen pass on their G52). Only b2l_metal_test set it until now.
		 * The shader cache's key does not see it, so a new cache directory, one per user as on macOS (mobile's daemons
		 * could not write root's /b2l-dump). */
		/* B1L-0479 turned it off in backboardd: the clock's noise stayed, so it is on everywhere again (B1L-0480) */
		BOOL push = YES;
		if (push) {
			setenv("B2L_PAN_PUSH_ALL", "1", 0);
		}
		char dir[128];
		bool made = b2l_cache_dir("/private/var/mobile/Library", "/private/var/tmp",
		                          push ? "b2l-mesa-cache-push" : "b2l-mesa-cache", geteuid(), 501, dir, sizeof(dir));
		/* never the old directory, whose variants were compiled without the push: a sandboxed daemon that may not
		 * make this one gets a new name there instead (no cache at all if it may not write that either) */
		setenv("MESA_SHADER_CACHE_DIR", made ? dir : push ? "/b2l-dump/mesa-cache-push" : "/b2l-dump/mesa-cache", 0);
		/* B1L-0478: no transaction elimination (tile CRCs): HakiOS's Mali port saw tiles of an older picture stay
		 * when an IOSurface's memory changed behind the resource -- like our striped icons */
		setenv("PAN_MESA_DEBUG", "nocrc", 0);
	}
#endif
	mesa.handle = dlopen("/redwood/lib/libhakiosair.dylib", RTLD_NOW);
	if (mesa.handle == NULL) {
		rw_print("no compiler library: %s\n", dlerror());
		return false;
	}
	*(void **)&mesa.device_open = dlsym(mesa.handle, "rwa_device_open");
	*(void **)&mesa.device_close = dlsym(mesa.handle, "rwa_device_close");
	*(void **)&mesa.device_name = dlsym(mesa.handle, "rwa_device_name");
	*(void **)&mesa.buffer_create = dlsym(mesa.handle, "rwa_buffer_create");
	*(void **)&mesa.buffer_map = dlsym(mesa.handle, "rwa_buffer_map");
	*(void **)&mesa.buffer_size = dlsym(mesa.handle, "rwa_buffer_size");
	*(void **)&mesa.buffer_destroy = dlsym(mesa.handle, "rwa_buffer_destroy");
	*(void **)&mesa.compute_create = dlsym(mesa.handle, "rwa_compute_create");
	*(void **)&mesa.compute_destroy = dlsym(mesa.handle, "rwa_compute_destroy");
	*(void **)&mesa.texture_create = dlsym(mesa.handle, "rwa_texture_create");
	*(void **)&mesa.texture_write = dlsym(mesa.handle, "rwa_texture_write");
	*(void **)&mesa.texture_read = dlsym(mesa.handle, "rwa_texture_read");
	*(void **)&mesa.depth_read = dlsym(mesa.handle, "rwa_depth_read");
	*(void **)&mesa.texture_destroy = dlsym(mesa.handle, "rwa_texture_destroy");
	*(void **)&mesa.texture_set_swizzle = dlsym(mesa.handle, "rwa_texture_set_swizzle");
	*(void **)&mesa.texture_view = dlsym(mesa.handle, "rwa_texture_view");   /* B2L (B1L-0104) */
	*(void **)&mesa.texture_copy = dlsym(mesa.handle, "rwa_texture_copy");   /* B2L (B1L-0122) */
	*(void **)&mesa.texture_mipmaps = dlsym(mesa.handle, "rwa_texture_mipmaps");
	*(void **)&mesa.texture_discard = dlsym(mesa.handle, "rwa_texture_discard");   /* B2L (B1L-0329) */
	*(void **)&mesa.buffer_copy = dlsym(mesa.handle, "rwa_buffer_copy");
	*(void **)&mesa.buffer_fill = dlsym(mesa.handle, "rwa_buffer_fill");
	*(void **)&mesa.texture_view_range = dlsym(mesa.handle, "rwa_texture_view_range");   /* B2L (B1L-0123) */
	*(void **)&mesa.sampler_create = dlsym(mesa.handle, "rwa_sampler_create");
	*(void **)&mesa.sampler_destroy = dlsym(mesa.handle, "rwa_sampler_destroy");
	*(void **)&mesa.dispatch = dlsym(mesa.handle, "rwa_dispatch");
	/* The argument-buffer calls, looked up but NOT required, for the reason drawing is
	 * not required: a library without them is a real state of this work, and the
	 * encoder says so when an application asks for one rather than the driver refusing
	 * to load. What must not happen is answering an encoder and then binding nothing,
	 * so -newArgumentEncoder... checks for these before it makes one. */
	*(void **)&mesa.dispatch_buffers = dlsym(mesa.handle, "rwa_dispatch_buffers");
	*(void **)&mesa.dispatch_threads = dlsym(mesa.handle, "rwa_dispatch_threads");
	*(void **)&mesa.set_threadgroup_memory = dlsym(mesa.handle, "rwa_set_threadgroup_memory");
	*(void **)&mesa.module_argbufs = dlsym(mesa.handle, "rwa_module_argbufs");
	*(void **)&mesa.module_signature = dlsym(mesa.handle, "rwa_module_signature");
	*(void **)&mesa.module_reflection = dlsym(mesa.handle, "rwa_module_reflection");
	*(void **)&mesa.reflection_free = dlsym(mesa.handle, "rwa_reflection_free");
	*(void **)&mesa.argbuf_encode_buffer = dlsym(mesa.handle, "rwa_argbuf_encode_buffer");
	*(void **)&mesa.argbuf_encode_texture = dlsym(mesa.handle, "rwa_argbuf_encode_texture");
	*(void **)&mesa.argbuf_encode_sampler = dlsym(mesa.handle, "rwa_argbuf_encode_sampler");
	*(void **)&mesa.argbuf_encoded_members = dlsym(mesa.handle,
						       "rwa_argbuf_encoded_members");
	/* Drawing is looked up but not required: a compiler library that can compute and not
	 * yet draw is a real state of this work, and the driver says so when asked to draw
	 * rather than refusing to exist. */
	*(void **)&mesa.render_create = dlsym(mesa.handle, "rwa_render_create");
	*(void **)&mesa.render_destroy = dlsym(mesa.handle, "rwa_render_destroy");
	*(void **)&mesa.render_draw = dlsym(mesa.handle, "rwa_render_draw");
	*(void **)&mesa.render_clear = dlsym(mesa.handle, "rwa_render_clear");
	*(void **)&mesa.visibility_begin = dlsym(mesa.handle, "rwa_visibility_begin");
	*(void **)&mesa.visibility_end = dlsym(mesa.handle, "rwa_visibility_end");
	*(void **)&mesa.visibility_result = dlsym(mesa.handle, "rwa_visibility_result");
	*(void **)&mesa.flush = dlsym(mesa.handle, "rwa_flush");
	*(void **)&mesa.flush_fence = dlsym(mesa.handle, "rwa_flush_fence");     /* B2L (B1L-0105) */
	*(void **)&mesa.b2l_set_linked = dlsym(mesa.handle, "rwa_b2l_set_linked");   /* B2L (B1L-0234) */
	{   /* B2L (B1L-0268): a library without it keeps the lock through the whole pipeline creation */
		void (*set_lock)(void (*)(void), void (*)(void)) = dlsym(mesa.handle, "rwa_set_context_lock");
		if (set_lock != NULL)
			set_lock(b2l_mesa_drop, b2l_mesa_take);
	}
	*(void **)&mesa.fence_wait = dlsym(mesa.handle, "rwa_fence_wait");
	*(void **)&mesa.fence_release = dlsym(mesa.handle, "rwa_fence_release");
	/* Depth likewise: a library that can draw and not test depth is a real state of
	 * this work, and -newDepthStencilStateWithDescriptor: says so when it is asked
	 * rather than the driver refusing to load. */
	*(void **)&mesa.depth_stencil_create = dlsym(mesa.handle, "rwa_depth_stencil_create");
	*(void **)&mesa.depth_stencil_destroy = dlsym(mesa.handle, "rwa_depth_stencil_destroy");
	*(void **)&mesa.finish = dlsym(mesa.handle, "rwa_finish");
	if (mesa.device_open == NULL || mesa.compute_create == NULL || mesa.dispatch == NULL ||
	    mesa.texture_create == NULL || mesa.sampler_create == NULL) {
		/* rwa_dispatch's arguments changed when textures were added to the contract, so
		 * an older library would be called with the wrong shape of argument and do
		 * something arbitrary. Refusing it outright is the only safe reading of a
		 * missing rwa_texture_create. */
		rw_print("the compiler library is missing calls the contract names, "
		         "so it is older than this driver and will not be used\n");
		dlclose(mesa.handle);
		mesa.handle = NULL;
		return false;
	}
	return true;
}

/*
 * Say a thing once, per place that says it.
 *
 * Every method of this driver that declines to do something is called by a daemon that will
 * call it again on the next frame, so a line per call buries the log that matters and a
 * silent return tells us nothing at all. One line the first time a site is reached is what
 * names the feature the system actually wanted -- which is the whole value of answering
 * "no" instead of being absent: an absent selector aborts the daemon and says nothing, an
 * answer that refuses keeps it running AND leaves its name in the log.
 *
 * And it is flushed, because the measurement says it has to be: searching every log in
 * `logs/` for four different RW_ONCE strings -- the GPU priority, the one ring, the texture
 * view, the resource ID -- finds them **zero** times, while plain printf lines from these
 * same files are in every boot. The processes that reach these sites are the ones that then
 * abort (backboardd aborted 43 times in logs/214841-run.log), and stdio to a console is
 * block-buffered, so a line written and not flushed dies with the process. That is a
 * suspicion with evidence rather than a proof -- the sites may also simply never have been
 * reached -- and the flush is what makes the next boot able to tell the two apart: a line
 * that is now still missing was never reached. One flush per site per process costs nothing;
 * a diagnostic that has never once been seen costs the whole point of writing it.
 */
#define RW_ONCE(...)							\
	do {								\
		static BOOL rw_said_;					\
									\
		if (!rw_said_) {					\
			rw_said_ = YES;					\
			rw_print(__VA_ARGS__);				\
		}							\
	} while (0)

/*
 * A sentence that is true every time it is reached and says nothing new after the first: print
 * it, then only on powers of two, carrying the count. The window server asks this driver for a
 * two-plane YCbCr drawable 862 times in a boot, and 862 identical lines pushed the rest of that
 * boot out of the loader's log, which keeps the first 256 KB and the last megabyte. A refusal
 * that drowns the evidence of what it refused is a worse instrument than a quiet one.
 */
#define RW_AGAIN(...)							\
	do {								\
		static unsigned long rw_times_;				\
									\
		if ((++rw_times_ & (rw_times_ - 1)) == 0) {		\
			rw_print(__VA_ARGS__);				\
			if (rw_times_ > 1) {				\
				rw_print("  ... and that is the %lu'th "\
					 "time\n", rw_times_);		\
			}						\
		}							\
	} while (0)

/*
 * A BLEND LINE, deduplicated the way a repeated refusal is -- but on the CONTENT and not on
 * the call site, which is the difference between this and RW_AGAIN above.
 *
 * These lines are the measurement this driver exists to make, and they repeat enormously:
 * the window server built 127 pipelines in logs/080121-run.log and printed 240 attachment
 * lines, and there were THIRTEEN DISTINCT ONES among them. One boot of Resident Evil 4
 * would be a different order of magnitude -- 7 879 modules in its library -- and the
 * loader keeps the first 256 KB of a log and the last megabyte and drops the middle, which
 * is how 862 identical drawable refusals once pushed out the lines saying whether the game
 * had launched at all.
 *
 * So a line is printed the first time its exact content is seen and then on powers of two
 * of that content's own count, carrying the count. RW_AGAIN cannot do this: its counter is
 * per call site, so it would have suppressed twelve of those thirteen as if they were
 * repetitions of the first.
 *
 * Returns whether it printed, so the caller can attach the pipeline's LABEL to a line that
 * is new -- the label is what names the blend mode, and one per distinct configuration is
 * the whole of what it has to say.
 *
 * 32 entries is more than twice the thirteen a whole boot of the compositor produced, and
 * past it every further distinct line shares one counter rather than being dropped: a table
 * that silently stopped reporting would be the same instrument failure as the flood.
 */
static bool
rw_blend_line(unsigned attachment, unsigned format, const struct rwa_color_blend *b)
{
	static struct {
		unsigned attachment, format;
		struct rwa_color_blend b;
		unsigned long times;
	} seen[32];
	static unsigned nseen;
	static unsigned long beyond;
	unsigned long *times = NULL;

	for (unsigned i = 0; i < nseen; i++) {
		if (seen[i].attachment == attachment && seen[i].format == format &&
		    memcmp(&seen[i].b, b, sizeof(*b)) == 0) {
			times = &seen[i].times;
			break;
		}
	}
	if (times == NULL && nseen < sizeof(seen) / sizeof(seen[0])) {
		seen[nseen].attachment = attachment;
		seen[nseen].format = format;
		seen[nseen].b = *b;
		times = &seen[nseen].times;
		nseen++;
	}
	if (times == NULL) {
		times = &beyond;
	}
	if ((++*times & (*times - 1)) != 0) {
		return false;
	}
	if (!B2L_QUIET) rw_print("blend: attachment %u format %u blend %u rgb %u/%u op %u alpha %u/%u op %u "
	         "writeMask 0x%x\n", attachment, format, b->blending_enabled,
	         b->source_rgb_blend_factor, b->destination_rgb_blend_factor,
	         b->rgb_blend_operation, b->source_alpha_blend_factor,
	         b->destination_alpha_blend_factor, b->alpha_blend_operation, b->write_mask);
	if (*times > 1) {
		rw_print("  ... and that is the %lu'th pipeline asking for exactly that%s\n",
		         *times, times == &beyond ? ", counting every configuration past the "
		                                    "thirty-two this keeps apart" : "");
	}
	return true;
}

/* The same, for what the LIBRARY made of it: four distinct lines in that whole boot. */
static void
rw_blend_result(unsigned enabled_mask, unsigned write_masks)
{
	static struct { unsigned enabled, masks; unsigned long times; } seen[16];
	static unsigned nseen;
	static unsigned long beyond;
	unsigned long *times = NULL;

	for (unsigned i = 0; i < nseen; i++) {
		if (seen[i].enabled == enabled_mask && seen[i].masks == write_masks) {
			times = &seen[i].times;
			break;
		}
	}
	if (times == NULL && nseen < sizeof(seen) / sizeof(seen[0])) {
		seen[nseen].enabled = enabled_mask;
		seen[nseen].masks = write_masks;
		times = &seen[nseen].times;
		nseen++;
	}
	if (times == NULL) {
		times = &beyond;
	}
	if ((++*times & (*times - 1)) != 0) {
		return;
	}
	if (!B2L_QUIET) rw_print("blend: the library blends attachments 0x%x and writes 0x%08x (four Gallium "
	         "bits per attachment, R 0x1 .. A 0x8)\n", enabled_mask, write_masks);
	if (*times > 1) {
		rw_print("  ... and that is the %lu'th pipeline it made that of\n", *times);
	}
}

/* The private base class. Only what is used of it is declared, and nothing of its layout.
 * -init is its own (its method list has it); -initWithAcceleratorPort: is abstract there,
 * which is precisely the invitation this file accepts. */
@interface _MTLDevice : NSObject
- (instancetype)init;
@end

/* The private bases this driver stands on. Only what is used of each is declared, and
 * nothing of any layout. The designated initialisers are the ones Apple's own driver sends
 * to super (read out of IOGPUMetalCommandQueue 0x1ec16da90, IOGPUMetalCommandEncoder
 * 0x1ec171d14 and AGXA11FamilyComputePipeline 0x2092477e0), which is a better authority
 * than a guess at what an init of this kind ought to be called. */
@interface _MTLObjectWithLabel : NSObject
- (instancetype)init;
@end

@interface _MTLResource : _MTLObjectWithLabel
@end

@interface _MTLCommandQueue : _MTLObjectWithLabel
- (instancetype)initWithDevice:(id)device descriptor:(id)descriptor;
@end

@interface _MTLCommandBuffer : _MTLObjectWithLabel
- (instancetype)initWithQueue:(id)queue
	   retainedReferences:(BOOL)retained
	 synchronousDebugMode:(BOOL)synchronous;
@end

@interface _MTLCommandEncoder : _MTLObjectWithLabel
- (instancetype)initWithCommandBuffer:(id)commandBuffer;
/* Declared because it is CALLED: that initialiser retains the command buffer and this is the
 * only thing that gives it back (see -[HakiosMetalRenderEncoder endEncoding]). */
- (void)endEncoding;
@end

@interface _MTLComputePipelineState : NSObject
- (instancetype)initWithDevice:(id)device pipelineStateDescriptor:(id)descriptor;
@end

@interface _MTLRenderPipelineState : NSObject
- (instancetype)initWithDevice:(id)device pipelineStateDescriptor:(id)descriptor;
@end

/*
 * The depth/stencil state's base class, and it is one of the good ones: everything but four
 * methods is Apple's and works for us. Read out of the cache the way the rest of this driver
 * was (tools/metal/absmeth.py over `_MTLDepthStencilState`, 10 selectors):
 *
 *   - -initWithDevice:depthStencilDescriptor: (0x181a29b38) is REAL and is the designated
 *     initialiser. It validates the descriptor field by field -- depthCompareFunction and
 *     each face's stencilCompareFunction, stencilFailureOperation, depthFailureOperation and
 *     depthStencilPassOperation are each compared against 8 and reported through
 *     MTLReportFailure when out of range -- then sends `init` to super
 *     (objc_msgSendSuper2), retains the device into _device and copies the descriptor's
 *     label into _label. It also asserts isKindOfClass: on both arguments (_MTLDevice for
 *     the device, MTLDepthStencilDescriptorInternal for the descriptor) and REPORTS rather
 *     than refuses: the failure paths branch back into the chain and the object is built
 *     either way.
 *   - -device and -label are ivar reads, so they work once that initialiser has run;
 *     -description, -formattedDescription: and -dealloc are Apple's.
 *   - -readsDepth, -writesDepth, -readsStencil, -writesStencil (0x181b1b5e0 and its three
 *     neighbours) are two-instruction NIL-STUBS: they answer NO. Those four are the whole of
 *     <MTLDepthStencilStateSPI> beyond the public protocol, and for a state that does write
 *     depth, NO is a false statement about this object -- so they are the four this driver
 *     overrides, out of the descriptor it was given.
 */
@interface _MTLDepthStencilState : NSObject
- (instancetype)initWithDevice:(id)device depthStencilDescriptor:(id)descriptor;
@end

/* The sampler has a real base class that owes its protocol nothing, and the initialiser
 * AGXA11FamilySampler sends to super (0x20930f0f0 -> 0x181a2d414). */
@interface _MTLSamplerState : NSObject
- (instancetype)initWithDevice:(id)device samplerDescriptor:(id)descriptor;
@end

/*
 * The one struct Metal reads out of a device by raw pointer, and the one answer on this
 * device that cannot be a refusal. Nothing here is guessed: the name and all three field
 * types are Apple's own, out of the type encoding MTLDeviceSPI records for the method
 * (`tools/metal/protometh.py`, joined to `absmeth.py` by implementation address):
 *
 *     -targetDeviceInfo    r^{MTLTargetDeviceArch=QI*}16@0:8
 *
 * so this declaration makes our method's recorded encoding the same string as Apple's,
 * rather than a `^v` that happens to pass in the same register. Which field means what was
 * read separately, off the readers -- see -targetDeviceInfo.
 */
struct MTLTargetDeviceArch {
	uint64_t target;      /* +0x00: nothing on this path reads it; Apple's own branch writes 0 */
	uint32_t version;     /* +0x08: the second half of MTLCompilerCache::Version{1, version} */
	char *name;           /* +0x10: formatted into "<pipelinelib>/pipelines.%s", never nil */
};

/* The offsets are the point of the struct, so they are checked rather than trusted: 0x10 is
 * the offset in the instruction that crashed without this answer. */
_Static_assert(sizeof(struct MTLTargetDeviceArch) == 24 &&
	       __builtin_offsetof(struct MTLTargetDeviceArch, version) == 0x8 &&
	       __builtin_offsetof(struct MTLTargetDeviceArch, name) == 0x10,
	       "Metal reads the name at +0x10 (0x181a3ca3c) and the version at +0x8");

@interface HakiosMetalDevice : _MTLDevice {
	io_service_t _acceleratorService;   /* the IOAcceleratorES service Metal handed us */
	io_connect_t _gpu;                  /* this port's own gpu client, or IO_OBJECT_NULL */
	struct rwa_device *_mesa;           /* Mesa's screen and context, or NULL */
	BOOL _assertions;                   /* Metal's own assertion switch, stored for it */
	struct MTLTargetDeviceArch _target;     /* answered by pointer; see -targetDeviceInfo */
	char _targetName[96];               /* the bytes _target.name points at, inside the object */
}
/* Not part of any Metal protocol: how this driver's own objects reach the compiler. */
- (struct rwa_device *)mesaDevice;
/* and the argument encoder of one function's `[[buffer(n)]]` set, which the method this
 * driver installs into Metal's own _MTLFunction forwards to (the end of this file says
 * why it has to): the layout is read out of the function's own bitcode, which is the one
 * thing Metal has here and its reflection has not. */
- (id)hakiosArgumentEncoderForFunction:(id)function bufferIndex:(NSUInteger)index;
@end

/* Declaring the protocol is the gate both assertions in MTLAddDevice read. Done at +load
 * for the bundle case (Metal loads us, so Metal is already there) and again before the
 * first use, because a library can also be brought in by hand, before Metal. */
static void
ensure_spi(Class cls)
{
	Protocol *spi = objc_getProtocol("MTLDeviceSPI");

	if (spi == NULL) {
		rw_print("MTLDeviceSPI is not in this process yet; "
		         "MTLAddDevice would abort\n");
		return;
	}
	if (!class_conformsToProtocol(cls, spi) && !class_addProtocol(cls, spi)) {
		rw_print("class_addProtocol(MTLDeviceSPI) refused\n");
	}
	/* and the one method of Metal's OWN function class this driver has to answer: it is
	 * installed here for the same reason the protocol is declared here, and the whole of
	 * why it is installed at all is at the end of this file. */
	ensure_function_encoder();
}

/* One request of this port's own gpu client, shaped like the msm ioctl it stands for
 * (iokit/Kernel/hakios.gpu.cpp: kMsmGetParam = 0x40, struct msm_param). The parameters
 * worth asking for are 0x03 CHIP_ID (with the speed bin in the high half), 0x02 GMEM_SIZE
 * and 0x04 MAX_FREQ. Mesa reaches the same client the same way. */
static bool
gpu_param(io_connect_t gpu, uint32_t which, uint64_t *value)
{
	struct {
		uint32_t pipe, param;
		uint64_t value;
		uint32_t len, pad;
	} request = { .pipe = 0, .param = which, .value = 0, .len = 0, .pad = 0 };
	size_t size = sizeof(request);

	if (gpu == IO_OBJECT_NULL) {
		return false;
	}
	if (IOConnectCallStructMethod(gpu, 0x40, &request, sizeof(request), &request,
				      &size) != KERN_SUCCESS) {
		return false;
	}
	*value = request.value;
	return true;
}

/* The kernel's gpu interface, by the numbers its own header gives
 * (iokit/Kernel/hakios.gpu.cpp). */
enum {
	kDrmGemClose  = 0x09,
	kMsmGetParam  = 0x40,
	kMsmGemNew    = 0x42,
	kMsmGemInfo   = 0x43,
};
#define MSM_INFO_GET_IOVA  1

struct gem_new   { uint64_t size; uint32_t flags, handle; };
struct gem_info  { uint32_t handle, info; uint64_t value; uint32_t len, pad; };
struct gem_close { uint32_t handle, pad; };

#define RW_MAX_BUFFERS 32

@class HakiosMetalCommandQueue;
@class HakiosMetalWork;

@interface HakiosMetalComputePipeline : _MTLComputePipelineState {
	HakiosMetalDevice *_owner;
	struct rwa_compute *_compute;
	struct rwa_compute_info _info;
}
@end

/* One recorded dispatch. Metal's rule is that nothing runs until the command buffer is
 * committed, so an encoder records and the command buffer runs; dispatching at encode time
 * would be less code and would quietly reorder work. */
@interface HakiosMetalComputePipeline (HakiosMetalInternal)
- (instancetype)initWithHakiosDevice:(HakiosMetalDevice *)device
			     compute:(struct rwa_compute *)compute
				info:(const struct rwa_compute_info *)info
			  descriptor:(id)descriptor;
- (struct rwa_compute *)compute;
@end

@interface HakiosMetalCommandQueue : _MTLCommandQueue
- (instancetype)initWithHakiosDevice:(HakiosMetalDevice *)device descriptor:(id)descriptor;
@end

@interface HakiosMetalCommandBuffer : _MTLCommandBuffer
- (instancetype)initWithHakiosQueue:(HakiosMetalCommandQueue *)queue;
- (void)recordWork:(HakiosMetalWork *)work;
- (id)device;
@end

@interface HakiosMetalComputeEncoder : _MTLCommandEncoder
- (instancetype)initWithHakiosCommandBuffer:(HakiosMetalCommandBuffer *)commandBuffer;
@end

/* B2L (B1L-0122): the copies of a command buffer, run at -commit in order with its draws */
@interface HakiosMetalBlitEncoder : _MTLCommandEncoder
@end

@interface HakiosMetalRenderEncoder : _MTLCommandEncoder
- (instancetype)initWithHakiosCommandBuffer:(HakiosMetalCommandBuffer *)commandBuffer
				  descriptor:(id)descriptor;
/* Every form of every draw method records through this one, indexed or not: the thirteen
 * lines that copy the encoder's state into the work item are the same either way, and two
 * copies of them are how one form ends up carrying state the other does not. */
- (void)recordDraw:(NSUInteger)primitive
       vertexStart:(NSUInteger)start
	     count:(NSUInteger)count
       indexBuffer:(id)indexBuffer
	 indexType:(NSUInteger)indexType
       indexOffset:(NSUInteger)indexOffset
	baseVertex:(NSInteger)baseVertex
     instanceCount:(NSUInteger)instances
      baseInstance:(NSUInteger)baseInstance;
@end

@interface HakiosMetalRenderPipeline : _MTLRenderPipelineState {
	HakiosMetalDevice *_owner;
	struct rwa_render *_render;
	struct rwa_render_info _info;
	char _fragment_name[64];   /* B2L (B1L-0135): the fragment function's own name, for B2L PASS */
	char _vertex_name[64];     /* B2L (B1L-0260, diagnostic): the vertex function's, for B2L DRAW */
}
- (struct rwa_render *)render;
- (const char *)b2lFragmentName;   /* B2L (B1L-0135) */
- (const char *)b2lVertexName;     /* B2L (B1L-0260) */
/* Not part of any Metal protocol: whether this pipeline's fragment shader stores to
 * [[depth]], which only whoever read the shader knows. A pass without a depth attachment
 * drops those writes -- Metal's own behaviour -- and a draw that says so is the difference
 * between a measurement and a colour attachment holding its clear value. */
- (BOOL)writesDepth;
/* Which buffer indices this pipeline's vertex stage FETCHES ATTRIBUTES from, one bit
 * each, and how many slots that covers. Metal has ONE table behind
 * -setVertexBuffer:offset:atIndex: and both the vertex descriptor's layouts and the
 * stage's [[buffer(n)]] arguments read out of it, so the encoder cannot know which an
 * index is until it knows the pipeline -- and this is what the draw splits the table
 * with. Zero for a stage that fetches nothing, which is every pipeline this driver drew
 * before the layout existed. */
- (unsigned)vertexStreamMask;
- (unsigned)vertexStreamCount;
/* And the element array the compiler library built out of the descriptor and the module's
 * own interface: how many, and which Metal [[attribute(n)]] each one is. The order is the
 * shader's driver_location order and not Metal's attribute order (docs/metal.md 10.44), so
 * these two are the only way a caller can read that mapping back instead of trusting it --
 * which is what metal_drv_test --draw-attrib prints beside its pixels. Not part of any
 * Metal protocol; Metal's own pipeline reflection would report the same thing. */
- (unsigned)vertexElementCount;
- (unsigned)vertexElementAttribute:(unsigned)index;
@end

@interface HakiosMetalWork : NSObject {
@public
	HakiosMetalComputePipeline *pipeline;
	HakiosMetalRenderPipeline *render;      /* set instead for a draw */
	BOOL clearOnly;                         /* B2L (B1L-0070): a pass's load actions, no draw */
	unsigned b2lDiscardMask;                /* B2L (B1L-0329): on a pass's last draw, attachments not written back */
	BOOL b2lDiscardDepth;
	id color[8];
	unsigned colorCount;
	float clearColor[4];
	BOOL clears;
	float clearColors[8][4];   /* B2L (B1L-0129): each colour attachment's own clear colour */
	unsigned clearMask;        /* the colour attachments whose load action is Clear */
	unsigned b2lDontCare;      /* B2L (B1L-0485): load action DontCare, as rwa_draw's b2l_dontcare_mask */
	/* the depth/stencil attachment of the pass, its two load actions and the state
	 * bound when the draw was encoded. Separate flags per aspect because Metal keeps
	 * two attachment descriptors over one texture and a pass that clears the depth and
	 * keeps the stencil is ordinary. */
	id depth;
	id depthStencilState;
	float clearDepth;
	unsigned clearStencil;
	BOOL clearsDepth, clearsStencil;
	unsigned stencilReference[2];
	float blendColor[4];   /* beyond2lte */
	unsigned cull, winding, depthClamp;   /* beyond2lte */
	float depthBias[3];
	id visibilityBuffer;   /* where this draw's occlusion result goes, or nil */
	size_t visibilityOffset;
	BOOL visibilityCounts;
	float depthRange[2];
	BOOL hasDepthRange;
	float viewport[4];     /* B2L (B1L-0099) */
	BOOL hasViewport;
	int scissor[4];
	BOOL hasScissor;
	unsigned primitive, vertexStart, vertexCount;
	/* the index buffer of an indexed draw and the three numbers that come with it in
	 * the same Metal call; indexBuffer nil is -drawPrimitives:, and then vertexCount
	 * counts vertices rather than indices */
	id indexBuffer;
	unsigned indexType;
	size_t indexBufferOffset;
	int baseVertex;
	unsigned instanceCount, baseInstance;
	id vertexBuffers[RW_MAX_BUFFERS];
	size_t vertexBufferOffsets[RW_MAX_BUFFERS];
	unsigned vertexBufferCount;
	id buffers[RW_MAX_BUFFERS];
	/* Metal's own `offset:` for each of them, which until argument buffers existed was
	 * refused at the encoder as unimplemented. It is RECORDED here and judged at the
	 * draw instead, because which indices may carry one is the pipeline's answer: a
	 * member of an argument buffer has its own offset and a buffer argument still has
	 * none. */
	size_t bufferOffsets[RW_MAX_BUFFERS];
	id textures[RW_MAX_BUFFERS];
	id samplers[RW_MAX_BUFFERS];
	unsigned count, textureCount, samplerCount;
	unsigned groups[3], size[3];
	unsigned threads[3];   /* B2L: -dispatchThreads: whose grid does not divide into its groups, or 0 */
	unsigned threadgroupBytes;   /* B2L (B1L-0092): -setThreadgroupMemoryLength:atIndex:0 */
	/* B2L (B1L-0122): a blit; blitOp 0 is not one */
	unsigned blitOp;
	id blitSrc, blitDst;
	unsigned blitSrcLevel, blitSrcSlice, blitSrcOrigin[3], blitSize[3];
	unsigned blitDstLevel, blitDstSlice, blitDstOrigin[3];
	size_t blitSrcOffset, blitDstOffset, blitLength;
	unsigned blitValue;
	size_t blitRowBytes;   /* B2L (B1L-0243): bytes a row of the buffer side of a buffer/texture copy */
}
- (void)hakiosRetainReferences;   /* B2L (B1L-0112) */
@end

@interface HakiosMetalTexture : _MTLResource {
	HakiosMetalDevice *_owner;
	struct rwa_texture *_texture;
	struct rwa_texture_shape _shape;
	CFTypeRef _iosurface;      /* B2L (B1L-0072): the IOSurface under the texture, retained, or NULL */
	NSUInteger _iosurfacePlane;
	int _responsibleProcess;   /* as on the buffer: accounting, not behaviour */
	BOOL _swizzled;            /* beyond2lte: the order of the channels a shader sees, when it is not the usual one */
	MTLTextureSwizzleChannels _swizzle;
	BOOL _liveCopy;            /* B2L (B1L-0136): a private copy of a surface whose rows are not 64-byte aligned */
	HakiosMetalTexture *_liveSource;  /* the copy a view refreshes, or NULL on the copy itself */
	unsigned _liveRefreshes;   /* how many times a live copy has been brought up to date */
	id _liveBuffer;            /* B2L (B1L-0231): the buffer a live copy is laid over, retained, or nil */
	NSUInteger _liveOffset, _liveBytesPerRow;
	uint64_t _b2lBorn;         /* B2L (B1L-0310): when it was made, for its lifetime */
	BOOL _b2lPoolable;         /* B2L (B1L-0311): a memoryless texture, given back to b2l_ml_pool when freed */
	BOOL _b2lShared;           /* beyond2lte: _texture is another memoryless texture's too (b2l_shares) */
	BOOL _b2lMemoryless;       /* B2L (B1L-0329): MTLStorageModeMemoryless: never written back after its pass */
	BOOL _b2lStale;            /* B2L (B1L-0315): reused from the pool with another texture's pixels; cleared at first load */
}
@property (readonly) struct rwa_texture *mesaTexture;
/* Not part of MTLTexture: the depth or stencil aspect of this texture, one float and one
 * byte per texel. Metal's own -getBytes: has no aspect to name and the compiler library
 * refuses a depth texture through it by name, so a caller that wants to know what a depth
 * buffer holds asks for an aspect here instead. Either pointer may be NULL. */
- (BOOL)hakiosReadDepth:(float *)depth
		 stencil:(uint8_t *)stencil
	      fromRegion:(MTLRegion)region;
- (void)hakiosSetIOSurface:(void *)surface plane:(NSUInteger)plane;   /* B2L (B1L-0072) */
- (void)hakiosSetLiveCopy;                    /* B2L (B1L-0136) */
- (void)hakiosSetPoolable;                    /* B2L (B1L-0311) */
- (void)hakiosSetSwizzle:(MTLTextureSwizzleChannels)s;   /* beyond2lte */
- (void)hakiosSetMemoryless;                  /* B2L (B1L-0329) */
- (void)hakiosSetShared;                      /* beyond2lte */
- (void)hakiosUnshare;                        /* beyond2lte */
- (BOOL)hakiosMemoryless;                     /* B2L (B1L-0329) */
- (void)hakiosSetStale;                       /* B2L (B1L-0315) */
- (BOOL)hakiosTakeStale;                      /* B2L (B1L-0315): was it stale? it is not any more */
- (void)hakiosInheritLiveCopyFrom:(HakiosMetalTexture *)source;
- (void)hakiosRefreshLiveCopy;
- (void)hakiosSetLiveBuffer:(id)buffer offset:(NSUInteger)offset bytesPerRow:(NSUInteger)bpr;   /* B2L (B1L-0231) */
- (BOOL)hakiosOverBuffer;      /* B2L (B1L-0236) */
- (void)hakiosWriteBack;
@end

@interface HakiosMetalSampler : _MTLSamplerState {
	struct rwa_sampler *_sampler;
}
@property (readonly) struct rwa_sampler *mesaSampler;
@end

@interface HakiosMetalDepthStencilState : _MTLDepthStencilState {
	struct rwa_depth_stencil *_state;
	BOOL _readsDepth, _writesDepth, _readsStencil, _writesStencil;
}
@property (readonly) struct rwa_depth_stencil *mesaDepthStencil;
- (instancetype)initWithHakiosDevice:(HakiosMetalDevice *)device
				state:(struct rwa_depth_stencil *)state
			   descriptor:(MTLDepthStencilDescriptor *)descriptor;
@end

/*
 * MTLArgumentEncoder. Not a writer: the records live in the compiler library with the
 * destination buffer, because the frontend has already resolved every member of every set
 * to a binding and Metal's 8-byte handles are an Apple GPU's descriptors (air_metal.h).
 * The implementation below carries the whole of why.
 */
@interface HakiosMetalArgumentEncoder : NSObject
- (instancetype)initWithHakiosDevice:(HakiosMetalDevice *)device
			       layout:(const struct rwa_argbuf_layout *)layout
			   fromModule:(BOOL)fromModule;
/* Not part of MTLArgumentEncoder: the mapping between Metal's [[id(n)]] and the index the
 * GPU is programmed with, so a test can read it back instead of trusting it. */
- (NSUInteger)hakiosMemberCount;
- (NSUInteger)hakiosMetalIndex;
- (BOOL)hakiosMember:(NSUInteger)i id:(NSUInteger *)mid kind:(NSUInteger *)kind
		index:(NSUInteger *)index;
@end

@interface HakiosMetalBuffer : _MTLResource {
	HakiosMetalDevice *_owner;
	io_connect_t _gpu;        /* not owned: the device holds it */
	uint32_t _handle;         /* set on the kernel path only */
	uint64_t _iova;
	void *_contents;
	NSUInteger _length;
	struct rwa_buffer *_mesa; /* set instead when the memory came from Mesa */
	int _responsibleProcess;  /* what <MTLResourceSPI> calls the owner, for accounting */
	void *_b2lNoCopySource;   /* B2L (B1L-0236): the caller's own bytes this buffer is a copy of, or NULL */
	void (^_b2lDeallocator)(void *, NSUInteger);   /* B2L (B1L-0253): the caller's deallocator, copied, or nil */
	NSUInteger _b2lNoCopyLength;
}
@property (readonly) struct rwa_buffer *mesaBuffer;
- (instancetype)initWithDevice:(HakiosMetalDevice *)device
			   gpu:(io_connect_t)gpu
			length:(NSUInteger)length;
- (void)hakiosSetNoCopySource:(void *)bytes;   /* B2L (B1L-0236) */
- (void)hakiosSetDeallocator:(void (^)(void *, NSUInteger))deallocator length:(NSUInteger)length;   /* B1L-0253 */
- (void)hakiosSyncIn;
- (void)hakiosSyncOut;
- (BOOL)hakiosIsNoCopy;   /* B2L (B1L-0243) */
@end

/*
 * B2L (B1L-0136): what a copied IOSurface holds right now, as two percentages.
 *
 * LA08 (Metal format 30) is one luminance byte and one alpha byte a texel, and that is
 * exactly where an empty snapshot and a drawn one differ. The copy taken when the surface
 * is first imported is often empty -- the application draws its live icon afterwards --
 * which is what leaves a blank plate on the home screen. These numbers make the difference
 * visible in the log instead of leaving it to a photograph.
 */
static void
b2l_live_fill(IOSurfaceRef io, size_t plane, unsigned width, unsigned height,
	      unsigned *luma, unsigned *alpha)
{
	void *base;
	size_t bpr;
	unsigned x, y;
	unsigned long ln = 0, an = 0, total = 0;

	*luma = 0;
	*alpha = 0;
	if (io == NULL || width == 0 || height == 0) {
		return;
	}
	bpr = IOSurfaceGetBytesPerRowOfPlane(io, plane);
	base = IOSurfaceGetBaseAddressOfPlane(io, plane);
	if (base == NULL || bpr < (size_t)width * 2) {
		return;
	}
	for (y = 0; y < height; y++) {
		const unsigned char *row = (const unsigned char *)base + (size_t)y * bpr;

		for (x = 0; x < width; x++) {
			ln += row[x * 2] != 0;
			an += row[x * 2 + 1] != 0;
		}
		total += width;
	}
	if (total != 0) {
		*luma = (unsigned)(ln * 100 / total);
		*alpha = (unsigned)(an * 100 / total);
	}
}

/*
 * B2L (B1L-0246): MTLEvent / MTLSharedEvent, which -newEvent and -newSharedEvent answered nil (the Test Metal app,
 * B1L-0242). One queue runs everything in order here, so an event is a value set when the command buffer that signals
 * it completes; listeners are called on their dispatch queue once the value reaches theirs. shortcut: no cross-process
 * handle (-newSharedEventHandle is nil) and -encodeWaitForEvent: does not wait (in-order queue); do both when asked.
 */
@interface HakiosMetalSharedEvent : NSObject <MTLSharedEvent>
@end
/* Metal answers nil for a listener whose registration in the kernel failed, so there may be none. */
static dispatch_queue_t event_queue(MTLSharedEventListener *listener)
{
	return listener.dispatchQueue ?: dispatch_get_global_queue(QOS_CLASS_DEFAULT, 0);
}
@implementation HakiosMetalSharedEvent {
	id _device;
	NSString *_label;
	uint64_t _value;
	NSMutableArray *_listeners;   /* { NSNumber value, the listener's queue, block } */
}
- (instancetype)initWithDevice:(id)device
{
	if ((self = [super init]) != nil) {
		_device = device;
		_listeners = [[NSMutableArray alloc] init];
	}
	return self;
}
- (void)dealloc { [_label release]; [_listeners release]; [super dealloc]; }
- (id<MTLDevice>)device { return _device; }
- (NSString *)label { return _label; }
- (void)setLabel:(NSString *)label { [_label release]; _label = [label copy]; }
- (uint64_t)signaledValue { @synchronized (self) { return _value; } }
- (void)setSignaledValue:(uint64_t)value
{
	NSMutableArray *due = [NSMutableArray array];
	@synchronized (self) {
		_value = value;
		for (NSArray *l in [[_listeners copy] autorelease]) {
			if ([l[0] unsignedLongLongValue] <= value) {
				[due addObject:l];
				[_listeners removeObject:l];
			}
		}
	}
	for (NSArray *l in due) {
		MTLSharedEventNotificationBlock block = l[2];
		uint64_t v = value;
		dispatch_async(l[1], ^{ block(self, v); });
	}
}
- (void)notifyListener:(MTLSharedEventListener *)listener atValue:(uint64_t)value block:(MTLSharedEventNotificationBlock)block
{
	if (block == nil) {
		return;
	}
	@synchronized (self) {
		if (_value < value) {
			[_listeners addObject:@[ @(value), event_queue(listener), [[block copy] autorelease] ]];
			return;
		}
	}
	uint64_t v = [self signaledValue];
	dispatch_async(event_queue(listener), ^{ block(self, v); });
}
- (MTLSharedEventHandle *)newSharedEventHandle { return nil; }
- (BOOL)waitUntilSignaledValue:(uint64_t)value timeoutMS:(uint64_t)ms
{
	for (uint64_t waited = 0; [self signaledValue] < value; waited++) {
		if (waited >= ms) {
			return NO;
		}
		usleep(1000);
	}
	return YES;
}
@end


/*
 * B2L (B1L-0256): MTLHeap, which -newHeapWithDescriptor: answered nil. RenderBox (which draws the home screen
 * icons in iconservicesagent) logs "unable to create heap: 0" and draws nothing when it gets nil (0254 boot log).
 * What RenderBox asks of it, read out of its __objc_selrefs and its call at 0x196ac4618 in the 23G90 cache:
 * a descriptor with -setSize: and -setHazardTrackingMode:2 (type left automatic), then -newTextureWithDescriptor:,
 * -size, -usedSize, -type, -storageMode, -cpuCacheMode, -setPurgeableState:, and -makeAliasable on the textures.
 * Nothing here suballocates: an automatic heap only promises a resource while there is room, so each resource is
 * an ordinary allocation of the device and the heap keeps the count of what it promised against its size (from
 * -heapTextureSizeAndAlignWithDescriptor: / -heapBufferSizeAndAlignWithLength:options:, the same arithmetic),
 * giving it back when the resource is freed. Placement heaps (offsets) are refused: they need real suballocation.
 * shortcut: -makeAliasable stays a no-op (memory is only given back at release), fine until memory gets tight.
 */
@interface HakiosMetalHeap : NSObject
- (instancetype)initWithDevice:(id)device descriptor:(MTLHeapDescriptor *)descriptor;
- (void)hakiosGiveBack:(NSUInteger)bytes;
@end

/* Rides on each resource of a heap (associated object): when the resource goes, so does its share of the heap. */
@interface HakiosMetalHeapCharge : NSObject {
@public
	HakiosMetalHeap *_heap;
	NSUInteger _bytes;
}
@end
@implementation HakiosMetalHeapCharge
- (void)dealloc
{
	[_heap hakiosGiveBack:_bytes];
	[_heap release];
	[super dealloc];
}
@end

static char b2l_heap_charge_key;

/* B2L (B1L-0466): the heap a resource came from (Guacamole answers -heap with it), nil for the device's own. */
static id b2l_heap_of(id resource);

@implementation HakiosMetalHeap {
	id _device;
	NSString *_label;
	NSUInteger _size, _used, _storageMode, _cpuCacheMode, _hazardTrackingMode, _resourceOptions;
}
- (instancetype)initWithDevice:(id)device descriptor:(MTLHeapDescriptor *)d
{
	if ((self = [super init]) != nil) {
		_device = [device retain];
		_size = d.size;
		_storageMode = d.storageMode;
		_cpuCacheMode = d.cpuCacheMode;
		_hazardTrackingMode = d.hazardTrackingMode;
		_resourceOptions = d.resourceOptions;
	}
	return self;
}
- (void)dealloc
{
	[_device release];
	[_label release];
	[super dealloc];
}
- (id)device                                { return _device; }
- (NSString *)label                         { return _label; }
- (void)setLabel:(NSString *)label          { NSString *old = _label; _label = [label copy]; [old release]; }
- (NSUInteger)size                          { return _size; }
- (NSUInteger)currentAllocatedSize          { return _size; }
- (NSUInteger)usedSize                      { @synchronized (self) { return _used; } }
- (NSUInteger)maxAvailableSizeWithAlignment:(NSUInteger)alignment
{
	(void)alignment;
	@synchronized (self) { return _size - _used; }
}
- (NSUInteger)storageMode                   { return _storageMode; }
- (NSUInteger)cpuCacheMode                  { return _cpuCacheMode; }
- (NSUInteger)hazardTrackingMode            { return _hazardTrackingMode; }
- (NSUInteger)resourceOptions               { return _resourceOptions; }
- (NSInteger)type                           { return 0; }   /* MTLHeapTypeAutomatic, the only kind made */
- (NSUInteger)setPurgeableState:(NSUInteger)state { (void)state; return 2; }   /* as the buffers: never volatile */
- (void)hakiosGiveBack:(NSUInteger)bytes    { @synchronized (self) { _used -= bytes <= _used ? bytes : _used; } }

/* Takes `bytes` of the heap for `resource`, or releases it and answers nil when there is no room (Metal's rule). */
- (id)hakiosCharge:(NSUInteger)bytes for:(id)resource
{
	if (resource == nil) {
		return nil;
	}
	BOOL full = NO;
	@synchronized (self) {
		full = bytes > _size - _used;
		if (!full) {
			_used += bytes;
		}
	}
	if (full) {
		/* B2L (B1L-0466, as Guacamole 0211): MPS sizes its heaps counting on -makeAliasable to free each temporary
		 * image for the next, and makeAliasable is a no-op here, so a full automatic heap refused MPS's textures
		 * (nil images, black blurs). The resource is the device's anyway: it stays, uncounted, tied to this heap. */
		static unsigned said;
		if (said++ < 3) {
			rw_print("B2L heap: full (%lu of %lu), resource of %lu bytes made outside it (B1L-0466)\n",
			    (unsigned long)_used, (unsigned long)_size, (unsigned long)bytes);
		}
		bytes = 0;
	}
	HakiosMetalHeapCharge *charge = [[HakiosMetalHeapCharge alloc] init];
	charge->_heap = [self retain];
	charge->_bytes = bytes;
	objc_setAssociatedObject(resource, &b2l_heap_charge_key, charge, OBJC_ASSOCIATION_RETAIN);
	[charge release];
	return resource;
}
- (id)newTextureWithDescriptor:(MTLTextureDescriptor *)descriptor
{
	MTLSizeAndAlign sa = [_device heapTextureSizeAndAlignWithDescriptor:descriptor];
	return [self hakiosCharge:sa.size for:[_device newTextureWithDescriptor:descriptor]];
}
- (id)newBufferWithLength:(NSUInteger)length options:(NSUInteger)options
{
	MTLSizeAndAlign sa = [_device heapBufferSizeAndAlignWithLength:length options:options];
	return [self hakiosCharge:sa.size for:[_device newBufferWithLength:length options:options]];
}
- (id)newTextureWithDescriptor:(MTLTextureDescriptor *)descriptor offset:(NSUInteger)offset
{
	(void)descriptor; (void)offset;
	return nil;   /* placement only, and this heap is automatic */
}
/* B2L (B1L-0466, from Guacamole's NBHeap): the SPI forms; offset UINT64_MAX means "anywhere" (automatic). */
- (id)textureWithDescriptor:(MTLTextureDescriptor *)descriptor offset:(uint64_t)offset
{
	return offset == UINT64_MAX ? [self newTextureWithDescriptor:descriptor] : nil;
}
- (id)bufferWithLength:(NSUInteger)length options:(NSUInteger)options offset:(uint64_t)offset
{
	return offset == UINT64_MAX ? [self newBufferWithLength:length options:options] : nil;
}
/* B2L (B1L-0466): MPSCore compares it across its cached heaps (WindowServer: "-[HakiosMetalHeap protectionOptions]:
 * unrecognized selector" from MPSAutoCache::GetTempTexture, 0465). Nothing is protected here. */
- (uint64_t)protectionOptions               { return 0; }
- (uint64_t)globalTraceObjectID             { return (uint64_t)(uintptr_t)self; }
- (id)newBufferWithLength:(NSUInteger)length options:(NSUInteger)options offset:(NSUInteger)offset
{
	(void)length; (void)options; (void)offset;
	return nil;
}
@end

static id
b2l_heap_of(id resource)
{
	HakiosMetalHeapCharge *charge = objc_getAssociatedObject(resource, &b2l_heap_charge_key);
	return charge != nil ? charge->_heap : nil;
}

/* Bytes per texel of the formats this driver is likely to be asked for (public MTLPixelFormat values); 4 for the rest. */
static NSUInteger
b2l_heap_texel_bytes(NSUInteger format)
{
	switch (format) {
	case MTLPixelFormatA8Unorm: case MTLPixelFormatR8Unorm: case MTLPixelFormatR8Unorm_sRGB:
	case MTLPixelFormatR8Snorm: case MTLPixelFormatR8Uint: case MTLPixelFormatR8Sint: case MTLPixelFormatStencil8:
		return 1;
	case MTLPixelFormatR16Unorm: case MTLPixelFormatR16Float: case MTLPixelFormatRG8Unorm: case MTLPixelFormatRG8Snorm:
	case MTLPixelFormatB5G6R5Unorm: case MTLPixelFormatDepth16Unorm: case MTLPixelFormatR16Uint: case MTLPixelFormatR16Sint:
		return 2;
	case MTLPixelFormatRG32Float: case MTLPixelFormatRGBA16Float: case MTLPixelFormatRGBA16Unorm:
	case MTLPixelFormatRGBA16Snorm: case MTLPixelFormatRGBA16Uint: case MTLPixelFormatRGBA16Sint:
	case MTLPixelFormatRG32Uint: case MTLPixelFormatRG32Sint: case MTLPixelFormatDepth32Float_Stencil8:
		return 8;
	case MTLPixelFormatRGBA32Float: case MTLPixelFormatRGBA32Uint: case MTLPixelFormatRGBA32Sint:
		return 16;
	default:
		return 4;
	}
}

/* B2L: the object behind -newTextureLayoutWithDescriptor:isHeapOrBufferBacked: (b2l_texture_layout.h),
 * with the eight methods of Apple's AGXTextureLayout. */
static unsigned b2l_metal_pixel_bytes(unsigned format);

static BOOL
b2l_txlay_of(MTLTextureDescriptor *d, struct b2l_txlay *l)
{
	NSUInteger type = [d textureType], slices = [d arrayLength];

	if (type == MTLTextureTypeCube || type == MTLTextureTypeCubeArray)
		slices *= 6;
	else if (type != MTLTextureType2D && type != MTLTextureType2DArray)
		return NO;
	if (d == nil || [d sampleCount] > 1 || [d depth] > 1)
		return NO;
	unsigned format = (unsigned)[d pixelFormat];
	return b2l_txlay_make(l, format, b2l_metal_pixel_bytes(format), [d width], [d height], [d mipmapLevelCount], slices);
}

struct b2l_txlay_mark { uint64_t part[2]; };

@interface B2LTextureLayout : NSObject {
	struct b2l_txlay _l;
	id _device;
}
- (instancetype)initWithLayout:(const struct b2l_txlay *)l device:(id)device;
@end

@implementation B2LTextureLayout
- (instancetype)initWithLayout:(const struct b2l_txlay *)l device:(id)device
{
	if ((self = [super init]) != nil) {
		_l = *l;
		_device = [device retain];
	}
	return self;
}
- (void)dealloc
{
	[_device release];
	[super dealloc];
}
- (id)device { return _device; }
- (NSUInteger)size { return _l.size; }
- (NSUInteger)alignment { return B2L_TXLAY_ROW; }
- (MTLSize)copyGranularity { return MTLSizeMake(_l.bw, _l.bh, 1); }
- (struct b2l_txlay_mark)watermark { return (struct b2l_txlay_mark){ { B2L_TXLAY_MARK0, B2L_TXLAY_MARK1 } }; }
/* cleared: the rows' padding goes into files */
- (void)initializeTextureMemory:(void *)memory { if (memory != NULL) memset(memory, 0, _l.size); }
- (void)finalizeTextureMemory:(void *)memory { if (memory != NULL) b2l_txlay_finish(&_l, memory); }
- (void)copyFromLinearBytes:(const void *)bytes linearOffset:(NSUInteger)offset linearBytesPerRow:(NSUInteger)row
	linearBytesPerImage:(NSUInteger)image toTextureMemory:(void *)memory textureSlice:(NSUInteger)slice
	textureLevel:(NSUInteger)level textureRegion:(MTLRegion)region
{
	(void)image;
	if (bytes == NULL || !b2l_txlay_copy(&_l, memory, slice, level, region.origin.x, region.origin.y, region.size.width,
	    region.size.height, (uint8_t *)(uintptr_t)bytes + offset, row, true))
		RW_AGAIN("B2L LAYOUT: copy into %ux%u level %lu refused: %lux%lu at %lu,%lu, %lu bytes a row\n", _l.width, _l.height,
			 (unsigned long)level, (unsigned long)region.size.width, (unsigned long)region.size.height,
			 (unsigned long)region.origin.x, (unsigned long)region.origin.y, (unsigned long)row);
}
- (void)copyFromTextureMemory:(const void *)memory textureSlice:(NSUInteger)slice textureLevel:(NSUInteger)level
	textureRegion:(MTLRegion)region toLinearBytes:(void *)bytes linearOffset:(NSUInteger)offset
	linearBytesPerRow:(NSUInteger)row linearBytesPerImage:(NSUInteger)image
{
	(void)image;
	if (bytes == NULL || !b2l_txlay_copy(&_l, (void *)(uintptr_t)memory, slice, level, region.origin.x, region.origin.y,
	    region.size.width, region.size.height, (uint8_t *)bytes + offset, row, false))
		RW_AGAIN("B2L LAYOUT: copy out of %ux%u level %lu refused: %lux%lu at %lu,%lu, %lu bytes a row\n", _l.width, _l.height,
			 (unsigned long)level, (unsigned long)region.size.width, (unsigned long)region.size.height,
			 (unsigned long)region.origin.x, (unsigned long)region.origin.y, (unsigned long)row);
}
@end

/*
 * B2L: PIPELINE REFLECTION. Metal's own is made by its compiler service and was nil here. VFX, which draws
 * the Weather wallpaper, binds everything by it: each buffer, texture and sampler by the NAME the shader gives
 * it, each plain value by its place in a struct. A pipeline without it drew with nothing bound.
 *
 * The library reads it out of the function's metadata (rwa_module_reflection). The objects are classes of ours
 * under Metal's public ones, for B2LSignatureType's reason, and are made when they are asked for: a set of VFX's
 * has hundreds of members behind its pointers and an application looks at a few. Not told: the vertex buffers of a
 * vertex descriptor, which Metal lists as "vertexBuffer.N" with isArgument NO; the application gave them itself.
 */
@interface B2LReflected : NSObject {   /* one function's: owns every rwa_reflect_type below it */
@public
	struct rwa_reflection *_r;
	id _function;
}
- (id)initWithFunction:(id)function;
- (NSArray *)bindings;
@end

/* the object for one type, or nil when it is not of the kind asked for */
static id b2l_reflected_type(B2LReflected *of, const struct rwa_reflect_type *t, NSUInteger kind);

#define B2L_REFLECTED_COMMON \
@public \
	B2LReflected *_of; \
	const struct rwa_reflect_type *_t;
#define B2L_REFLECTED_METHODS \
- (id)initWithType:(const struct rwa_reflect_type *)t of:(B2LReflected *)of \
{ \
	if ((self = [super init]) != nil) { \
		_of = [of retain]; \
		_t = t; \
	} \
	return self; \
}

@interface B2LReflectedMember : MTLStructMember { B2L_REFLECTED_COMMON }
- (id)initWithType:(const struct rwa_reflect_type *)t of:(B2LReflected *)of;
@end
@interface B2LReflectedStruct : MTLStructType { B2L_REFLECTED_COMMON NSArray *_members; }
- (id)initWithType:(const struct rwa_reflect_type *)t of:(B2LReflected *)of;
@end
@interface B2LReflectedArray : MTLArrayType { B2L_REFLECTED_COMMON }
- (id)initWithType:(const struct rwa_reflect_type *)t of:(B2LReflected *)of;
@end
@interface B2LReflectedPointer : MTLPointerType { B2L_REFLECTED_COMMON }
- (id)initWithType:(const struct rwa_reflect_type *)t of:(B2LReflected *)of;
@end
@interface B2LReflectedTexture : MTLTextureReferenceType { B2L_REFLECTED_COMMON }
- (id)initWithType:(const struct rwa_reflect_type *)t of:(B2LReflected *)of;
@end

@implementation B2LReflectedMember
B2L_REFLECTED_METHODS
- (void)dealloc { [_of release]; [super dealloc]; }
- (NSString *)name           { return [NSString stringWithUTF8String:_t->name ?: ""]; }
- (NSUInteger)offset         { return _t->offset; }
- (MTLDataType)dataType      { return (MTLDataType)_t->data_type; }
- (NSUInteger)argumentIndex  { return _t->id; }
- (MTLStructType *)structType    { return b2l_reflected_type(_of, _t, MTLDataTypeStruct); }
- (MTLArrayType *)arrayType      { return b2l_reflected_type(_of, _t, MTLDataTypeArray); }
- (MTLPointerType *)pointerType  { return b2l_reflected_type(_of, _t, MTLDataTypePointer); }
- (MTLTextureReferenceType *)textureReferenceType { return b2l_reflected_type(_of, _t, MTLDataTypeTexture); }
- (NSString *)description
{
	return [NSString stringWithFormat:@"%s dataType %u offset %u index %u", _t->name ?: "", _t->data_type,
	    _t->offset, _t->id];
}
@end

@implementation B2LReflectedStruct
B2L_REFLECTED_METHODS
- (void)dealloc { [_members release]; [_of release]; [super dealloc]; }
- (MTLDataType)dataType { return MTLDataTypeStruct; }
- (NSArray *)members
{
	@synchronized(self) {
		if (_members == nil) {
			NSMutableArray *all = [[NSMutableArray alloc] init];

			for (const struct rwa_reflect_type *m = _t->inner; m != NULL; m = m->next) {
				id o = [[B2LReflectedMember alloc] initWithType:m of:_of];

				[all addObject:o];
				[o release];
			}
			_members = all;
		}
	}
	return _members;
}
- (MTLStructMember *)memberByName:(NSString *)name
{
	const char *want = [name UTF8String];

	for (MTLStructMember *m in [self members]) {
		if (want != NULL && strcmp(((B2LReflectedMember *)m)->_t->name ?: "", want) == 0) {
			return m;
		}
	}
	return nil;
}
- (NSString *)description { return [NSString stringWithFormat:@"struct %@", [self members]]; }
@end

@implementation B2LReflectedArray
B2L_REFLECTED_METHODS
- (void)dealloc { [_of release]; [super dealloc]; }
- (MTLDataType)dataType              { return MTLDataTypeArray; }
- (NSUInteger)arrayLength            { return _t->count; }
- (NSUInteger)stride                 { return _t->stride; }
- (NSUInteger)argumentIndexStride    { return _t->id_stride; }
- (MTLDataType)elementType           { return (MTLDataType)_t->inner->data_type; }
- (MTLStructType *)elementStructType { return b2l_reflected_type(_of, _t->inner, MTLDataTypeStruct); }
- (MTLArrayType *)elementArrayType   { return b2l_reflected_type(_of, _t->inner, MTLDataTypeArray); }
- (MTLPointerType *)elementPointerType { return b2l_reflected_type(_of, _t->inner, MTLDataTypePointer); }
- (MTLTextureReferenceType *)elementTextureReferenceType { return b2l_reflected_type(_of, _t->inner, MTLDataTypeTexture); }
@end

@implementation B2LReflectedPointer
B2L_REFLECTED_METHODS
- (void)dealloc { [_of release]; [super dealloc]; }
- (MTLDataType)dataType              { return MTLDataTypePointer; }
- (MTLDataType)elementType           { return (MTLDataType)_t->inner->data_type; }
- (MTLBindingAccess)access           { return (MTLBindingAccess)_t->access; }
- (NSUInteger)alignment              { return _t->align; }
- (NSUInteger)dataSize               { return _t->size; }
- (BOOL)elementIsArgumentBuffer      { return _t->is_set; }
- (MTLStructType *)elementStructType { return b2l_reflected_type(_of, _t->inner, MTLDataTypeStruct); }
- (MTLArrayType *)elementArrayType   { return b2l_reflected_type(_of, _t->inner, MTLDataTypeArray); }
@end

@implementation B2LReflectedTexture
B2L_REFLECTED_METHODS
- (void)dealloc { [_of release]; [super dealloc]; }
- (MTLDataType)dataType        { return MTLDataTypeTexture; }
- (MTLDataType)textureDataType { return (MTLDataType)_t->texture_data_type; }
- (MTLTextureType)textureType  { return (MTLTextureType)_t->texture_type; }
- (MTLBindingAccess)access     { return (MTLBindingAccess)_t->access; }
- (BOOL)isDepthTexture         { return _t->depth; }
@end

static id
b2l_reflected_type(B2LReflected *of, const struct rwa_reflect_type *t, NSUInteger kind)
{
	Class c = kind == MTLDataTypeStruct ? [B2LReflectedStruct class] : kind == MTLDataTypeArray ? [B2LReflectedArray class] :
	    kind == MTLDataTypePointer ? [B2LReflectedPointer class] : [B2LReflectedTexture class];

	return t != NULL && t->data_type == kind ? [[(B2LReflectedStruct *)[c alloc] initWithType:t of:of] autorelease] : nil;
}

/* One binding: MTLArgument's answers and MTLBinding's, which are the same questions. An application tells the
 * kinds apart by protocol (Swift's `as? MTLBufferBinding`), so each kind is a class of its own. */
@interface B2LBinding : MTLArgument <MTLBinding> {
@public
	B2LReflected *_of;
	const struct rwa_reflect_binding *_b;
}
- (id)initWithBinding:(const struct rwa_reflect_binding *)b of:(B2LReflected *)of;
@end
@interface B2LBufferBinding : B2LBinding <MTLBufferBinding>
@end
@interface B2LThreadgroupBinding : B2LBinding <MTLThreadgroupBinding>
@end
@interface B2LTextureBinding : B2LBinding <MTLTextureBinding>
@end

@implementation B2LBinding
- (id)initWithBinding:(const struct rwa_reflect_binding *)b of:(B2LReflected *)of
{
	if ((self = [super init]) != nil) {
		_of = [of retain];
		_b = b;
	}
	return self;
}
- (void)dealloc { [_of release]; [super dealloc]; }
- (NSString *)name            { return [NSString stringWithUTF8String:_b->name]; }
- (MTLArgumentType)type       { return (MTLArgumentType)_b->kind; }
- (MTLBindingAccess)access    { return (MTLBindingAccess)_b->access; }
- (NSUInteger)index           { return _b->index; }
- (BOOL)isActive              { return _b->used; }
- (BOOL)isUsed                { return _b->used; }
- (BOOL)isArgument            { return YES; }
- (NSUInteger)arrayLength     { return _b->array_length; }
- (NSUInteger)bufferAlignment { return _b->kind == 0 ? _b->type->align : 0; }
- (NSUInteger)bufferDataSize  { return _b->kind == 0 ? _b->type->size : 0; }
- (MTLDataType)bufferDataType { return _b->kind == 0 ? (MTLDataType)_b->type->inner->data_type : MTLDataTypeNone; }
- (MTLStructType *)bufferStructType
{
	return _b->kind == 0 ? b2l_reflected_type(_of, _b->type->inner, MTLDataTypeStruct) : nil;
}
- (MTLPointerType *)bufferPointerType { return _b->kind == 0 ? b2l_reflected_type(_of, _b->type, MTLDataTypePointer) : nil; }
- (NSUInteger)threadgroupMemoryAlignment { return _b->kind == 1 ? _b->type->align : 0; }
- (NSUInteger)threadgroupMemoryDataSize  { return _b->kind == 1 ? _b->type->size : 0; }
- (MTLTextureType)textureType  { return (MTLTextureType)(_b->kind == 2 ? _b->type->texture_type : 0); }
- (MTLDataType)textureDataType { return (MTLDataType)(_b->kind == 2 ? _b->type->texture_data_type : 0); }
- (BOOL)isDepthTexture         { return _b->kind == 2 && _b->type->depth; }
- (NSString *)description
{
	return [NSString stringWithFormat:@"%s type %u index %u access %u used %d", _b->name, _b->kind, _b->index,
	    _b->access, _b->used];
}
@end
@implementation B2LBufferBinding
@end
@implementation B2LThreadgroupBinding
@end
@implementation B2LTextureBinding
@end

@implementation B2LReflected
- (id)initWithFunction:(id)function
{
	if ((self = [super init]) != nil) {
		NSData *air = [function respondsToSelector:sel_getUid("bitcodeData")] ?
		    ((NSData *(*)(id, SEL))objc_msgSend)(function, sel_getUid("bitcodeData")) : nil;
		char why[256] = "no bitcode";

		_function = [function retain];
		_r = air != nil && mesa.module_reflection != NULL ?
		    mesa.module_reflection([air bytes], [air length], [[function name] UTF8String], why, sizeof(why)) : NULL;
		if (_r == NULL) {
			rw_print("B2L: no reflection of %s: %s\n", [[function name] UTF8String] ?: "?", why);
		}
	}
	return self;
}
- (void)dealloc
{
	if (_r != NULL) {
		mesa.reflection_free(_r);
	}
	[_function release];
	[super dealloc];
}
- (NSArray *)bindings
{
	NSMutableArray *all = [NSMutableArray array];

	for (unsigned i = 0; _r != NULL && i < _r->binding_count; i++) {
		const struct rwa_reflect_binding *b = &_r->bindings[i];
		Class c = b->kind == 0 ? [B2LBufferBinding class] : b->kind == 1 ? [B2LThreadgroupBinding class] :
		    b->kind == 2 ? [B2LTextureBinding class] : [B2LBinding class];
		id o = [(B2LBinding *)[c alloc] initWithBinding:b of:self];

		[all addObject:o];
		[o release];
	}
	return all;
}
@end

/* a stage's bindings, read when first asked for: most pipelines are made with a reflection nobody looks at */
static NSArray *
b2l_stage_bindings(id owner, id *function, NSArray **bindings)
{
	@synchronized(owner) {
		if (*bindings == nil) {
			B2LReflected *r = *function != nil ? [[B2LReflected alloc] initWithFunction:*function] : nil;

			*bindings = [(r != nil ? [r bindings] : [NSArray array]) retain];
			[r release];
		}
	}
	return *bindings;
}

@interface B2LRenderReflection : MTLRenderPipelineReflection {
	id _vertex, _fragment;
	NSArray *_vertexBindings, *_fragmentBindings;
}
- (id)initWithVertex:(id)vertex fragment:(id)fragment;
@end
@implementation B2LRenderReflection
- (id)initWithVertex:(id)vertex fragment:(id)fragment
{
	if ((self = [super init]) != nil) {
		_vertex = [vertex retain];
		_fragment = [fragment retain];
	}
	return self;
}
- (void)dealloc
{
	[_vertexBindings release];
	[_fragmentBindings release];
	[_vertex release];
	[_fragment release];
	[super dealloc];
}
- (NSArray *)vertexBindings    { return b2l_stage_bindings(self, &_vertex, &_vertexBindings); }
- (NSArray *)fragmentBindings  { return b2l_stage_bindings(self, &_fragment, &_fragmentBindings); }
- (NSArray *)tileBindings      { return [NSArray array]; }
- (NSArray *)objectBindings    { return [NSArray array]; }
- (NSArray *)meshBindings      { return [NSArray array]; }
- (NSArray *)vertexArguments   { return [self vertexBindings]; }
- (NSArray *)fragmentArguments { return [self fragmentBindings]; }
- (NSArray *)tileArguments     { return [NSArray array]; }
- (NSString *)description
{
	return [NSString stringWithFormat:@"vertex %@ fragment %@", [self vertexBindings], [self fragmentBindings]];
}
@end

@interface B2LComputeReflection : MTLComputePipelineReflection {
	id _kernel;
	NSArray *_kernelBindings;
}
- (id)initWithKernel:(id)kernel;
@end
@implementation B2LComputeReflection
- (id)initWithKernel:(id)kernel
{
	if ((self = [super init]) != nil) {
		_kernel = [kernel retain];
	}
	return self;
}
- (void)dealloc
{
	[_kernelBindings release];
	[_kernel release];
	[super dealloc];
}
- (NSArray *)bindings  { return b2l_stage_bindings(self, &_kernel, &_kernelBindings); }
- (NSArray *)arguments { return [self bindings]; }
- (NSString *)description { return [[self bindings] description]; }
@end
/* end of pipeline reflection */

/* called before _MTLDevice's own init */
static void
b2l_keep_metal_cache(void)
{
#if !TARGET_OS_OSX
	char args[1024] = "";
	size_t len = sizeof(args) - 1;

	/* beyond2lte: Metal keeps every function its compiler service specialises in <caches>/com.apple.metal/<n>/libraries.*
	 * and throws the file away at the first use after a restart, because it is keyed by kern.bootsessionuuid. An iPhone
	 * hardly notices, its shaders come compiled for its GPU; here each is specialised from AIR, so backboardd, SpringBoard
	 * and iconservicesagent waited some 15 s each in every boot, and the Weather wallpaper ran into the 10 s scene
	 * watchdog. This is libCoreFSCache's own switch to keep the file; it must be set before the device opens it.
	 * What the switch skips is the check of the list's header, not that of its entries and of the data
	 * file's size. b2l_metal_keep=0 leaves it alone. */
	(void)sysctlbyname("kern.bootargs", args, &len, NULL, 0);
	if (strstr(args, "b2l_metal_keep=0") == NULL) {
		setenv("FS_CACHE_REUSE_ON_REBOOT", "1", 0);
	}
	/* iconservicesagent gives Metal a folder of its own in the icon store and never makes it. Metal makes only the one
	 * below it, so the file could not be opened, and every time the home screen came back some 55 functions were
	 * specialised again for the Calendar icon (IconServices keeps no icon that changes): it was empty for up to 6 s.
	 * Only for a user without a home: asking for the folder settles it, and an app may still want to set its own. */
	struct passwd *user = getpwuid(geteuid());
	NSString *(*get_path)(void) = (NSString *(*)(void))dlsym(RTLD_DEFAULT, "MTLGetShaderCachePath");
	if (get_path != NULL && user != NULL && user->pw_dir != NULL && strstr(user->pw_dir, "/var/empty") != NULL) {
		const char *path = [get_path() fileSystemRepresentation];
		int made = path != NULL ? mkdir(path, 0700) : -1;
		int error = made == 0 ? 0 : errno;
		rw_print("Metal's own shader cache in ...%s: %s\n", path == NULL ? "nowhere" : strlen(path) > 90 ? path + strlen(path) - 90 : path,
			 made == 0 ? "made" : strerror(error));
	}
#endif
}

@implementation HakiosMetalDevice

+ (void)load
{
	ensure_spi(self);
}

- (instancetype)initWithAcceleratorPort:(io_service_t)port
{
	ensure_spi([self class]);
	b2l_keep_metal_cache();

	self = [super init];
	if (self == nil) {
		return nil;
	}
	_acceleratorService = port;
	if (port != IO_OBJECT_NULL) {
		IOObjectRetain(port);
	}

	/* The gpu this driver would actually drive. Not fatal if it is absent: the port
	 * starts the Adreno only with the boot argument gpu=1, and a device object that
	 * cannot allocate is still the thing under test until the resource layer exists. */
	io_service_t gpu = IOServiceGetMatchingService(0, IOServiceMatching("HakiosGPU"));

	_gpu = IO_OBJECT_NULL;
	if (gpu == IO_OBJECT_NULL) {
		/* (on the Galaxy S9 there never is: its GPU is the Mali, HakiosMali, which only the
		 * compiler library below opens, through Mesa's panfrost) */
		rw_print("no HakiosGPU service (no Adreno, or it was not started)\n");
	} else {
		kern_return_t kr = IOServiceOpen(gpu, mach_task_self(), 0, &_gpu);

		rw_print("HakiosGPU client %s (%#x)\n",
		         kr == KERN_SUCCESS ? "opened" : "refused", kr);
		IOObjectRelease(gpu);
	}

	/* And the compiler, if it is there. Its absence is not fatal: the device still has to
	 * exist and answer, it just cannot make a pipeline (and says so when asked). */
	if (mesa_available()) {
		char why[256] = { 0 };

		_mesa = mesa.device_open(why, sizeof(why));
		rw_print("the compiler library %s\n",
		         _mesa != NULL ? mesa.device_name(_mesa) : why);
	}

	/* The struct Metal reads out of this device by raw pointer, filled here rather than on
	 * demand: the pointer is handed out without a lock, from whichever thread a renderer
	 * happens to be on, and here is the one moment when nobody can have asked yet. The
	 * name is Apple's own rule for a device that declines -- its -name with the spaces
	 * taken out (0x181a3ca0c) -- but the bytes are COPIED, which Apple's branch does not
	 * need to do: it keeps the autoreleased -UTF8String in a struct on its own stack and is
	 * done with it nine instructions later, while this one is answered to callers for as
	 * long as the device lives. See -targetDeviceInfo. */
	NSString *plain = [[self name] stringByReplacingOccurrencesOfString:@" "
								 withString:@""];
	const char *bytes = [plain UTF8String];

	snprintf(_targetName, sizeof(_targetName), "%s", bytes != NULL ? bytes : "");
	_target.target = 0;
	_target.version = 0;
	_target.name = _targetName;
	rw_print("targetDeviceInfo answers {0, 0, \"%s\"} -- _MTLDevice's own entry "
	         "answers NULL and Metal reads it without looking, so the precompiled pipelines "
	         "this device will be asked for are pipelines.%s\n", _target.name, _target.name);
	return self;
}

- (struct rwa_device *)mesaDevice
{
	return _mesa;
}

- (void)dealloc
{
	if (_mesa != NULL) {
		mesa.device_close(_mesa);
	}
	if (_gpu != IO_OBJECT_NULL) {
		IOServiceClose(_gpu);
	}
	if (_acceleratorService != IO_OBJECT_NULL) {
		IOObjectRelease(_acceleratorService);
	}
	[super dealloc];
}

/* The profile is what -[_MTLDevice initLimits] switches on, and it was swept on the device:
 * 0, 1 and 4 to 9 fill the limits table, while 2, 3 and 10 to 12 abort inside Apple on
 * `_limits.maxColorAttachments > 0`. 0 is taken because it is the lowest that works and
 * because its table (31 buffers, 16 samplers, 512 threads per threadgroup, 16 KB of
 * threadgroup memory, 8192 textures) is a plausible floor for this Adreno.
 *
 * "Which profile the hardware deserves is a separate question, to be answered when something
 * is drawn" -- and something has now been drawn, so here is the answer so far. This number is
 * the ONLY input Apple has for what this device supports: -[_MTLDevice initGPUFamilySupport]
 * switches on it and pushes a list of MTLGPUFamily into the vector that -supportsFamily:
 * searches. Profile 0 pushes Apple1 and Common1 and nothing else.
 *
 * That is why SpringBoard cannot start. Siri's orb prewarms an MPSImageGaussianBlur, and
 * MPSDevice::GetMPSDevice is a descending ladder of -supportsFamily: from Apple8 (1008) down
 * to Apple2 (1002) which returns NULL when none answers. It never asks about Apple1 -- the
 * constant 0x3e9 is nowhere in that function -- so the one family we claim is the one family
 * it does not want, and the process aborts in MPSKernel with "Failed to get MPSDevice"
 * (docs/metal.md 10.47). Profile 1 is the lowest that pushes Apple2.
 *
 * So the profile is a boot-arg (metal_profile=N), not because it should stay configurable but
 * because the cost of each step up has to be measured rather than argued: every family claimed
 * is a promise, and some of those promises this driver cannot keep. Answering LESS is not the
 * safe direction either -- an empty family vector makes
 * +[MTLFXSpatialScalerDescriptor supportsDevice:] take this for a discrete GPU and say yes
 * unconditionally -- so there is no answer here that is safe by default, only one that is
 * measured. Apple's own A11 driver answers 5.
 */
- (NSUInteger)featureProfile
{
	static NSUInteger profile = (NSUInteger)-1;

	if (profile == (NSUInteger)-1) {
		char args[1024] = "";
		size_t size = sizeof(args) - 1;
		const char *at;

		profile = 1;   /* B2L (B1L-0332): Apple1-2. 0331: at 4 (Apple3) CoreAnimation draws the screen in BGRA10_XR (550), which this Mesa has no format for: backboardd aborted twice, CPU rendering */
		if (sysctlbyname("kern.bootargs", args, &size, NULL, 0) == 0 &&
		    (at = strstr(args, "metal_profile=")) != NULL && (at == args || at[-1] == ' ')) {
			profile = (NSUInteger)strtoul(at + strlen("metal_profile="), NULL, 10);
		}
		rw_print("feature profile %lu, which is what Metal reads this device's "
		         "whole capability surface out of (metal_profile= to change it; 0 claims Apple1 "
		         "alone, 1 adds Apple2, which is the lowest rung MPS asks about)\n",
		         (unsigned long)profile);
	}
	return profile;
}

/* beyond2lte: WebKit's ANGLE offers WebGL 2 to a page only from Apple4 on. What it does with Apple3 and 4 (swizzles,
 * dispatches that do not divide, base vertices, a multisample store with its resolve, comparisons in a sampler) this
 * driver has, tests/test_metal_webgl.py. The answer is for that library alone: at Apple3 CoreAnimation would draw in
 * extended-range formats, see -featureProfile. */
static BOOL
b2l_asked_by(const void *caller, const char *image)
{
	Dl_info info;

	return dladdr(caller, &info) != 0 && info.dli_fname != NULL && strstr(info.dli_fname, image) != NULL;
}

static BOOL
b2l_asked_by_angle(const void *caller)
{
	return b2l_asked_by(caller, "/libANGLE");
}

#if !TARGET_OS_OSX
- (BOOL)supportsFamily:(NSInteger)family
{
	if ((family == MTLGPUFamilyApple3 || family == MTLGPUFamilyApple4) &&
	    b2l_asked_by_angle(ptrauth_strip(__builtin_return_address(0), ptrauth_key_return_address))) {
		RW_ONCE("Apple3 and Apple4 said yes to ANGLE, for WebGL 2\n");
		return YES;
	}
	/* To QuartzCore, Apple1 means one thing that matters here: a decoded video's surface may be opened as one texture
	 * in Apple's private YCbCr formats (500, 501, 562), whose conversion is done by the sampler. This driver has none
	 * of them, so the import failed and videos were black. Told no, QuartzCore opens the two planes as R8 and RG8 and
	 * converts them in its shader. The other things it derives from Apple1 are raster order groups (not offered
	 * anyway) and native 16-bit floats, which is answered below. */
	if (family == MTLGPUFamilyApple1 &&
	    b2l_asked_by(ptrauth_strip(__builtin_return_address(0), ptrauth_key_return_address), "/QuartzCore")) {
		RW_ONCE("Apple1 said no to QuartzCore, so that it reads videos plane by plane\n");
		return NO;
	}
	return [super supportsFamily:family];
}

/* Asked by QuartzCore when Apple1 was denied; the G76 has them. Everyone else gets Metal's own answer. */
- (BOOL)supportsNativeHardwareFP16
{
	struct objc_super up = { self, [HakiosMetalDevice superclass] };

	if (b2l_asked_by(ptrauth_strip(__builtin_return_address(0), ptrauth_key_return_address), "/QuartzCore"))
		return YES;
	if (![[HakiosMetalDevice superclass] instancesRespondToSelector:_cmd])
		return NO;
	return ((BOOL (*)(struct objc_super *, SEL))objc_msgSendSuper)(&up, _cmd);
}
#else
/* B2L (B1L-0464): macOS's MPSDevice::GetMPSDevice asks -supportsFamily: from Apple11 (1011) down to Apple5 (1005) only,
 * never Apple2, so with profile 1 it got no MPSDevice and MPSAutoCache read through NULL (+0x228): WindowServer died in
 * SkyLight desktop_window_effects_update right after the login. Apple5 is said yes to MPSCore alone (by the caller's
 * image), so CoreAnimation and the rest still see profile 1's families. */
- (BOOL)supportsFamily:(NSInteger)family
{
	if ((family == MTLGPUFamilyApple3 || family == MTLGPUFamilyApple4) && b2l_asked_by_angle(__builtin_return_address(0)))
		return YES;
	if (family == 1005) {
		Dl_info info;

		if (dladdr(__builtin_return_address(0), &info) != 0 && info.dli_fname != NULL &&
		    strstr(info.dli_fname, "/MPSCore") != NULL) {
			RW_ONCE("B2L MPS: Apple5 (1005) said yes to MPSCore, for its MPSDevice (B1L-0464)\n");
			return YES;
		}
	}
	return [super supportsFamily:family];
}
#endif

/* A placeholder, and named as one: nothing has yet measured what the kernel's gemNew will
 * give in one allocation. It only has to be non-zero for initLimits to accept it. */
- (id)newSharedEvent   /* B2L (B1L-0246); said once per process: does RenderBox (the icons) use events? */
{
	RW_ONCE("B2L EVENT: a shared event asked for (it was nil until B1L-0246)\n");
	return [[HakiosMetalSharedEvent alloc] initWithDevice:self];
}
- (id)newEvent
{
	RW_ONCE("B2L EVENT: an event asked for (it was nil until B1L-0246)\n");
	return [[HakiosMetalSharedEvent alloc] initWithDevice:self];
}
- (uint64_t)maxBufferLength
{
	return 256ULL << 20;
}

/*
 * The render pipeline, by the same rule as the compute one: both of _MTLDevice's entry points
 * go through its nil -compiler, so a driver that leaves them alone gets nil and no reason.
 *
 * One asymmetry is deliberate and is the measured road rather than a shortcut. When the
 * descriptor names no vertex function, the compiler library supplies a pass-through vertex
 * stage over the whole attachment -- which is exactly how air_run has drawn every fragment
 * shader of the corpus, 255 of them compared pixel by pixel (docs/air.md). A descriptor that
 * does name one passes both modules and nothing is generated.
 */
/* B2L (B1L-0085): where a specialised function keeps its function constant values. The pipeline is built from
 * -bitcodeData, the unspecialised module, and air_module_function_constants reads no values (every constant 0):
 * which object carries QuartzCore's values is what this prints, for the first few functions -- the class, and every
 * instance variable along the class chain whose name speaks of constants or specialisation, with what it holds. */
/*
 * B2L (B1L-0233, diagnostic): RenderBox's "custom effect" pipelines call a function the module only declares
 * (air.visible_function_reference custom_fn), which Metal resolves from what the pipeline links. Say what it links,
 * and send each linked function's module to the Mac as "B2LMOD l-<name>" (scripts/extract-b2lmod.py).
 */
static void
b2l_dump_linked(const char *name, NSData *bc)
{
	static unsigned modules;
	static size_t sent;
	static char seen[64][96];
	static const char b64[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
	const unsigned char *in = [bc bytes];
	size_t size = [bc length], o = 0;
	char tag[96];

	if (in == NULL || size == 0 || modules >= 64 || size > 300000 || sent + size > 4000000) {   /* B1L-0262: 4 MB */
		return;
	}
	snprintf(tag, sizeof(tag), "l-%.70s-%zu", name, size);   /* B1L-0257: the size too: RenderBox has several custom_fn */
	for (char *q = tag; *q; q++) {
		if (*q == ' ' || *q == '/' || *q == ':') {
			*q = '_';
		}
	}
	for (unsigned k = 0; k < modules; k++) {
		if (strcmp(seen[k], tag) == 0) {
			return;
		}
	}
	snprintf(seen[modules++], sizeof(seen[0]), "%s", tag);
	sent += size;
	char *enc = malloc(4 * ((size + 2) / 3) + 1);
	if (enc == NULL) {
		return;
	}
	for (size_t i = 0; i < size; i += 3) {
		unsigned v = in[i] << 16 | (i + 1 < size ? in[i + 1] << 8 : 0) | (i + 2 < size ? in[i + 2] : 0);
		enc[o++] = b64[(v >> 18) & 63];
		enc[o++] = b64[(v >> 12) & 63];
		enc[o++] = i + 1 < size ? b64[(v >> 6) & 63] : '=';
		enc[o++] = i + 2 < size ? b64[v & 63] : '=';
	}
	unsigned chunks = (unsigned)((o + 191) / 192);
	for (int copy = 0; copy < 2; copy++) {
		for (unsigned c = 0; c < chunks; c++) {
			const char *part = enc + (size_t)c * 192;
			size_t len = o - (size_t)c * 192 < 192 ? o - (size_t)c * 192 : 192;
			uint32_t h = 2166136261u;
			char line[400];

			for (size_t k = 0; k < len; k++) {
				h = (h ^ (unsigned char)part[k]) * 16777619u;
			}
			int n = snprintf(line, sizeof(line), "B2LMOD %s %u/%u %08x %.*s", tag, c, chunks, h, (int)len, part);
			if (n > 0) {
				(void)sysctlbyname("kern.hakios.say", NULL, NULL, line,
						   (size_t)(n < (int)sizeof(line) - 1 ? n : (int)sizeof(line) - 1));
			}
			if ((c & 31) == 31) {
				usleep(2000);
			}
		}
	}
	free(enc);
}

static BOOL
b2l_calls_visible(id fn)
{
	static const char needle[] = "air.visible_function_reference";
	NSData *bc;

	if (fn == nil || ![fn respondsToSelector:sel_getUid("bitcodeData")]) {
		return NO;
	}
	bc = [fn performSelector:sel_getUid("bitcodeData")];
	return bc != nil && memmem([bc bytes], [bc length], needle, sizeof(needle) - 1) != NULL;
}

static void
b2l_say_linked_list(const char *what, id list)
{
	if (list == nil) {
		return;
	}
	if (![list respondsToSelector:@selector(count)]) {
		rw_print("B2L LINKED:   %s: a %s\n", what, class_getName(object_getClass(list)));
		return;
	}
	rw_print("B2L LINKED:   %s: %lu\n", what, (unsigned long)[list count]);
	for (id f in list) {
		NSData *bc = [f respondsToSelector:sel_getUid("bitcodeData")] ? [f performSelector:sel_getUid("bitcodeData")] : nil;
		const char *nm = [f respondsToSelector:@selector(name)] ? [[f name] UTF8String] : NULL;

		rw_print("B2L LINKED:     %s, class %s, type %ld, bitcode %lu bytes\n", nm ?: "?",
			 class_getName(object_getClass(f)),
			 [f respondsToSelector:@selector(functionType)] ? (long)[f functionType] : -1L,
			 (unsigned long)[bc length]);
		if (bc != nil && nm != NULL) {
			b2l_dump_linked(nm, bc);
		}
	}
}

static void
b2l_say_linked(id descriptor, id vertex, id fragment)
{
	static unsigned said;
	const char *sels[2] = { "vertexLinkedFunctions", "fragmentLinkedFunctions" };
	id fns[2] = { vertex, fragment };

	/* beyond2lte: only when asked. The Weather wallpaper's modules alone took the rest of the process's lines */
	static int wanted = -1;
	if (wanted < 0) {
		wanted = getenv("B2L_METAL_LINKED") != NULL;
	}
	if (!wanted || said >= 12 || (!b2l_calls_visible(vertex) && !b2l_calls_visible(fragment))) {
		return;
	}
	said++;
	rw_print("B2L LINKED: pipeline %s + %s calls a visible function\n", [[vertex name] UTF8String] ?: "-",
		 [[fragment name] UTF8String] ?: "-");
	for (int i = 0; i < 2; i++) {
		SEL sel = sel_getUid(sels[i]);
		id lf;

		if (!b2l_calls_visible(fns[i])) {
			continue;
		}
		if (![descriptor respondsToSelector:sel]) {
			rw_print("B2L LINKED:   the descriptor does not answer %s\n", sels[i]);
			continue;
		}
		lf = [descriptor performSelector:sel];
		rw_print("B2L LINKED:   %s: %s\n", sels[i], lf ? class_getName(object_getClass(lf)) : "nil");
		if (lf == nil) {
			continue;
		}
		if ([lf respondsToSelector:@selector(functions)]) {
			b2l_say_linked_list("functions", [lf performSelector:@selector(functions)]);
		}
		if ([lf respondsToSelector:sel_getUid("binaryFunctions")]) {
			b2l_say_linked_list("binaryFunctions", [lf performSelector:sel_getUid("binaryFunctions")]);
		}
		if ([lf respondsToSelector:sel_getUid("privateFunctions")]) {
			b2l_say_linked_list("privateFunctions", [lf performSelector:sel_getUid("privateFunctions")]);
		}
		if ([lf respondsToSelector:sel_getUid("groups")]) {
			id g = [lf performSelector:sel_getUid("groups")];
			if (g != nil) {
				rw_print("B2L LINKED:   groups: %.400s\n",
					 [[[g description] stringByReplacingOccurrencesOfString:@"\n" withString:@" "] UTF8String]);
			}
		}
	}
}

static void
b2l_describe_function(id fn, const char *stage)
{
	static unsigned said;
	if (fn == nil || said >= 6) {
		return;
	}
	said++;
	if (!B2L_QUIET) rw_print("B2L fc: %s function %s, class %s\n", stage, [[fn name] UTF8String] ?: "?",
	    class_getName(object_getClass(fn)));
	for (Class k = object_getClass(fn); k != Nil; k = class_getSuperclass(k)) {
		unsigned n = 0;
		Ivar *iv = class_copyIvarList(k, &n);
		for (unsigned i = 0; i < n; i++) {
			const char *nm = ivar_getName(iv[i]), *ty = ivar_getTypeEncoding(iv[i]);
			if (nm == NULL || (!strcasestr(nm, "onstant") && !strcasestr(nm, "pecial") &&
			    !strcasestr(nm, "value") && !strcasestr(nm, "unction"))) {
				continue;
			}
			NSString *d = @"(not an object)";
			if (ty != NULL && ty[0] == '@') {
				id o = object_getIvar(fn, iv[i]);
				d = o ? [[o description] stringByReplacingOccurrencesOfString:@"\n" withString:@" "] : @"nil";
			}
			if (!B2L_QUIET) rw_print("B2L fc:   %s.%s %s = %.300s\n", class_getName(k), nm, ty ?: "?", [d UTF8String]);
		}
		free(iv);
	}
}

/* B2L (B1L-0233, diagnostic): how RenderBox makes the function its custom effects call -- a stitched library, or
 * source compiled while it runs. What it asks and what Metal.framework answered; the work stays Metal's own. */
- (id)newLibraryWithStitchedDescriptor:(id)d error:(NSError **)error
{
	static unsigned said;
	id lib = nil;
	struct objc_super sup = { self, [_MTLDevice class] };

	if (class_getInstanceMethod([_MTLDevice class], _cmd) != NULL) {
		lib = ((id (*)(struct objc_super *, SEL, id, NSError **))objc_msgSendSuper)(&sup, _cmd, d, error);
	}
	if (said++ < 12) {
		id fns = [d respondsToSelector:@selector(functions)] ? [d performSelector:@selector(functions)] : nil;
		id graphs = [d respondsToSelector:sel_getUid("functionGraphs")] ? [d performSelector:sel_getUid("functionGraphs")] : nil;
		rw_print("B2L STITCH: %lu functions, %lu graphs -> %s%s%.200s\n", (unsigned long)[fns count],
			 (unsigned long)[graphs count], lib ? class_getName(object_getClass(lib)) : "nil",
			 lib || error == NULL || *error == nil ? "" : ": ",
			 lib || error == NULL || *error == nil ? "" : [[*error description] UTF8String]);
		b2l_say_linked_list("stitched functions", fns);
		for (id g in graphs) {
			rw_print("B2L STITCH:   graph %.900s\n",
				 [[[g description] stringByReplacingOccurrencesOfString:@"\n" withString:@" "] UTF8String]);
		}
	}
	return lib;
}

- (id)newLibraryWithSource:(NSString *)source options:(id)options error:(NSError **)error
{
	static unsigned said;
	id lib = nil;
	struct objc_super sup = { self, [_MTLDevice class] };

	if (class_getInstanceMethod([_MTLDevice class], _cmd) != NULL) {
		lib = ((id (*)(struct objc_super *, SEL, id, id, NSError **))objc_msgSendSuper)(&sup, _cmd, source, options, error);
	}
	if (said++ < 12) {
		rw_print("B2L SOURCE: %lu characters -> %s%s%.200s\n", (unsigned long)[source length],
			 lib ? class_getName(object_getClass(lib)) : "nil",
			 lib || error == NULL || *error == nil ? "" : ": ",
			 lib || error == NULL || *error == nil ? "" : [[*error description] UTF8String]);
		rw_print("B2L SOURCE:   %.900s\n",
			 [[source stringByReplacingOccurrencesOfString:@"\n" withString:@" | "] UTF8String] ?: "");
	}
	return lib;
}

- (id)newRenderPipelineStateWithDescriptor:(MTLRenderPipelineDescriptor *)descriptor
				     error:(NSError **)error
{
	B2L_MESA_SCOPE();   /* B2L (B1L-0259) */
	static SEL bitcode;
	b2l_describe_function([descriptor fragmentFunction], "fragment");   /* B2L (B1L-0085) */

	if (bitcode == NULL) {
		bitcode = sel_getUid("bitcodeData");
	}
	if (descriptor == nil) {
		return [self fail:error with:@"no render pipeline descriptor"];
	}
	if (_mesa == NULL) {
		return [self fail:error with:@"there is no GPU compiler here: either the GPU "
					     @"was not started (gpu=1 for the Adreno, mali=9 for "
					     @"the Mali) or libhakiosair.dylib is "
					     @"missing or older than this driver"];
	}
	if (mesa.render_create == NULL) {
		/* The order of these two matters: the first version asked about render_create
		 * first and would have told a caller that a library which never loaded "can
		 * compute but not yet draw", which is a sentence about a library that is not
		 * there. */
		return [self fail:error with:@"this compiler library can compute but not yet "
					     @"draw"];
	}

	id vertex = [descriptor vertexFunction];
	id fragment = [descriptor fragmentFunction];

	b2l_say_linked(descriptor, vertex, fragment);   /* B2L (B1L-0233) */
	/* beyond2lte: no fragment function is a depth-only pipeline (VFX's shadow maps); the library makes the empty stage */
	if (fragment == nil && vertex == nil) {
		return [self fail:error with:@"the descriptor has no vertex and no fragment function"];
	}
	if ((fragment != nil && ![fragment respondsToSelector:bitcode]) ||
	    (vertex != nil && ![vertex respondsToSelector:bitcode])) {
		return [self fail:error with:@"a function in this descriptor does not answer "
					     @"bitcodeData, so its AIR cannot be read"];
	}
	NSData *fragment_air = fragment != nil ?
	    ((NSData *(*)(id, SEL))objc_msgSend)(fragment, bitcode) : nil;
	NSData *vertex_air = vertex != nil ?
	    ((NSData *(*)(id, SEL))objc_msgSend)(vertex, bitcode) : nil;

	if (fragment != nil && [fragment_air length] == 0) {
		return [self fail:error with:@"the fragment function has no bitcode"];
	}
	{   /* B2L (B1L-0450, diagnostic): macOS's white screen. Each pipeline's attachments: format, blending, mask */
		static int shapes;
		if (shapes < 120) {
			shapes++;
			for (unsigned i = 0; i < 8; i++) {
				MTLRenderPipelineColorAttachmentDescriptor *a = [descriptor colorAttachments][i];
				if ([a pixelFormat] == MTLPixelFormatInvalid)
					continue;
				b2l_say("B2L PIPESHAPE: %s %s c%u format %lu blend %d mask %lx rgb %lu/%lu op %lu alpha %lu/%lu op %lu",
				        getprogname(), [[fragment name] UTF8String] ?: "?", i, (unsigned long)[a pixelFormat],
				        (int)[a isBlendingEnabled], (unsigned long)[a writeMask],
				        (unsigned long)[a sourceRGBBlendFactor], (unsigned long)[a destinationRGBBlendFactor],
				        (unsigned long)[a rgbBlendOperation], (unsigned long)[a sourceAlphaBlendFactor],
				        (unsigned long)[a destinationAlphaBlendFactor], (unsigned long)[a alphaBlendOperation]);
			}
		}
	}
	{   /* B2L (B1L-0449, diagnostic): macOS's white screen. The colour passes' AIR, to read on the Mac (air2nir --ll) */
		const char *fn = [[fragment name] UTF8String] ?: "";
		if (strncmp(fn, "Tc3x", 4) == 0 || strstr(fn, "c3m") != NULL || strncmp(fn, "SimpleTexture", 13) == 0 ||
		    strcmp(fn, "TimgA2Xh_Isrc") == 0 || strcmp(fn, "A2Xh") == 0) {   /* B1L-0452: + Timg, A2Xh, vertex */
			for (int st = 0; st < 2; st++) {
				NSData *air = st ? vertex_air : fragment_air;
				const char *nm = st ? ([[vertex name] UTF8String] ?: "vertex") : fn;
				char path[256];
				if (air == nil)
					continue;
				snprintf(path, sizeof(path), "/private/tmp/b2l-air-%.120s-%s.bc", nm, getprogname());
				if (access(path, F_OK) != 0) {
					BOOL ok = [air writeToFile:[NSString stringWithUTF8String:path] atomically:NO];
					b2l_say("B2L AIRDUMP: %s (for %s) %lu bytes -> %s", path, fn, (unsigned long)[air length],
					        ok ? "written" : "failed");
				}
			}
		}
	}

	struct rwa_render_shape shape = { .sample_count = (unsigned)[descriptor sampleCount] };

	/*
	 * THE COLOUR ATTACHMENTS, each one's format AND ITS BLEND STATE.
	 *
	 * The blend half is what the home screen was missing: with no blend state in the
	 * contract the library made every pipeline opaque, and CoreAnimation composites with
	 * PREMULTIPLIED ALPHA -- so a label layer whose background is transparent black was
	 * drawn as opaque black, which is the black box behind every icon name in the
	 * photographs.
	 *
	 * All eight are read, as the formats are, and for the same reason: Apple's array
	 * answers -objectAtIndexedSubscript: for every index in range and an attachment an
	 * application never touched holds Apple's own defaults -- blendingEnabled NO,
	 * writeMask All, the factors One and Zero, both operations Add (MTLRenderPipeline.h).
	 * Nothing is interpreted here. Every number goes across as Metal's own and the
	 * library maps the three enumerations by table, because a cast between them is wrong:
	 * MTLBlendFactor and pipe_blendfactor agree on two of nineteen values and
	 * MTLColorWriteMask's bits run in the opposite order to Gallium's colormask.
	 *
	 * `color_blend_count` is set to eight -- all eight entries filled in -- and NOT to
	 * the attachment count: a zero there means "this shape carries no blend state at
	 * all", which is the old opaque behaviour, and that is a thing this driver must never
	 * say by accident.
	 */
	for (unsigned i = 0; i < 8; i++) {
		MTLRenderPipelineColorAttachmentDescriptor *attachment =
		    [[descriptor colorAttachments] objectAtIndexedSubscript:i];
		unsigned format = attachment != nil ? (unsigned)[attachment pixelFormat] : 0;

		shape.color_format[i] = format;
		if (format != 0) {
			shape.color_count = i + 1;
		}
		if (attachment == nil) {
			/* an array that answered nil has no defaults to pass on, so this
			 * entry says what Metal's own untouched descriptor says: no
			 * blending, every channel written */
			shape.color_blend[i].write_mask = 0xf;   /* MTLColorWriteMaskAll */
			continue;
		}
		shape.color_blend[i].blending_enabled =
		    [attachment isBlendingEnabled] ? 1 : 0;
		shape.color_blend[i].rgb_blend_operation =
		    (unsigned)[attachment rgbBlendOperation];
		shape.color_blend[i].alpha_blend_operation =
		    (unsigned)[attachment alphaBlendOperation];
		shape.color_blend[i].source_rgb_blend_factor =
		    (unsigned)[attachment sourceRGBBlendFactor];
		shape.color_blend[i].destination_rgb_blend_factor =
		    (unsigned)[attachment destinationRGBBlendFactor];
		shape.color_blend[i].source_alpha_blend_factor =
		    (unsigned)[attachment sourceAlphaBlendFactor];
		shape.color_blend[i].destination_alpha_blend_factor =
		    (unsigned)[attachment destinationAlphaBlendFactor];
		shape.color_blend[i].write_mask = (unsigned)[attachment writeMask];
	}
	shape.color_blend_count = 8;
	/*
	 * And the measurement this was built to make: what the window server actually asks
	 * for, one line per attachment it has, printed BEFORE the library can refuse any of
	 * it. These are Metal's own numbers, so `blend 1 rgb 1/5 op 0 alpha 1/5 op 0` is
	 * premultiplied source-over (One, OneMinusSourceAlpha, Add) and `blend 1 rgb 4/5` is
	 * straight alpha instead -- the one distinction a boot log has to be able to make.
	 *
	 * THE LABEL IS HERE BECAUSE IT IS THE ANSWER. CoreAnimation builds a pipeline's
	 * label out of the specification it compiled: `encode_segment` emits a `B<mnemonic>`
	 * segment IF AND ONLY IF the fixed-function blend mode is not its "none" value
	 * (0x36), so `com.apple.coreanimation.draw.PBGRABsovXm_...` is a pipeline whose
	 * blending this descriptor carries and `com.apple.coreanimation.draw.PBGRAXm_...` is
	 * one that blends INSIDE ITS FRAGMENT SHADER and leaves this descriptor at Apple's
	 * defaults. One grep over a boot log then says which of the two the home screen is
	 * made of, which no amount of reading the enumerations can.
	 */
	bool blend_is_new = false;

	for (unsigned i = 0; i < shape.color_count; i++) {
		blend_is_new |= rw_blend_line(i, shape.color_format[i],
		                              &shape.color_blend[i]);
	}
	/* and the label, on a pipeline whose blend configuration has not been seen before:
	 * one per distinct configuration is the whole of what the label has to say, and the
	 * compositor has over a hundred of them per boot */
	if (blend_is_new) {
		NSString *label = [descriptor label];

		if (!B2L_QUIET) rw_print("blend: ... and the first such pipeline's label is %s\n",
		         label != nil ? [label UTF8String] : "(none)");
	}
	/* Both aspect formats, as Metal's descriptor has them, and the library requires
	 * them to name one texture: an application with a combined format sets the same
	 * MTLPixelFormat on both, because there is one attachment behind the two
	 * properties. Passing them through separately rather than folding them here is
	 * what lets the library refuse a descriptor that names two different formats by
	 * name instead of this driver picking one of them. */
	shape.depth_format = (unsigned)[descriptor depthAttachmentPixelFormat];
	shape.stencil_format = (unsigned)[descriptor stencilAttachmentPixelFormat];

	/*
	 * THE VERTEX DESCRIPTOR, which is what the window server asked this driver for and
	 * did not get: one pipeline specification was refused 80 times with "reads vertex
	 * attributes ([[stage_in]]), and this contract carries no vertex attribute layout"
	 * (docs/metal.md 10.44, 10.45), because the layout lives here and nowhere in the AIR.
	 *
	 * Both of Metal's arrays are read whole, index by index, and passed through as
	 * Metal's own numbers -- the library decides what it can honour and refuses the
	 * rest BY NAME, which is the half this driver must not do for it: a format a6xx
	 * cannot fetch and an offset past twelve bits are both things freedreno would take
	 * silently (air_metal.h has the register fields).
	 *
	 * There is no count to read on either side. Apple's arrays answer
	 * -objectAtIndexedSubscript: for every index in range and a descriptor an
	 * application never touched holds MTLVertexFormatInvalid in every attribute, which
	 * is what the library reads as "not configured" -- so the loop is the whole array
	 * and the formats decide. The range is Apple's 31 of each, from the feature tables,
	 * and asking past it would raise.
	 */
	MTLVertexDescriptor *vd = [descriptor vertexDescriptor];

	if (vd != nil) {
		unsigned configured = 0, highest = 0;

		for (unsigned i = 0; i < RWA_MAX_VERTEX_ATTRIBUTES; i++) {
			MTLVertexAttributeDescriptor *a =
			    [[vd attributes] objectAtIndexedSubscript:i];
			unsigned format = a != nil ? (unsigned)[a format] : 0;

			if (format == 0) {
				continue;
			}
			shape.vertex_attribute[i].format = format;
			shape.vertex_attribute[i].offset = (unsigned)[a offset];
			shape.vertex_attribute[i].buffer_index = (unsigned)[a bufferIndex];
			configured++;
			if ((unsigned)[a bufferIndex] > highest) {
				highest = (unsigned)[a bufferIndex];
			}
		}
		for (unsigned k = 0; k < RWA_MAX_VERTEX_BUFFERS; k++) {
			MTLVertexBufferLayoutDescriptor *l =
			    [[vd layouts] objectAtIndexedSubscript:k];

			if (l == nil) {
				continue;
			}
			shape.vertex_layout[k].stride = (unsigned)[l stride];
			shape.vertex_layout[k].step_function = (unsigned)[l stepFunction];
			shape.vertex_layout[k].step_rate = (unsigned)[l stepRate];
		}
		{   /* B1L-0456 (diagnostic): the whole vertex descriptor of WindowServer's first pipelines */
			static int vd_said;
			if (vd_said < 60 && strcmp(getprogname(), "WindowServer") == 0) {
				char l[400];
				size_t o = 0;
				vd_said++;
				for (unsigned i = 0; i < RWA_MAX_VERTEX_ATTRIBUTES && o + 40 < sizeof(l); i++)
					if (shape.vertex_attribute[i].format != 0)
						o += (size_t)snprintf(l + o, sizeof(l) - o, " a%u fmt %u off %u buf %u", i,
						                      shape.vertex_attribute[i].format, shape.vertex_attribute[i].offset,
						                      shape.vertex_attribute[i].buffer_index);
				for (unsigned k = 0; k < RWA_MAX_VERTEX_BUFFERS && o + 40 < sizeof(l); k++)
					if (shape.vertex_layout[k].stride != 0)
						o += (size_t)snprintf(l + o, sizeof(l) - o, " L%u stride %u step %u", k,
						                      shape.vertex_layout[k].stride, shape.vertex_layout[k].step_function);
				l[o] = 0;
				rw_print("B2L VDESC: %s + %s:%s\n", [[[descriptor vertexFunction] name] UTF8String],
				         [[[descriptor fragmentFunction] name] UTF8String], l);
			}
		}
		if (configured > 0) {
			if (!B2L_QUIET) rw_print("this pipeline's vertex descriptor configures %u "
			         "attribute%s, the highest from buffer index %u\n", configured,
			         configured == 1 ? "" : "s", highest);
		}
	}

	char why[512] = { 0 };
	struct rwa_render_info info = { 0 };
	/* B2L (B1L-0234): the AIR of the functions each stage links (MTLLinkedFunctions: functions and
	 * privateFunctions; binaryFunctions are another GPU's machine code and are not looked at), for the library
	 * to link into the stage's module -- RenderBox's custom effects call custom_fn this way. */
	const void *linked_bc[2][8];
	size_t linked_sz[2][8];
	unsigned linked_n[2] = { 0, 0 };
	static const char *const linked_sel[2] = { "vertexLinkedFunctions", "fragmentLinkedFunctions" };

	for (unsigned st = 0; st < 2 && mesa.b2l_set_linked != NULL; st++) {
		SEL sel = sel_getUid(linked_sel[st]);
		id lf = [descriptor respondsToSelector:sel] ? [descriptor performSelector:sel] : nil;
		static const char *const lists[2] = { "functions", "privateFunctions" };

		for (unsigned li = 0; lf != nil && li < 2; li++) {
			SEL ls = sel_getUid(lists[li]);
			id list = [lf respondsToSelector:ls] ? [lf performSelector:ls] : nil;

			for (id f in list) {
				NSData *bc = [f respondsToSelector:sel_getUid("bitcodeData")]
					     ? [f performSelector:sel_getUid("bitcodeData")] : nil;

				if (bc == nil || [bc length] < 4 || linked_n[st] >= 8) {
					continue;
				}
				linked_bc[st][linked_n[st]] = [bc bytes];
				linked_sz[st][linked_n[st]] = [bc length];
				linked_n[st]++;
			}
		}
		mesa.b2l_set_linked(st, linked_bc[st], linked_sz[st], linked_n[st]);
	}
	struct rwa_render *render = mesa.render_create(_mesa,
	    vertex_air != nil ? [vertex_air bytes] : NULL,
	    vertex_air != nil ? [vertex_air length] : 0,
	    vertex != nil ? [[vertex name] UTF8String] : NULL,
	    [fragment_air bytes], [fragment_air length], [[fragment name] UTF8String],
	    &shape, &info, why, sizeof(why));
	if (mesa.b2l_set_linked != NULL) {
		mesa.b2l_set_linked(0, NULL, NULL, 0);
		mesa.b2l_set_linked(1, NULL, NULL, 0);
	}

	if (render == NULL) {
		/* PRINTED as well as returned, and RW_AGAIN because the same specification
		 * is asked for over and over: -fail: puts the sentence in an NSError and
		 * nothing more, and whether anyone ever sees it is then the caller's
		 * business -- CoreAnimation discards this error and retries. A refusal that
		 * reaches no log is a refusal nobody can grep for, which makes the whole
		 * "refused by name" discipline unobservable from a boot: one pipeline
		 * specification was declined 80 times over 42 lives of backboardd before the
		 * vertex layout existed, and that number had to be counted by hand. */
		RW_AGAIN("this render pipeline is refused: %s\n", why);
		return [self fail:error with:[NSString stringWithUTF8String:why]];
	}
	/* and what the library made of it, in GALLIUM's bits: for any mask but All, None,
	 * green|blue and red|alpha these nibbles must DIFFER from the writeMask printed
	 * above, because the two enumerations number their channels in opposite directions.
	 * A log where 0xe went in and 0xe came back is a log saying nothing reversed them. */
	if (shape.color_count > 0) {
		rw_blend_result(info.blend_enabled_mask, info.color_write_masks);
	}
	return [[HakiosMetalRenderPipeline alloc] initWithHakiosDevice:self
								 render:render
								   info:&info
							     descriptor:descriptor];
}

- (id)newRenderPipelineStateWithDescriptor:(id)descriptor
				   options:(NSUInteger)options
				reflection:(id *)reflection
				     error:(NSError **)error
{
	id state = [self newRenderPipelineStateWithDescriptor:descriptor error:error];

	if (reflection != NULL) {   /* B2L: as Metal, only for one of BindingInfo and BufferTypeInfo */
		*reflection = state != nil && (options & 3) != 0 && mesa.module_reflection != NULL ?
		    [[[B2LRenderReflection alloc] initWithVertex:[descriptor vertexFunction]
							fragment:[descriptor fragmentFunction]] autorelease] : nil;
	}
	return state;
}

/*
 * The asynchronous forms, and they are not a convenience: without them Metal's own versions
 * send the pipeline request to the nil compiler, return, and NEVER CALL THE HANDLER -- so an
 * application that builds a pipeline asynchronously waits for ever instead of being told no.
 * Reversing the four entry points is what turned that up (0x181aabc48 and 0x181aabccc both
 * end in a stack block handed to the compiler), and a hang is the one failure mode that
 * cannot be read out of a log.
 *
 * Building synchronously and calling the handler at once is allowed: Metal does not promise
 * the handler runs later, only that it runs.
 */
- (void)newRenderPipelineStateWithDescriptor:(id)descriptor
			   completionHandler:(void (^)(id, NSError *))handler
{
	NSError *error = nil;
	id state = [self newRenderPipelineStateWithDescriptor:descriptor error:&error];

	if (handler != NULL) {
		handler(state, error);
	}
	[state release];
}

- (void)newRenderPipelineStateWithDescriptor:(id)descriptor
				     options:(NSUInteger)options
			   completionHandler:(void (^)(id, id, NSError *))handler
{
	NSError *error = nil;
	id reflection = nil;
	id state = [self newRenderPipelineStateWithDescriptor:descriptor
						     options:options
						  reflection:&reflection
						       error:&error];

	if (handler != NULL) {
		handler(state, reflection, error);
	}
	[state release];
}

/*
 * The mesh forms are the opposite hazard: they are NOT routed through the compiler, they ask
 * the mesh descriptor for a plain render pipeline descriptor and re-enter one of the four
 * forms above on self (0x181aabf60 and its three neighbours). Inherited, they would hand a
 * mesh pipeline to a vertex-and-fragment builder and produce something built wrong instead of
 * a refusal. Mesh shaders are an A14-and-later feature and nothing here implements them.
 */
- (id)newRenderPipelineStateWithMeshDescriptor:(id)descriptor
				       options:(NSUInteger)options
				    reflection:(id *)reflection
					 error:(NSError **)error
{
	(void)descriptor; (void)options;
	if (reflection != NULL) {
		*reflection = nil;
	}
	return [self fail:error with:@"mesh pipelines are not implemented, and the inherited "
				     @"path would have built this one as a vertex pipeline"];
}

- (void)newRenderPipelineStateWithMeshDescriptor:(id)descriptor
					 options:(NSUInteger)options
			       completionHandler:(void (^)(id, id, NSError *))handler
{
	NSError *error = nil;

	(void)[self newRenderPipelineStateWithMeshDescriptor:descriptor options:options
						 reflection:NULL error:&error];
	if (handler != NULL) {
		handler(nil, nil, error);
	}
}

/* A texture is Metal's descriptor handed through to the compiler library in Metal's own
 * terms; a pixel format it cannot translate is refused by name, because a format that is
 * almost right computes a wrong picture instead of failing. */
/*
 * THE SELECTORS THE PROTOCOLS DO NOT LIST, and this is the second time one of them has killed a
 * process. owes.py counts what the protocols require and found nothing missing; these are
 * declared on Apple's counterpart CLASSES -- AGXA11FamilyDevice and IOGPUMetalDevice -- which our
 * device does not descend from, so nothing in the chain answers them and no protocol says so.
 * tools/metal/owesclass.py counts that other list: 343 such selectors, 72 of which something in
 * this image actually sends, and NONE of the 72 behind a -respondsToSelector:. QuartzCore does not
 * ask, it sends. So every one of them is terminate(), not a composite that merely looks wrong --
 * which is what setProtectionOptions: did to the window server and what the first of these just
 * did to mediaserverd.
 *
 * A texture LAYOUT answers bytes-per-row, image stride, size and alignment for a descriptor
 * without allocating anything, so CoreAnimation can size an IOSurface before it has a texture.
 *
 * B2L: nil was the answer until boot 46 said it is not tolerated: ImageIO writes and reads .atx
 * snapshots through this object, and with nil it wrote them without a picture
 * (b2l_texture_layout.h).
 */
- (id)newTextureLayoutWithDescriptor:(MTLTextureDescriptor *)descriptor
			isHeapOrBufferBacked:(BOOL)backed
{
	(void)backed;
	struct b2l_txlay l;

	if (!b2l_txlay_of(descriptor, &l)) {
		RW_AGAIN("B2L LAYOUT: none for %lux%lu format %lu type %lu levels %lu\n", (unsigned long)[descriptor width],
			 (unsigned long)[descriptor height], (unsigned long)[descriptor pixelFormat],
			 (unsigned long)[descriptor textureType], (unsigned long)[descriptor mipmapLevelCount]);
		return nil;
	}
	return [[B2LTextureLayout alloc] initWithLayout:&l device:self];
}

/*
 * A resource group names resources whose cache lines the GPU may drop at the end of a pass -- an
 * AGX cache-management optimisation this port has no control over. nil here is not a guess: the
 * caller tests it (cbz x0 in CA::OGL::MetalContext::mark_cache_drop_hints) and composites without
 * it, and a nil also leaves the counter at zero, which makes -encodeCacheHintTag:... and
 * -encodeCacheHintFinalize:... unreachable. One nil answers three selectors, which is the right
 * shape: refuse where the decision is made rather than at each leaf.
 */
- (id)newResourceGroupFromResources:(const id *)resources count:(NSUInteger)count
{
	(void)resources;
	(void)count;
	return nil;
}

/*
 * Overriding this keeps _MTLDevice's own body from running on our device, and that body is what
 * sends -copyIOSurfaceSharedTextureProperties: and -sparseSurfaceDefaultValue, neither of which
 * we answer. So one override closes three. It agrees with -newSharedTextureHandle below, which
 * answers nil for the same reason: nothing here is shared between processes.
 */
- (id)newSharedTextureWithDescriptor:(MTLTextureDescriptor *)descriptor
{
	(void)descriptor;
	return nil;
}

/*
 * A texture over memory the CALLER allocated, which CoreAnimation's update_texture stores and
 * uses (docs/metal.md 10.48, selector 5 of the class-declared list). It is answered by name
 * rather than left unrecognized, because an unrecognized selector is terminate() and a named nil
 * is a line in the log -- mediaserverd died 43 times on the one above this before it was
 * answered at all.
 *
 * The contract has no import for a bare pointer, only for an IOSurface, and a copy would be wrong
 * where the caller writes to its own pages and expects the texture to change.
 *
 * B2L: memory in our own texture layout with the mark of -finalizeTextureMemory: is a finished
 * picture (CA::Render::CompressedImage), nobody writes to it any more: that one is copied. The
 * caller's memory is not needed after that, so its deallocator runs before this returns.
 */
- (id)newTextureWithBytesNoCopy:(void *)bytes length:(NSUInteger)length
		     descriptor:(MTLTextureDescriptor *)descriptor
		    deallocator:(void (^)(void *, NSUInteger))deallocator
{
	struct b2l_txlay l;
	id<MTLTexture> t = nil;

	if (bytes != NULL && b2l_txlay_of(descriptor, &l) && b2l_txlay_finished(&l, bytes, length)) {
		t = [self newTextureWithDescriptor:descriptor];
		for (unsigned slice = 0; t != nil && slice < l.slices; slice++) {
			for (unsigned i = 0; i < l.levels; i++) {
				[t replaceRegion:MTLRegionMake2D(0, 0, b2l_txlay_dim(l.width, i), b2l_txlay_dim(l.height, i))
				     mipmapLevel:i slice:slice
				       withBytes:(const uint8_t *)bytes + slice * l.slice + l.offset[i]
				     bytesPerRow:l.row[i] bytesPerImage:l.row[i] * l.rows[i]];
			}
		}
	}
	RW_AGAIN("B2L LAYOUT: texture over %lu bytes, %lux%lu format %lu: %s\n", (unsigned long)length,
		 (unsigned long)[descriptor width], (unsigned long)[descriptor height],
		 (unsigned long)[descriptor pixelFormat], t != nil ? "copied" : "refused");
	if (t != nil && deallocator != nil) {
		deallocator(bytes, length);
	}
	return t;
}

/* B2L (B1L-0310): what making and freeing ordinary textures costs, by size in pixels, and how long they live; said
 * every 10 s. Called with the Mesa lock held (B2L_MESA_SCOPE), so plain counters. */
enum { B2L_TXL_AREAS = 4 };
static uint64_t b2l_txl_n[B2L_TXL_AREAS], b2l_txl_ns[B2L_TXL_AREAS], b2l_txl_dn[B2L_TXL_AREAS], b2l_txl_dns[B2L_TXL_AREAS];
static uint64_t b2l_txl_life[B2L_TXL_AREAS][3], b2l_txl_memoryless, b2l_txl_since, b2l_txl_reused;
static uint64_t b2l_txl_evicted, b2l_txl_drained;   /* B1L-0321 */
static uint64_t b2l_txl_discarded;   /* B1L-0329: attachments not written back after their pass */
/* B1L-0325 (diagnostic, white Liquid Glass): what the processor reads back from textures -- getBytes, and copies of a
 * texture into a buffer -- with the last one's size, format and first bytes, said every 10 s with B2L TXL. If
 * CoreAnimation reads the backdrop's luminance back and gets black, the glass takes its light look everywhere. */
static uint64_t b2l_rd_get, b2l_rd_copy;
static unsigned b2l_rd_w, b2l_rd_h, b2l_rd_fmt, b2l_rd_cw, b2l_rd_ch, b2l_rd_cfmt;
static uint8_t b2l_rd_first[16];
static uint64_t b2l_txl_stale_cleared;   /* B2L (B1L-0315): stale reused targets a pass cleared instead of loading */

/* B2L (B1L-0311): memoryless textures kept for reuse. 0310: half of backboardd's textures (~800-1500 per 10 s) are
 * MTLStorageModeMemoryless and most live under 500 ms. On Apple's GPUs they are tile memory and cost nothing; here each
 * was a Gallium resource made (B1L-0185 zeroes a recycled buffer on the CPU) and destroyed under the Mesa lock. Metal
 * gives a memoryless texture no contents to load or keep (its passes clear or don't care), so one freed is handed
 * back as-is to the next of the same shape. Held under the Mesa lock (B2L_MESA_SCOPE), like the counters.
 * shortcut: a linear scan of 32 entries and a byte cap of 96 MB counted as 8 bytes a pixel; fine for this load. */
#define B2L_ML_POOL 128   /* B1L-0321: 32 -> 64; B1L-0330: 128 */
#define B2L_ML_POOL_BYTES (320ull << 20)   /* B1L-0315: render targets too; B1L-0330: 128 -> 320 MB, nine full-screen RGBA16F targets */
#define B2L_ML_POOL_AGE_NS 1000000000ull   /* B1L-0315: 1 s */
static struct { struct rwa_texture_shape shape; struct rwa_texture *t; uint64_t at, bytes; } b2l_ml_pool[B2L_ML_POOL];
static unsigned b2l_ml_n;
static uint64_t b2l_ml_bytes;
/* B1L-0478 (M3): 320 MB is for the window server's full-screen targets. Every other process (iconservicesagent,
 * SpringBoard, chronod, apps) kept up to the same with this pool, counted in its footprint: iconservicesagent was killed
 * at its 384 MB limit in 0477. Those keep 32 MB at most. */
static uint64_t
b2l_ml_cap(void)
{
	static uint64_t cap;
	if (cap == 0) {
		const char *me = getprogname();
		cap = me != NULL && (!strcmp(me, "backboardd") || !strcmp(me, "WindowServer")) ? B2L_ML_POOL_BYTES : (32ull << 20);
	}
	return cap;
}
static uint64_t
b2l_ml_size(const struct rwa_texture_shape *s)
{
	return (uint64_t)s->width * s->height * (s->depth ? s->depth : 1) * (s->array_length ? s->array_length : 1) *
	       (s->sample_count ? s->sample_count : 1) * 8;
}
static void
b2l_ml_drop(unsigned i)
{
	mesa.texture_destroy(b2l_ml_pool[i].t);
	b2l_ml_bytes -= b2l_ml_pool[i].bytes;
	b2l_ml_pool[i] = b2l_ml_pool[--b2l_ml_n];
}
/* Frees what waited too long, then answers a kept texture of this shape, or NULL. */
static struct rwa_texture *
b2l_ml_take(const struct rwa_texture_shape *shape, uint64_t now)
{
	struct rwa_texture *t = NULL;
	for (unsigned i = 0; i < b2l_ml_n;) {
		if (now - b2l_ml_pool[i].at > B2L_ML_POOL_AGE_NS) {
			b2l_ml_drop(i);
			continue;
		}
		if (t == NULL && !memcmp(&b2l_ml_pool[i].shape, shape, sizeof(*shape))) {
			t = b2l_ml_pool[i].t;
			b2l_ml_bytes -= b2l_ml_pool[i].bytes;
			b2l_ml_pool[i] = b2l_ml_pool[--b2l_ml_n];
			continue;
		}
		i++;
	}
	return t;
}
/* Keeps a freed memoryless texture; NO when there is no room (the caller destroys it). */
static BOOL
b2l_ml_give(const struct rwa_texture_shape *shape, struct rwa_texture *t, uint64_t now)
{
	uint64_t bytes = b2l_ml_size(shape);
	if (bytes > b2l_ml_cap())
		return NO;
	/* B1L-0478: what waited too long goes now too, not only when a texture is asked for (an idle process kept all) */
	for (unsigned i = 0; i < b2l_ml_n;) {
		if (now - b2l_ml_pool[i].at > B2L_ML_POOL_AGE_NS) {
			b2l_ml_drop(i);
			continue;
		}
		i++;
	}
	/* B1L-0321: full, the oldest goes instead of this one (0318: 250 of 1439 reused; the slots filled with small
	 * textures and the full-screen targets, freed last, were refused and made again each frame) */
	while (b2l_ml_n == B2L_ML_POOL || b2l_ml_bytes + bytes > b2l_ml_cap()) {
		/* B1L-0330: full by count, the oldest SMALL one goes: a big target made again is a 30 MB allocation that
		 * fragments the kernel's range (0327: 13277 evictions, 32 refusals), a small one is cheap */
		BOOL by_count = b2l_ml_n == B2L_ML_POOL && b2l_ml_bytes + bytes <= b2l_ml_cap();
		unsigned old = b2l_ml_n;
		for (unsigned i = 0; i < b2l_ml_n; i++)
			if ((!by_count || b2l_ml_pool[i].bytes < (8ull << 20)) &&
			    (old == b2l_ml_n || b2l_ml_pool[i].at < b2l_ml_pool[old].at))
				old = i;
		if (old == b2l_ml_n) {   /* none small: the oldest of all */
			old = 0;
			for (unsigned i = 1; i < b2l_ml_n; i++)
				if (b2l_ml_pool[i].at < b2l_ml_pool[old].at)
					old = i;
		}

		b2l_ml_drop(old);
		b2l_txl_evicted++;
	}
	b2l_ml_pool[b2l_ml_n].shape = *shape;
	b2l_ml_pool[b2l_ml_n].t = t;
	b2l_ml_pool[b2l_ml_n].at = now;
	b2l_ml_pool[b2l_ml_n].bytes = bytes;
	b2l_ml_n++;
	b2l_ml_bytes += bytes;
	return YES;
}
/*
 * beyond2lte: memoryless multisample textures of one shape share one piece of memory.
 *
 * On an iPhone such a texture has no memory at all: it lives in the tile buffer for the length of a pass. Here each is a
 * real one, and at four samples a full-screen BGRA8 and a full-screen depth are 67 MB each. The Unity 2025 wallpaper makes
 * a pair for every frame of each of its six looks, all alive at once, and went over the 768 MB one process may have on the
 * GPU: the looks after that had nothing to draw into and stayed black.
 *
 * What it holds means nothing before a pass or after it, and -commit runs a command buffer's passes one after another
 * under the Mesa lock, so two textures of a shape can only meet inside one pass, as two of its attachments. The render
 * encoder gives the second its own memory then (-hakiosUnshare). Held under the Mesa lock, like the pool above.
 */
#define B2L_SHARE_MAX 16
static struct b2l_share { struct rwa_texture_shape shape; struct rwa_device *device; struct rwa_texture *t; unsigned refs; }
	b2l_shares[B2L_SHARE_MAX];

/* The memory for one more texture of this shape, or NULL when nothing of it is there yet. */
static struct rwa_texture *
b2l_share_take(struct rwa_device *device, const struct rwa_texture_shape *shape)
{
	for (unsigned i = 0; i < B2L_SHARE_MAX; i++) {
		if (b2l_shares[i].refs != 0 && b2l_shares[i].device == device &&
		    !memcmp(&b2l_shares[i].shape, shape, sizeof(*shape))) {
			b2l_shares[i].refs++;
			return b2l_shares[i].t;
		}
	}
	return NULL;
}
/* `t` is there for the next of its shape; NO when the table is full, and then it has one owner like any other. */
static BOOL
b2l_share_offer(struct rwa_device *device, const struct rwa_texture_shape *shape, struct rwa_texture *t)
{
	for (unsigned i = 0; i < B2L_SHARE_MAX; i++) {
		if (b2l_shares[i].refs == 0) {
			b2l_shares[i].shape = *shape;
			b2l_shares[i].device = device;
			b2l_shares[i].t = t;
			b2l_shares[i].refs = 1;
			return YES;
		}
	}
	return NO;
}
/* One owner less; YES when it was the last and `t` is the caller's to free. */
static BOOL
b2l_share_leave(struct rwa_texture *t)
{
	for (unsigned i = 0; i < B2L_SHARE_MAX; i++) {
		if (b2l_shares[i].refs != 0 && b2l_shares[i].t == t) {
			return --b2l_shares[i].refs == 0;
		}
	}
	return YES;
}

static unsigned
b2l_txl_area(const struct rwa_texture_shape *s)
{
	uint64_t px = (uint64_t)s->width * s->height * (s->depth ? s->depth : 1) * (s->array_length ? s->array_length : 1);
	return px < 16384 ? 0 : px < 262144 ? 1 : px < 1048576 ? 2 : 3;
}
#define B2L_TXL_A(i) (unsigned long long)b2l_txl_n[i], (unsigned long long)(b2l_txl_ns[i] / 1000000), \
	(unsigned long long)b2l_txl_dn[i], (unsigned long long)(b2l_txl_dns[i] / 1000000)
static id b2l_sumluma_pipe;   /* B2L (B1L-0328, diagnostic): CoreAnimation's average-luma reduction */
/* B2L (B1L-0326, diagnostic): one line straight into the kernel log, past rw_print's 3000-line limit */
static void __attribute__((format(printf, 1, 2)))
b2l_say(const char *fmt, ...)
{
	char line[560];
	va_list ap;
	va_start(ap, fmt);
	int n = vsnprintf(line, sizeof(line), fmt, ap);
	va_end(ap);
	if (n > 0)
		(void)sysctlbyname("kern.hakios.say", NULL, NULL, line, (size_t)(n < (int)sizeof(line) ? n : (int)sizeof(line) - 1));
}

static void
b2l_txl_say(uint64_t now)
{
	if (b2l_txl_since == 0)
		b2l_txl_since = now;
	if (now - b2l_txl_since < 10000000000ull)
		return;
	char line[560];
	int n = snprintf(line, sizeof(line), "B2L TXL: %s 10 s: made/freed (ms) <16K px %llu %llu/%llu %llu | <256K %llu %llu/%llu %llu | "
	                 "<1M %llu %llu/%llu %llu | >=1M %llu %llu/%llu %llu | memoryless %llu, reused %llu, evicted %llu, drained %llu, not written back %llu (stale cleared %llu) | lived <50ms/<500ms/more: "
	                 "small %llu/%llu/%llu, >=1M %llu/%llu/%llu", getprogname(),
	                 B2L_TXL_A(0), B2L_TXL_A(1), B2L_TXL_A(2), B2L_TXL_A(3),
	                 (unsigned long long)b2l_txl_memoryless, (unsigned long long)b2l_txl_reused,
	                 (unsigned long long)b2l_txl_evicted, (unsigned long long)b2l_txl_drained,
	                 (unsigned long long)b2l_txl_discarded,
	                 (unsigned long long)b2l_txl_stale_cleared,
	                 (unsigned long long)(b2l_txl_life[0][0] + b2l_txl_life[1][0] + b2l_txl_life[2][0]),
	                 (unsigned long long)(b2l_txl_life[0][1] + b2l_txl_life[1][1] + b2l_txl_life[2][1]),
	                 (unsigned long long)(b2l_txl_life[0][2] + b2l_txl_life[1][2] + b2l_txl_life[2][2]),
	                 (unsigned long long)b2l_txl_life[3][0], (unsigned long long)b2l_txl_life[3][1],
	                 (unsigned long long)b2l_txl_life[3][2]);
	(void)sysctlbyname("kern.hakios.say", NULL, NULL, line, (size_t)(n < (int)sizeof(line) ? n : (int)sizeof(line) - 1));
	if (b2l_rd_get || b2l_rd_copy) {   /* B1L-0325 */
		const uint8_t *f = b2l_rd_first;
		n = snprintf(line, sizeof(line), "B2L READ: %s 10 s: getBytes %llu (last %ux%u format %u, first bytes "
		             "%02x%02x%02x%02x %02x%02x%02x%02x %02x%02x%02x%02x %02x%02x%02x%02x) | texture->buffer %llu "
		             "(last %ux%u format %u)", getprogname(), (unsigned long long)b2l_rd_get, b2l_rd_w, b2l_rd_h,
		             b2l_rd_fmt, f[0], f[1], f[2], f[3], f[4], f[5], f[6], f[7], f[8], f[9], f[10], f[11], f[12],
		             f[13], f[14], f[15], (unsigned long long)b2l_rd_copy, b2l_rd_cw, b2l_rd_ch, b2l_rd_cfmt);
		(void)sysctlbyname("kern.hakios.say", NULL, NULL, line, (size_t)(n < (int)sizeof(line) ? n : (int)sizeof(line) - 1));
		b2l_rd_get = b2l_rd_copy = 0;
	}
	memset(b2l_txl_n, 0, sizeof(b2l_txl_n)); memset(b2l_txl_ns, 0, sizeof(b2l_txl_ns));
	memset(b2l_txl_dn, 0, sizeof(b2l_txl_dn)); memset(b2l_txl_dns, 0, sizeof(b2l_txl_dns));
	memset(b2l_txl_life, 0, sizeof(b2l_txl_life));
	b2l_txl_memoryless = b2l_txl_reused = b2l_txl_stale_cleared = b2l_txl_evicted = b2l_txl_drained = b2l_txl_discarded = 0;
	b2l_txl_since = now;
}

/* B2L (B1L-0476): a channel order other than RGBA is not applied to an imported surface; say who asks for one, with what, so the next step knows whether glyph masks depend on it. */
static void
b2l_swizzle_note(const char *where, MTLTextureSwizzleChannels sw, NSUInteger format, NSUInteger w, NSUInteger h)
{
	static unsigned said;

	if ((sw.red == MTLTextureSwizzleRed && sw.green == MTLTextureSwizzleGreen && sw.blue == MTLTextureSwizzleBlue &&
	     sw.alpha == MTLTextureSwizzleAlpha) || said >= 24) {
		return;
	}
	said++;
	rw_print("B2L SWIZZLE: %s asks r=%u g=%u b=%u a=%u for format %lu %lux%lu, drawn unswizzled\n", where,
		 sw.red, sw.green, sw.blue, sw.alpha, (unsigned long)format, (unsigned long)w, (unsigned long)h);
}

- (id)newTextureWithDescriptor:(MTLTextureDescriptor *)descriptor
{
	B2L_MESA_SCOPE();   /* B2L (B1L-0259) */
	char why[256] = { 0 };

	const MTLTextureSwizzleChannels b2l_sw = [descriptor swizzle];
	const BOOL b2l_swizzled = b2l_sw.red != MTLTextureSwizzleRed || b2l_sw.green != MTLTextureSwizzleGreen ||
				  b2l_sw.blue != MTLTextureSwizzleBlue || b2l_sw.alpha != MTLTextureSwizzleAlpha;

	if (_mesa == NULL) {
		rw_print("a texture needs the compiler library\n");
		return nil;
	}
	struct rwa_texture_shape shape = {
		.pixel_format = (unsigned)[descriptor pixelFormat],
		.type = (unsigned)[descriptor textureType],
		.width = (unsigned)[descriptor width],
		.height = (unsigned)[descriptor height],
		.depth = (unsigned)[descriptor depth],
		.array_length = (unsigned)[descriptor arrayLength],
		.mip_levels = (unsigned)[descriptor mipmapLevelCount],
		.sample_count = (unsigned)[descriptor sampleCount],
		.usage = (unsigned)[descriptor usage],
	};
	{   /* B2L (B1L-0135): each distinct shape of ordinary texture asked for, once (160 at
	     * most), and a count at the 1st, 2nd, 4th... request. A texture the caller fills by
	     * -replaceRegion: appears here first, so the pair says whether the missing glyphs
	     * and snapshots are uploaded at all, and in what format. */
		static struct { unsigned f, t, w, h, d, a, m, s, u; } seen[160];
		static unsigned nseen, asked;
		unsigned k;

		asked++;
		for (k = 0; k < nseen; k++) {
			if (seen[k].f == shape.pixel_format && seen[k].t == shape.type &&
			    seen[k].w == shape.width && seen[k].h == shape.height &&
			    seen[k].d == shape.depth && seen[k].a == shape.array_length &&
			    seen[k].m == shape.mip_levels && seen[k].s == shape.sample_count &&
			    seen[k].u == shape.usage) {
				break;
			}
		}
		if (k == nseen && nseen < sizeof(seen) / sizeof(seen[0])) {
			seen[nseen].f = shape.pixel_format; seen[nseen].t = shape.type;
			seen[nseen].w = shape.width; seen[nseen].h = shape.height;
			seen[nseen].d = shape.depth; seen[nseen].a = shape.array_length;
			seen[nseen].m = shape.mip_levels; seen[nseen].s = shape.sample_count;
			seen[nseen].u = shape.usage;
			nseen++;
			rw_print("B2L TEX: new %ux%ux%u type %u format %u levels %u slices %u "
				 "samples %u usage %#x\n", shape.width, shape.height, shape.depth,
				 shape.type, shape.pixel_format, shape.mip_levels,
				 shape.array_length, shape.sample_count, shape.usage);
		}
		if ((asked & (asked - 1)) == 0) {
			rw_print("B2L TEX: %u textures asked for so far\n", asked);
		}
	}
	/* B2L (B1L-0139): note any ordinary texture created at icon-snapshot size (240x240),
	 * to see whether anything ever tries to render an icon into a Metal texture. */
	if (shape.width == 240 && shape.height == 240) {
		rw_print("B2L ICON: created 240x240 texture format %u type %u\n",
			 shape.pixel_format, shape.type);
	}
	uint64_t b2l_t0 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);   /* B2L (B1L-0310) */
	BOOL b2l_memoryless = [descriptor storageMode] == 3;   /* MTLStorageModeMemoryless */
	/* B2L (B1L-0315): one-level, one-sample render targets are kept and reused too. Their pixels are another
	 * texture's: the first pass that loads them clears them instead (as B1L-0185's zeroing did, on the GPU) */
	BOOL b2l_target = !b2l_memoryless && (shape.usage & 4 /* MTLTextureUsageRenderTarget */) &&
	                  shape.mip_levels <= 1 && shape.sample_count <= 1;
	/* beyond2lte: see b2l_shares */
	BOOL b2l_shared = b2l_memoryless && shape.sample_count > 1 && shape.mip_levels <= 1 && shape.array_length <= 1;
	struct rwa_texture *texture = b2l_shared ? b2l_share_take(_mesa, &shape) : NULL;
	BOOL b2l_joined = texture != NULL;
	if (texture == NULL && (b2l_memoryless || b2l_target))
		texture = b2l_ml_take(&shape, b2l_t0);   /* B2L (B1L-0311) */
	BOOL b2l_stale = texture != NULL && b2l_target;
	if (texture != NULL)
		b2l_txl_reused++;
	else
		texture = mesa.texture_create(_mesa, &shape, why, sizeof(why));
	/* B2L (B1L-0318): the kernel refused the memory (0317: 464 "no memory" for 16-35 MB targets, after Mesa's own
	 * cache eviction); give back what the pool keeps (up to 128 MB) and try once more */
	if (texture == NULL && b2l_ml_n != 0) {
		static unsigned said;
		if (said++ < 20)
			rw_print("B2L TXL: creation refused, pool of %u textures (%llu MB) given back\n", b2l_ml_n,
			    (unsigned long long)(b2l_ml_bytes >> 20));
		while (b2l_ml_n != 0)
			b2l_ml_drop(b2l_ml_n - 1);
		b2l_txl_drained++;
		texture = mesa.texture_create(_mesa, &shape, why, sizeof(why));
	}
	{
		uint64_t b2l_t1 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
		unsigned a = b2l_txl_area(&shape);
		b2l_txl_n[a]++;
		b2l_txl_ns[a] += b2l_t1 - b2l_t0;
		if (b2l_memoryless)
			b2l_txl_memoryless++;
		b2l_txl_say(b2l_t1);
	}

	if (texture == NULL) {
		rw_print("%s\n", why);
		return nil;
	}
	if (b2l_shared && !b2l_joined)
		b2l_shared = b2l_share_offer(_mesa, &shape, texture);
	HakiosMetalTexture *b2l_tex = [[HakiosMetalTexture alloc] initWithHakiosDevice:self
								       texture:texture
									 shape:&shape];
	if (b2l_swizzled)
		[b2l_tex hakiosSetSwizzle:b2l_sw];   /* beyond2lte; and it is not handed on to another texture */
	else if (b2l_memoryless || b2l_target)
		[b2l_tex hakiosSetPoolable];   /* B2L (B1L-0311, 0315) */
	if (b2l_memoryless)
		[b2l_tex hakiosSetMemoryless];   /* B2L (B1L-0329) */
	if (b2l_shared)
		[b2l_tex hakiosSetShared];   /* beyond2lte */
	if (b2l_stale)
		[b2l_tex hakiosSetStale];   /* B2L (B1L-0315) */
	return b2l_tex;
}

/* The sampler's own base class exists and owes its protocol nothing, so this is the cheapest
 * object in the driver: the state goes to the compiler library, which maps it the same way it
 * maps a shader's own `constexpr sampler` word -- one vocabulary, so the two can be checked
 * against each other (docs/air.md 3.3). */
- (id)newSamplerStateWithDescriptor:(MTLSamplerDescriptor *)descriptor
{
	B2L_MESA_SCOPE();   /* B2L (B1L-0259) */
	char why[256] = { 0 };

	if (_mesa == NULL) {
		rw_print("a sampler needs the compiler library\n");
		return nil;
	}
	struct rwa_sampler_state state = {
		.address = { (unsigned)[descriptor sAddressMode],
			     (unsigned)[descriptor tAddressMode],
			     (unsigned)[descriptor rAddressMode] },
		.min_filter = (unsigned)[descriptor minFilter],
		.mag_filter = (unsigned)[descriptor magFilter],
		.mip_filter = (unsigned)[descriptor mipFilter],
		.compare_function = (unsigned)[descriptor compareFunction],
		.max_anisotropy = (unsigned)[descriptor maxAnisotropy],
		.normalized_coordinates = [descriptor normalizedCoordinates] ? 1 : 0,
		.lod_min = [descriptor lodMinClamp],
		.lod_max = [descriptor lodMaxClamp],
	};
	/* B2L (B1L-0466): macOS 27's Dock and iconservicesagent ask for min/mag filter 2 (a filter past nearest/linear,
	 * bicubic), which the compiler library refused: RenderBox then aborted ("unable to allocate sampler state"), and
	 * the Dock never came up. Linear is the nearest picture the Mali gives. */
	if (state.min_filter > MTLSamplerMinMagFilterLinear || state.mag_filter > MTLSamplerMinMagFilterLinear) {
		RW_ONCE("B2L SAMPLER: min/mag filter %u/%u drawn as linear (B1L-0466)\n", state.min_filter, state.mag_filter);
		state.min_filter = state.min_filter > MTLSamplerMinMagFilterLinear ? MTLSamplerMinMagFilterLinear : state.min_filter;
		state.mag_filter = state.mag_filter > MTLSamplerMinMagFilterLinear ? MTLSamplerMinMagFilterLinear : state.mag_filter;
	}
	struct rwa_sampler *sampler = mesa.sampler_create(_mesa, &state, why, sizeof(why));

	if (sampler == NULL) {
		rw_print("%s\n", why);
		return nil;
	}
	return [[HakiosMetalSampler alloc] initWithHakiosDevice:self
							 sampler:sampler
						      descriptor:descriptor];
}

/*
 * The depth/stencil state, which _MTLDevice does not implement at all: unlike -compiler,
 * whose body is `mov x0, #0; ret`, this selector is simply absent from the base class's
 * method list, so the whole of it is a driver's. (Apple's own is AGXA11FamilyDepthStencilState
 * over the same _MTLDepthStencilState this one inherits.)
 *
 * MTLDepthStencilDescriptor is read here, in Metal's words, and translated by the compiler
 * library -- which is where the two enumerations that do NOT line up are turned over:
 * MTLStencilOperationInvert is 5 and Gallium's INVERT is 7, so a cast would turn "invert the
 * stencil" into "increment it and wrap", and that is a different picture rather than a
 * failure. This side only reads properties and names them.
 */
- (id)newDepthStencilStateWithDescriptor:(MTLDepthStencilDescriptor *)descriptor
{
	B2L_MESA_SCOPE();   /* B2L (B1L-0259) */
	char why[256] = { 0 };

	if (descriptor == nil) {
		rw_print("a depth/stencil state needs a descriptor\n");
		return nil;
	}
	if (_mesa == NULL) {
		rw_print("a depth/stencil state needs the compiler library\n");
		return nil;
	}
	if (mesa.depth_stencil_create == NULL) {
		rw_print("this compiler library has no depth/stencil state, so it "
		         "is older than this driver and cannot test depth\n");
		return nil;
	}

	/* frontFaceStencil and backFaceStencil are null_resettable: the setter takes nil
	 * and the getter hands back Metal's default descriptor, so both are read without a
	 * nil check -- and when one is nil anyway, the zeroed face left behind is compare
	 * Always with every operation Keep, which is that same default. */
	MTLStencilDescriptor *faces[2] = { [descriptor frontFaceStencil],
					   [descriptor backFaceStencil] };
	struct rwa_depth_stencil_state state = {
		.depth_compare_function = (unsigned)[descriptor depthCompareFunction],
		.depth_write_enabled = [descriptor isDepthWriteEnabled] ? 1 : 0,
	};
	struct rwa_stencil_face *out[2] = { &state.front, &state.back };

	for (unsigned i = 0; i < 2; i++) {
		if (faces[i] == nil) {
			*out[i] = (struct rwa_stencil_face){
				.compare_function = MTLCompareFunctionAlways,
				.read_mask = 0xffffffff, .write_mask = 0xffffffff,
			};
			continue;
		}
		*out[i] = (struct rwa_stencil_face){
			.compare_function = (unsigned)[faces[i] stencilCompareFunction],
			.stencil_fail_operation = (unsigned)[faces[i] stencilFailureOperation],
			.depth_fail_operation = (unsigned)[faces[i] depthFailureOperation],
			.depth_stencil_pass_operation =
			    (unsigned)[faces[i] depthStencilPassOperation],
			.read_mask = (unsigned)[faces[i] readMask],
			.write_mask = (unsigned)[faces[i] writeMask],
		};
	}

	struct rwa_depth_stencil *made = mesa.depth_stencil_create(_mesa, &state, why,
								   sizeof(why));

	if (made == NULL) {
		rw_print("%s\n", why);
		return nil;
	}
	return [[HakiosMetalDepthStencilState alloc] initWithHakiosDevice:self
								     state:made
								descriptor:descriptor];
}

/* _MTLDevice's own newCommandQueue and newCommandQueueWithMaxCommandBufferCount: are real
 * and both end here, where its body is `mov x0, #0; ret` (0x181aac688) -- a refusal that
 * announces itself as nothing at all. */
/*
 * -[MTLDevice newArgumentEncoderWithArguments:], the path an application takes when it
 * describes the set itself instead of taking it from a shader.
 *
 * Everything this encoder needs is in the descriptors -- how many members, which kind
 * each is, and therefore the length and the alignment -- and that is the whole of the
 * layout, because the records are keyed by Metal's `[[id(n)]]` and the FLAT index each
 * member is bound at comes from the pipeline's own shader at the draw. So an encoder made
 * this way records exactly as one made from a module does.
 *
 * Three shapes are refused BY NAME rather than encoded into something, each because the
 * frontend refuses the matching shader when it translates it (docs/air.md 8.2.1), so a
 * record of ours could never be asked for:
 *
 *   - a member that is not a pointer, a texture or a sampler: a VALUE inside the set,
 *     which this frontend binds nothing for;
 *   - an array of descriptors (arrayLength above 1), which no module in reach declares
 *     and which a shader could index at run time;
 *   - indices with a gap in them. Metal's own encodedLength is over the highest index, so
 *     a set declaring [[id(0)]] and [[id(5)]] is 48 bytes and not 16 -- and this library
 *     answers 8 bytes per member. Saying so is better than handing back a length the
 *     application would allocate too little memory from.
 */
- (id)newArgumentEncoderWithArguments:(NSArray *)arguments
{
	struct rwa_argbuf_layout layout = { 0 };
	NSUInteger count = [arguments count];

	if (mesa.argbuf_encode_buffer == NULL || mesa.module_argbufs == NULL) {
		rw_print("this compiler library has no argument buffers in it, so "
		         "an encoder would record what no draw could read\n");
		return nil;
	}
	if (count == 0 || count > RWA_MAX_ARGBUF_MEMBERS) {
		rw_print("an argument encoder of %lu members: this driver records "
		         "1 to %u\n", (unsigned long)count, RWA_MAX_ARGBUF_MEMBERS);
		return nil;
	}
	layout.metal_index = ~0u;      /* the application binds it where it likes */
	layout.alignment = 8;
	layout.member_count = (unsigned)count;
	layout.encoded_length = 8 * (unsigned)count;

	uint64_t seen = 0;
	for (NSUInteger i = 0; i < count; i++) {
		MTLArgumentDescriptor *d = [arguments objectAtIndex:i];
		NSUInteger index = [d index];
		NSUInteger type = [d dataType];
		NSUInteger array = [d arrayLength];
		unsigned kind;

		switch (type) {
		case MTLDataTypePointer: kind = RWA_ARGBUF_BUFFER; break;
		case MTLDataTypeTexture: kind = RWA_ARGBUF_TEXTURE; break;
		case MTLDataTypeSampler: kind = RWA_ARGBUF_SAMPLER; break;
		default:
			rw_print("member %lu of this argument encoder is "
			         "MTLDataType %lu, and this port binds a buffer, a texture or a "
			         "sampler member: a value inside a set is refused when the "
			         "shader is translated\n", (unsigned long)index,
			         (unsigned long)type);
			return nil;
		}
		if (array > 1) {
			rw_print("member %lu of this argument encoder is an array "
			         "of %lu descriptors, and this port's frontend refuses a member "
			         "spanning more than one descriptor index\n",
			         (unsigned long)index, (unsigned long)array);
			return nil;
		}
		if (index >= count || (seen & (1ull << index)) != 0) {
			rw_print("this argument encoder has %lu members and one of "
			         "them is index %lu: Metal's encodedLength is over the highest "
			         "index, so this driver will not answer a length for indices "
			         "with a gap or a repeat in them\n", (unsigned long)count,
			         (unsigned long)index);
			return nil;
		}
		seen |= 1ull << index;
		layout.members[i].id = (unsigned)index;
		layout.members[i].kind = kind;
		layout.members[i].offset = 8 * (unsigned)index;
		/* The flat index is the SHADER's to allocate, and there is no shader here:
		 * the draw takes it from the pipeline's own resource list, where the member
		 * is named by (set, id) exactly as the application named it. */
		layout.members[i].index = ~0u;
	}
	return [[HakiosMetalArgumentEncoder alloc] initWithHakiosDevice:self layout:&layout
							      fromModule:NO];
}

/* The iOS 16 form, which takes a reflection object (MTLBufferBinding) instead of
 * descriptors. B2L: ours knows the function it was read from, so this is that function's
 * encoder for that index. One that is not ours says nothing this driver can read. */
- (id)newArgumentEncoderWithBufferBinding:(id)binding
{
	if (![binding isKindOfClass:[B2LBufferBinding class]]) {
		rw_print("-newArgumentEncoderWithBufferBinding: with a %s, which is not a binding of "
			 "this driver's\n", binding != nil ? class_getName(object_getClass(binding)) : "nil");
		return nil;
	}
	return [self hakiosArgumentEncoderForFunction:((B2LBufferBinding *)binding)->_of->_function
					  bufferIndex:[binding index]];
}

/*
 * And the function path, which the method installed into Metal's own _MTLFunction
 * forwards here.
 * The layout is read out of the function's bitcode -- the one thing this port has that
 * Metal's reflection has not -- so the numbers are the module's own.
 */
- (id)hakiosArgumentEncoderForFunction:(id)function bufferIndex:(NSUInteger)index
{
	B2L_MESA_SCOPE();   /* B2L (B1L-0259) */
	static SEL bitcode;

	if (bitcode == NULL) {
		bitcode = sel_getUid("bitcodeData");
	}
	if (_mesa == NULL || mesa.module_argbufs == NULL) {
		rw_print("no compiler library, so the argument buffer layout of "
		         "this function cannot be read\n");
		return nil;
	}
	if (function == nil || ![function respondsToSelector:bitcode]) {
		rw_print("this function does not answer bitcodeData, so its "
		         "argument buffers cannot be read\n");
		return nil;
	}
	NSData *air = ((NSData *(*)(id, SEL))objc_msgSend)(function, bitcode);

	if (air == nil || [air length] == 0) {
		rw_print("this function has no bitcode\n");
		return nil;
	}

	char why[512] = { 0 };
	struct rwa_argbuf_layout sets[8];
	unsigned count = 0;

	if (mesa.module_argbufs(_mesa, [air bytes], [air length],
				[[function name] UTF8String], sets,
				(unsigned)(sizeof(sets) / sizeof(sets[0])), &count, why,
				sizeof(why)) != 0) {
		/* the frontend's own sentence, passed through: it names what it refused */
		rw_print("%s\n", why);
		return nil;
	}
	for (unsigned i = 0; i < count; i++) {
		if (sets[i].metal_index != (unsigned)index) {
			continue;
		}
		return [[HakiosMetalArgumentEncoder alloc] initWithHakiosDevice:self
									  layout:&sets[i]
								      fromModule:YES];
	}
	/* Metal's own words for this, and its own reason: there is no argument buffer at
	 * that index. Ours says which indices there ARE, because an application that asked
	 * for the wrong one has no other way to find out. */
	char which[96] = "";

	for (unsigned i = 0; i < count; i++) {
		char one[16];

		snprintf(one, sizeof(one), "%s%u", i ? ", " : " at ", sets[i].metal_index);
		strlcat(which, one, sizeof(which));
	}
	rw_print("bufferIndex %lu does not identify an argument buffer: this function "
	         "declares %u%s\n", (unsigned long)index, count, which);
	return nil;
}

- (id)newCommandQueueWithDescriptor:(id)descriptor
{
	/* Apple's own -newCommandQueue and -newCommandQueueWithMaxCommandBufferCount: build a
	 * descriptor and end here, so one usually arrives; when this is called directly with
	 * nil, one is made, because the base class validates it and refuses nil. */
	id use = descriptor != nil ? [[descriptor retain] autorelease] :
	    [[[MTLCommandQueueDescriptor alloc] init] autorelease];

	return [[HakiosMetalCommandQueue alloc] initWithHakiosDevice:self descriptor:use];
}

/*
 * Where subsystem (1) is finally asked to do its work.
 *
 * Both pipeline entry points of _MTLDevice route through -[_MTLDevice compiler], which is
 * `mov x0, #0; ret`, so a driver that leaves them alone gets nil and no error -- which is
 * exactly what this device did before this method existed. Overriding them, as AGX does, is
 * what keeps us out of Apple's compiler: the AIR comes from the function object and goes to
 * our own front end.
 *
 * The cost of that road, named in docs/metal.md 10.7: with -compiler still nil,
 * -[MTLFunction reflectionWithOptions:] returns nil, because it goes through the compiler
 * inside Metal's own classes where we cannot reach. B2L: a pipeline's reflection is ours
 * (B2LReflected). -newFunctionWithName:constantValues: works: iOS 26 asks the compiler
 * SERVICE for it, and the values come folded into the function's bitcode.
 */
- (id)newComputePipelineStateWithDescriptor:(id)descriptor
				    options:(NSUInteger)options
				 reflection:(id *)reflection
				      error:(NSError **)error
{
	id state = [self pipelineForFunction:[descriptor computeFunction] descriptor:descriptor
				       error:error];

	if (reflection != NULL) {   /* B2L: as for a render pipeline */
		*reflection = state != nil && (options & 3) != 0 && mesa.module_reflection != NULL ?
		    [[[B2LComputeReflection alloc] initWithKernel:[descriptor computeFunction]] autorelease] : nil;
	}
	return state;
}

- (id)newComputePipelineStateWithDescriptor:(id)descriptor error:(NSError **)error
{
	return [self pipelineForFunction:[descriptor computeFunction] descriptor:descriptor
				  error:error];
}

/* _MTLDevice's own version of this builds an MTLComputePipelineDescriptorInternal and
 * re-sends to self, so overriding it is not strictly needed -- but a descriptor is what the
 * pipeline state's base class demands, and making one here keeps the three entry points
 * reaching the same code with the same arguments. */
/* The same hole on the compute side, and the same reason. */
- (void)newComputePipelineStateWithFunction:(id)function
			  completionHandler:(void (^)(id, NSError *))handler
{
	NSError *error = nil;
	id state = [self newComputePipelineStateWithFunction:function error:&error];

	if (handler != NULL) {
		handler(state, error);
	}
	[state release];
}

- (void)newComputePipelineStateWithDescriptor:(id)descriptor
				      options:(NSUInteger)options
			    completionHandler:(void (^)(id, id, NSError *))handler
{
	NSError *error = nil;
	id reflection = nil;
	id state = [self newComputePipelineStateWithDescriptor:descriptor
						      options:options
						   reflection:&reflection
							error:&error];

	if (handler != NULL) {
		handler(state, reflection, error);
	}
	[state release];
}

- (id)newComputePipelineStateWithFunction:(id)function error:(NSError **)error
{
	Class internal = objc_getClass("MTLComputePipelineDescriptorInternal");
	id descriptor = internal != Nil ? [[internal alloc] init] :
	    (id)[[MTLComputePipelineDescriptor alloc] init];

	if (descriptor == nil) {
		return [self fail:error with:@"no pipeline descriptor class to build one from"];
	}
	[descriptor setComputeFunction:function];
	id state = [self pipelineForFunction:function descriptor:descriptor error:error];

	[descriptor release];
	return state;
}

/* One place where a function becomes a pipeline, so that the three entry points above
 * cannot drift apart. */
- (id)pipelineForFunction:(id)function descriptor:(id)descriptor error:(NSError **)error
{
	B2L_MESA_SCOPE();   /* B2L (B1L-0259) */
	static SEL bitcode;

	if (bitcode == NULL) {
		bitcode = sel_getUid("bitcodeData");
	}
	if (function == nil) {
		return [self fail:error with:@"the descriptor has no compute function"];
	}
	{   /* B2L (B1L-0327, diagnostic): which compute kernels CoreAnimation asks for (Liquid Glass luma?) */
		static int said;
		if (said == 0 && [self respondsToSelector:@selector(supportsFamily:)]) {   /* B2L (B1L-0328): what profile 4 claims */
			char fam[96];
			size_t o = 0;
			for (NSInteger f = 1001; f <= 1009; f++)
				o += (size_t)snprintf(fam + o, sizeof(fam) - o, " Apple%ld=%d", (long)(f - 1000),
				                      ((BOOL (*)(id, SEL, NSInteger))objc_msgSend)(self, @selector(supportsFamily:), f) ? 1 : 0);
			b2l_say("B2L FAMILY: %s profile %lu:%s", getprogname(), (unsigned long)[self featureProfile], fam);
		}
		if (said < 40) {
			said++;
			b2l_say("B2L KERNEL: %s asks for compute %s", getprogname(),
			        [function respondsToSelector:@selector(name)] ? [[function name] UTF8String] : "?");
		}
	}
	if (_mesa == NULL) {
		return [self fail:error with:@"there is no GPU compiler here: either the GPU "
					     @"was not started (gpu=1 for the Adreno, mali=9 for "
					     @"the Mali) or libhakiosair.dylib "
					     @"is missing"];
	}
	if (![function respondsToSelector:bitcode]) {
		return [self fail:error with:@"this function does not answer bitcodeData, so its "
					     @"AIR cannot be read"];
	}
	NSData *air = ((NSData *(*)(id, SEL))objc_msgSend)(function, bitcode);

	if (air == nil || [air length] == 0) {
		return [self fail:error with:@"the function has no bitcode"];
	}

	char why[512] = { 0 };
	struct rwa_compute_info info = { 0 };
	struct rwa_compute *compute = mesa.compute_create(_mesa, [air bytes], [air length],
							  [[function name] UTF8String], &info,
							  why, sizeof(why));
	if (compute == NULL) {
		/* The front end's own sentence, passed through rather than replaced: it says
		 * which construct it refused, and an application can act on that. */
		return [self fail:error with:[NSString stringWithUTF8String:why]];
	}
	id b2l_cp = [[HakiosMetalComputePipeline alloc] initWithHakiosDevice:self
								 compute:compute
								    info:&info
							      descriptor:descriptor];
	if (b2l_cp != nil && [function respondsToSelector:@selector(name)] &&
	    strcmp([[function name] UTF8String], "compute_sum_luma") == 0)
		b2l_sumluma_pipe = b2l_cp;   /* B2L (B1L-0328, diagnostic) */
	return b2l_cp;
}

- (id)fail:(NSError **)error with:(NSString *)reason
{
	if (error != NULL) {
		*error = [NSError errorWithDomain:@"HakiosMetal" code:1
					 userInfo:@{ NSLocalizedDescriptionKey: reason }];
	}
	return nil;
}

/*
 * The rest of what MTLDevice and MTLDeviceSPI require.
 *
 * Measured on the phone: 44 of the methods those two protocols require are answered by
 * nothing in the _MTLDevice chain (docs/metal.md 10.8). Until they are answered, any
 * application that asks one gets "unrecognized selector" and dies -- and that matters more
 * than it looks, because the gates inside Metal are assertions, so a process that asks a
 * question this device cannot answer does not degrade, it aborts, and launchd restarts it.
 *
 * So each of these answers, and each answers HONESTLY: a capability we have not got is
 * declined rather than claimed, a quantity we do not track says so in its comment rather
 * than inventing a number that something would then rely on. Where a number is a placeholder
 * it is marked as one; where the right authority is the compiler library rather than this
 * file, that is written down, because the next person to touch it will want to know.
 */

- (uint64_t)registryID
{
	/* Not invented: the registry's own identifier for the service Metal handed us. */
	uint64_t id = 0;

	if (_acceleratorService != IO_OBJECT_NULL &&
	    IORegistryEntryGetRegistryEntryID(_acceleratorService, &id) == KERN_SUCCESS) {
		return id;
	}
	return 0;
}

/* The a635 runs up to 1024 threads in a threadgroup, which is also what every pipeline the
 * compiler library has compiled reports back (10.15). The per-dimension limits are Metal's
 * usual shape for that; the authority should become the library itself once the contract has
 * a call for it. */
- (MTLSize)maxThreadsPerThreadgroup { return MTLSizeMake(1024, 1024, 64); }

/* The number _MTLDevice's own limits table was filled with for this feature profile. Also a
 * placeholder in the same sense: the hardware's figure belongs to Mesa, not here. */
- (NSUInteger)maxThreadgroupMemoryLength { return 16384; }

- (BOOL)hasUnifiedMemory { return YES; }   /* one memory on this SoC, shared with the CPU */
#if TARGET_OS_OSX
/* B1L-0433: macOS-only device questions. CMPhoto (Language Chooser's HEIC decode) asked -location while holding its codec
 * session pool mutex; the exception was caught above it, the mutex stayed locked and the next decode waited forever. */
- (MTLDeviceLocation)location   { return MTLDeviceLocationBuiltIn; }
- (NSUInteger)locationNumber    { return 0; }
- (uint64_t)maxTransferRate     { return 0; }
- (uint64_t)peerGroupID         { return 0; }
- (uint32_t)peerIndex           { return 0; }
- (uint32_t)peerCount           { return 0; }
#endif

/* Nothing here tracks allocation yet, and two of these are read by applications deciding how
 * much to allocate, so they answer a figure that is plausible for this phone rather than 0,
 * which would read as "allocate nothing". That they are not measured is the point of this
 * comment. */
- (uint64_t)recommendedMaxWorkingSetSize { return 512ULL << 20; }
- (uint64_t)currentAllocatedSize         { return 0; }
- (uint64_t)sharedMemorySize             { return 512ULL << 20; }
- (uint64_t)dedicatedMemorySize          { return 0; }   /* none: the memory is shared */
- (uint64_t)maxBufferLengthInternal      { return 256ULL << 20; }

- (BOOL)isLowPower      { return NO; }
- (BOOL)isHeadless      { return NO; }
- (BOOL)isRemovable     { return NO; }
- (BOOL)supportPriorityBand { return NO; }

/* Declined rather than claimed: no sparse textures, and a yes here would be acted on.
 *
 * Depth24Unorm_Stencil8 stays NO now that there IS a depth path, and it is not a leftover:
 * Metal's own header marks that format API_UNAVAILABLE(ios), the compiler library refuses it
 * by name for the same reason, and iOS depth is Depth16Unorm, Depth32Float or
 * Depth32Float_Stencil8 -- which this device does answer for. A yes here would offer a
 * format no texture could be made of. */
- (BOOL)isDepth24Stencil8PixelFormatSupported { return NO; }

/* beyond2lte: yes to QuartzCore alone. -[CAMetalLayer setPixelFormat:] raises for 552-555 when this is no, and the
 * Astronomy wallpaper sets one without asking. The formats are served as BGRA8 (air_metal.c), so anybody who asks
 * in order to choose between formats is better off with the no. The window server also asks, but only once it has
 * picked format 550, which this family never gives it. */
- (BOOL)supportsExtendedXR10Formats
{
	Dl_info info;

	return dladdr(__builtin_return_address(0), &info) != 0 && info.dli_fname != NULL &&
	       strstr(info.dli_fname, "/QuartzCore") != NULL;
}

/*
 * One sample, STILL -- and this one needs its reason written down, because it is now the
 * narrower statement of the two this driver could make.
 *
 * The compiler library does make multisample textures since docs/metal.md 10.34: the
 * Adreno gives 2 and 4 samples, a render pass of that count fills one, and a shader reads
 * one with read(coord, sample). So "count == 1" is no longer what this device CAN do with
 * a multisample texture.
 *
 * It is what this device can do with one for an APPLICATION, and that is what the
 * selector asks. An application that is told four samples makes a four-sample attachment
 * and then asks for its result in a one-sample texture -- MTLStoreActionMultisampleResolve,
 * or MTLRenderPassColorAttachmentDescriptor.resolveTexture -- and this driver has neither:
 * the contract stores what it has and resolves nothing. AppleMetalGLRenderer is exactly
 * such an application (its own six multisample fragment shaders are the ones 10.34 is
 * about), and a GL context given an MSAA config it cannot resolve is worse off than one
 * given none. So the yes waits for the resolve, and the measurement of the texture does
 * not wait for the yes: a test binds one without asking.
 *
 * Note also that -supportsTextureSampleCount: is not a second answer to keep in step. It
 * is one instruction in _MTLDevice (0x181a17890) that tail-calls -supportsSampleCount:,
 * which _MTLDevice itself does not implement at all -- so this method is the whole of
 * both, and without it that forward would die on an unrecognized selector naming OUR
 * class (docs/metal.md 10.1's trap).
 */
- (BOOL)supportsSampleCount:(NSUInteger)count { return count == 1; }
- (MTLSize)sparseTileSizeWithTextureType:(NSUInteger)type
			     pixelFormat:(NSUInteger)format
			     sampleCount:(NSUInteger)samples
{
	(void)type; (void)format; (void)samples;
	return MTLSizeMake(0, 0, 0);
}
- (MTLSize)sparseTileSizeWithTextureType:(NSUInteger)type
			     pixelFormat:(NSUInteger)format
			     sampleCount:(NSUInteger)samples
			  sparsePageSize:(NSInteger)page
{
	(void)page;
	return [self sparseTileSizeWithTextureType:type pixelFormat:format sampleCount:samples];
}

/* These are bitfields of floating-point behaviours a device claims. Claiming none is the
 * honest answer while nothing has verified any of them on this hardware -- and docs/air.md
 * is precisely the document that would have to grow the evidence first. */
- (uint64_t)singleFPConfig { return 0; }
- (uint64_t)halfFPConfig   { return 0; }
- (uint64_t)doubleFPConfig { return 0; }

- (NSUInteger)minimumTextureBufferAlignmentForPixelFormat:(NSUInteger)format
{
	(void)format;
	return 16;   /* a placeholder: the real figure is per format and belongs to Mesa */
}

/* B2L (B1L-0256): heaps, see HakiosMetalHeap. Sizes are whole 4 KiB pages: an estimate of what Mesa allocates
 * (texel size x every mip level, slice and sample), used only to keep a heap's promise count. */
- (id)newHeapWithDescriptor:(MTLHeapDescriptor *)descriptor
{
	if (descriptor == nil || descriptor.size == 0 || descriptor.type != MTLHeapTypeAutomatic) {
		RW_ONCE("hakiosmetal: a heap that is not automatic (or of size 0) was asked for; refused (nil)\n");
		return nil;
	}
	return [[HakiosMetalHeap alloc] initWithDevice:self descriptor:descriptor];
}
- (MTLSizeAndAlign)heapBufferSizeAndAlignWithLength:(NSUInteger)length options:(NSUInteger)options
{
	(void)options;
	return (MTLSizeAndAlign){ (length + 4095) & ~(NSUInteger)4095, 4096 };
}
- (MTLSizeAndAlign)heapTextureSizeAndAlignWithDescriptor:(MTLTextureDescriptor *)d
{
	if (d == nil) {
		return (MTLSizeAndAlign){ 0, 0 };
	}
	NSUInteger w = d.width ?: 1, h = d.height ?: 1, z = d.depth ?: 1, bytes = 0;
	NSUInteger levels = d.mipmapLevelCount ?: 1, layers = (d.arrayLength ?: 1) * (d.sampleCount ?: 1);
	if (d.textureType == MTLTextureTypeCube || d.textureType == MTLTextureTypeCubeArray) {
		layers *= 6;
	}
	for (NSUInteger l = 0; l < levels; l++) {
		bytes += w * h * z;
		w = w > 1 ? w / 2 : 1; h = h > 1 ? h / 2 : 1; z = z > 1 ? z / 2 : 1;
	}
	bytes *= layers * b2l_heap_texel_bytes(d.pixelFormat);
	return (MTLSizeAndAlign){ (bytes + 4095) & ~(NSUInteger)4095, 4096 };
}

/* Everything else the two protocols require and this driver has not built. Each returns the
 * API's own failure value, so a caller finds out by the rule Metal already has, rather than
 * by a selector that does not exist. */
- (id)newFence                                      { return nil; }
/*
 * The one method -[CAMetalLayer nextDrawable] asks of a device (docs/metal.md 10.46):
 * allocate_drawable_texture builds an ordinary MTLTextureDescriptor, sets its private
 * rotation/isDrawable/framebufferOnly/usage and sends this. The surface, its geometry and
 * every refusal live in src/hakiosdrawable.m, because they answer CoreAnimation rather than
 * Metal; what is left here is the object, which has to be of this class.
 *
 * The refusal is printed rather than returned silently, and that is not a style choice:
 * CoreAnimation does not test what it gets back, so a bare nil becomes a CAMetalDrawable
 * whose -texture is nil, and the application finds out later and somewhere else.
 */
- (id)newTextureWithDescriptor:(MTLTextureDescriptor *)d iosurface:(void *)s plane:(NSUInteger)p
{
	b2l_swizzle_note("IOSurface texture", [d swizzle], [d pixelFormat], [d width], [d height]);
	/* B2L (B1L-0135): how many imports this boot asked for and how many ended in nil --
	 * the count is what says whether a missing image ever reached this path at all, which
	 * the distinct-shape B2L IMPORT lines cannot say on their own. */
	static unsigned asks, refusals;
	char why[512] = { 0 };
	struct rwd_surface took;
	struct rwa_texture_shape shape;   /* this file's own declaration; rwd_texture_shape is the
					   * same layout under the other file's name, and the cast
					   * below is the one place the two meet */
	struct rwa_texture *texture;

	asks++;
	if ((asks & (asks - 1)) == 0) {
		rw_print("B2L IMPORT: %u asked, %u refused so far\n", asks, refusals);
	}
	if (_mesa == NULL) {
		rw_print("a drawable's texture needs the compiler library\n");
		return nil;
	}
	memset(&shape, 0, sizeof(shape));
	shape.pixel_format = (unsigned)[d pixelFormat];
	shape.type = (unsigned)[d textureType];
	shape.width = (unsigned)[d width];
	shape.height = (unsigned)[d height];
	shape.depth = (unsigned)[d depth];
	shape.array_length = (unsigned)[d arrayLength];
	shape.mip_levels = (unsigned)[d mipmapLevelCount];
	shape.sample_count = (unsigned)[d sampleCount];
	shape.usage = (unsigned)[d usage];
	/* B2L (B1L-0073): a texture over an IOSurface is a render target. CoreAnimation's drawable descriptor came with
	 * a usage the compiler library read as "not one" (B1L-0072: "made without MTLTextureUsageRenderTarget"), and
	 * Metal's own rule is that MTLTextureUsageUnknown (0) allows every usage. Formats that cannot be rendered to are
	 * still refused by the import below. */
	{
		static int said;
		BOOL drawable = [d respondsToSelector:@selector(isDrawable)] &&
		    ((BOOL (*)(id, SEL))objc_msgSend)(d, @selector(isDrawable));
		if (!said) {
			said = 1;
			rw_print("B2L: IOSurface texture asked with usage %#x (%s)%s\n", shape.usage,
			    drawable ? "a drawable's" : "not a drawable's",
			    (shape.usage & MTLTextureUsageRenderTarget) ? "" : "; render target added");
		}
		if (shape.usage == MTLTextureUsageUnknown) {
			shape.usage = MTLTextureUsageShaderRead;
		}
		shape.usage |= MTLTextureUsageRenderTarget;
	}
	texture = rwd_texture_for_surface(_mesa, s, p, (const struct rwd_texture_shape *)&shape,
					  &took, why, sizeof(why));
	{   /* B2L (B1L-0133): each distinct IOSurface shape the compositor turns into a texture, once (256 at most) */
		static struct { unsigned w, h, f; size_t bpr; } seen[256];
		static unsigned nseen;
		size_t bpr = IOSurfaceGetBytesPerRowOfPlane((IOSurfaceRef)s, p);
		unsigned k;
		for (k = 0; k < nseen; k++)
			if (seen[k].w == shape.width && seen[k].h == shape.height && seen[k].f == shape.pixel_format && seen[k].bpr == bpr)
				break;
		if (k == nseen && nseen < 256) {
			seen[nseen].w = shape.width; seen[nseen].h = shape.height; seen[nseen].f = shape.pixel_format; seen[nseen].bpr = bpr;
			nseen++;
			(texture == NULL || shape.pixel_format != 80 ? rw_print_kept : rw_print)("B2L IMPORT: surface %u %ux%u format %u, %zu bytes a row, plane %lu of %zu, usage %#x -> %s%s\n",
				 IOSurfaceGetID((IOSurfaceRef)s), shape.width, shape.height, shape.pixel_format, bpr, (unsigned long)p,
				 IOSurfaceGetPlaneCount((IOSurfaceRef)s), shape.usage, texture ? "ok" : "refused: ", why);
		}
	}
	if (texture == NULL) {
		/* B2L (B1L-0132): rows that are not a multiple of 64 bytes (the Mali's rule) -- icons and glyph masks made by
		 * other processes, 240x240 'LA08' at 480 bytes a row -- are copied into an ordinary texture instead of
		 * refused.
		 * B2L (B1L-0136): that copy is no longer final. A live icon snapshot is written by the application AFTER the
		 * compositor first asks for it, so a copy taken here alone stays blank: exactly the Calendar plate that
		 * appears while the app opens and empties once the home screen is drawn again. The copy now remembers its
		 * surface and is brought up to date each time the renderer samples it (-hakiosRefreshLiveCopy). */
		IOSurfaceRef io = (IOSurfaceRef)s;
		size_t bpr = IOSurfaceGetBytesPerRowOfPlane(io, p);
		if ((IOSurfaceGetPlaneCount(io) <= 1 || (p < IOSurfaceGetPlaneCount(io) && [d pixelFormat] <= 60)) &&
		    bpr % 64 != 0 && [d textureType] == MTLTextureType2D) {
			id copy = [self newTextureWithDescriptor:d];
			if (copy != nil && IOSurfaceLock(io, kIOSurfaceLockReadOnly, NULL) == kIOReturnSuccess) {
				void *base = IOSurfaceGetBaseAddressOfPlane(io, p);

				if (base != NULL) {
					unsigned luma = 0, alpha = 0;

					if ([d pixelFormat] == 30) {   /* LA08: luminance and alpha say whether anything is drawn yet */
						b2l_live_fill(io, p, (unsigned)[d width],
							      (unsigned)[d height], &luma, &alpha);
					}
					[copy replaceRegion:MTLRegionMake2D(0, 0, [d width], [d height]) mipmapLevel:0
						  withBytes:base bytesPerRow:bpr];
					[copy hakiosSetIOSurface:io plane:p];
					[copy hakiosSetLiveCopy];
					rw_print("B2L LIVE: surface %u %lux%lu copied at import, L %u%% A %u%%; "
						 "brought up to date before each draw\n", IOSurfaceGetID(io),
						 (unsigned long)[d width], (unsigned long)[d height], luma, alpha);
					IOSurfaceUnlock(io, kIOSurfaceLockReadOnly, NULL);
					RW_AGAIN("B2L: surface with %zu-byte rows copied into a texture (%lux%lu, format %lu)\n", bpr,
						 (unsigned long)[d width], (unsigned long)[d height], (unsigned long)[d pixelFormat]);
					return copy;
				}
				IOSurfaceUnlock(io, kIOSurfaceLockReadOnly, NULL);
			}
			[copy release];
		}
		refusals++;
		{
			static unsigned refused;
			if ((++refused & (refused - 1)) == 0) {
				rw_print_kept("no drawable (%u times): %s\n", refused, why);
			}
		}
		return nil;
	}
	HakiosMetalTexture *made = [[HakiosMetalTexture alloc] initWithHakiosDevice:self
									    texture:texture
									      shape:&shape];
	[made hakiosSetIOSurface:s plane:p];     /* B2L (B1L-0072) */
	return made;
}
- (id)newBufferWithIOSurface:(void *)surface        { (void)surface; return nil; }
- (id)newBufferWithBytesNoCopy:(void *)bytes
			length:(NSUInteger)length
		       options:(NSUInteger)options
		   deallocator:(void (^)(void *, NSUInteger))deallocator
{
	/* B2L (B1L-0186): RenderBox (SwiftUI's renderer, in SpringBoard) wraps its 16 KiB of constant tables this way
	 * and dereferences the answer without looking: nil crashed SpringBoard at every launch.
	 * shortcut: a copy kept in step by hand (B1L-0236); wrap the caller's pages when the kernel can map them into the GPU.
	 * B1L-0253: the deallocator is kept and run when the buffer goes, as Metal does. */
	/* the window server had nil here until 0186 and QuartzCore copes with it: kept, a copy could go stale there */
	if (strcmp(getprogname(), "backboardd") == 0)
		return nil;
	RW_AGAIN("B2L: newBufferWithBytesNoCopy of %lu bytes answered with a copy\n", (unsigned long)length);
	id copy = [self newBufferWithBytes:bytes length:length options:options];
	if ([copy isKindOfClass:[HakiosMetalBuffer class]]) {
		[(HakiosMetalBuffer *)copy hakiosSetNoCopySource:bytes];   /* B2L (B1L-0236) */
		[(HakiosMetalBuffer *)copy hakiosSetDeallocator:deallocator length:length];   /* B2L (B1L-0253) */
	}
	return copy;
}
- (id)newIndirectCommandBufferWithDescriptor:(id)d
			      maxCommandCount:(NSUInteger)count
				      options:(NSUInteger)options
{
	(void)d; (void)count; (void)options;
	return nil;
}
- (id)newIndirectCommandBufferWithDescriptor:(id)d
				    maxCount:(NSUInteger)count
				     options:(NSUInteger)options
{
	(void)d; (void)count; (void)options;
	return nil;
}
- (id)newIndirectComputeCommandEncoderWithBuffer:(id)b { (void)b; return nil; }
- (id)newIndirectRenderCommandEncoderWithBuffer:(id)b  { (void)b; return nil; }
- (id)newIndirectArgumentBufferLayoutWithStructType:(id)t { (void)t; return nil; }
- (id)newVisibleFunctionTableWithDescriptor:(id)d      { (void)d; return nil; }
- (id)newIntersectionFunctionTableWithDescriptor:(id)d { (void)d; return nil; }

/*
 * The last paths in the chain that would still abort.
 *
 * Asking the device whether it responds to these says yes -- they are real entries in
 * _MTLDevice's method list -- and calling one aborts, because each body is
 * [self doesNotRecognizeSelector:_cmd]. Seven methods of _MTLDevice are abstract in that
 * way (tools/metal/absmeth.py), one of them is -initWithAcceleratorPort: which this driver
 * implements, and the other six are these: ray tracing. Overriding them to decline turns the
 * last aborting paths into ordinary nil, which is what the "0 unanswered" measurement needs
 * in order to mean anything.
 */
- (id)newAccelerationStructureWithSize:(NSUInteger)size { (void)size; return nil; }
- (id)newAccelerationStructureWithSize:(NSUInteger)size resourceIndex:(NSUInteger)index
{
	(void)size; (void)index;
	return nil;
}
- (id)newAccelerationStructureWithSize:(NSUInteger)size withDescriptor:(id)descriptor
{
	(void)size; (void)descriptor;
	return nil;
}
- (id)newAccelerationStructureWithBuffer:(id)buffer offset:(NSUInteger)offset
{
	(void)buffer; (void)offset;
	return nil;
}
- (id)newAccelerationStructureWithBuffer:(id)buffer
				  offset:(NSUInteger)offset
			   resourceIndex:(NSUInteger)index
{
	(void)buffer; (void)offset; (void)index;
	return nil;
}
- (MTLSizeAndAlign)heapAccelerationStructureSizeAndAlignWithSize:(NSUInteger)size
{
	(void)size;
	return (MTLSizeAndAlign){ 0, 0 };
}

- (BOOL)metalAssertionsEnabled { return _assertions; }
- (void)setMetalAssertionsEnabled:(BOOL)enabled { _assertions = enabled; }

/* Without this the device inherits _MTLDevice's own answer, which is "Apple GPU" -- true of
 * the code and false of the hardware. The name is Mesa's renderer string for this chip
 * (docs/air.md: `Adreno 7c+ Gen 3, chip 0x06030500`), and the identifier beside it is asked
 * of the kernel rather than written down, so a different phone says something different.
 * Nothing in Metal's registration reads this; a person reading a log does. */
- (NSString *)name
{
	uint64_t chip = 0;

	if (gpu_param(_gpu, 0x03, &chip)) {
		return [NSString stringWithFormat:@"Adreno 7c+ Gen 3 (chip %#x, Hakios)",
				 (unsigned)(chip & 0xffffffffu)];
	}
	/* no Adreno: the GPU the compiler library opened, by Mesa's name for it ("Mali-G72" on the
	 * Galaxy S9, through HakiosMali and panfrost), if it opened one */
	if (_mesa != NULL && mesa.device_name != NULL) {
		return [NSString stringWithFormat:@"%s (Hakios)", mesa.device_name(_mesa)];
	}
	return @"Hakios GPU (not started)";
}

/*
 * The answer that could not be "nothing", and the first place in this driver where that is
 * true. logs/210311-run.log is backboardd dying every ten seconds on
 *
 *   signal 11 at 0x10, pc 0x181a3ca3c, called from 0x18847f6dc
 *
 * which is MTLPipelineLibraryBuilder::newLibraryWithFile + 836, reached from
 * CA::OGL::new_metal_context + 1808 -- QuartzCore asking this device for the precompiled
 * pipelines of its own default.pipelinelib. Nothing of ours is on that stack:
 * -[_MTLDevice newPipelineLibraryWithFilePath:error:] is three instructions (0x181a3d9b0,
 * `mov x1, x0; ldr x0, [x0, #0x180]; b`) that hand the device and its own builder ivar to
 * Apple's C++, which gets as far as parsing pipelines.desc out of the image and then asks us
 * one question. The three instructions that matter:
 *
 *   0x181a3c9ec  objc_opt_respondsToSelector(device, "targetDeviceInfo")   -> YES
 *   0x181a3c9f8  objc_msgSend$targetDeviceInfo                             -> NULL
 *   0x181a3ca3c  ldr x8, [x23, #0x10]                                      -> 0x10
 *
 * Both halves of that are Apple's. `_MTLDevice` HAS an entry for -targetDeviceInfo and its
 * body is `mov x0, #0; ret` (0x181aa8d98 -- tools/metal/absmeth.py calls that a nil-stub),
 * so the runtime answers the question YES on our behalf and the pointer is NULL; and the
 * caller treats a YES as a promise and dereferences what comes back. Declining is therefore
 * not on the table: returning nil IS what crashes, and the only way to make the runtime say
 * NO would be to lie in -respondsToSelector:, which would also lie to every caller that
 * does not ask first. Of the eight objc_opt_respondsToSelector sites in all of
 * Metal.framework this is the only one whose answer is a raw pointer rather than a scalar or
 * an object -- the other seven ask about -shaderDebugInfoCaching, -maximumComputeSubstreams
 * (twice), -presentWithOptions: (twice), -boolValue and one selector held in a register.
 *
 * The shape can recur, and the population is counted rather than feared: of `_MTLDevice`'s
 * 522 instance methods 74 are nil-stubs, and 14 of those are declared to return a raw
 * pointer (absmeth.py joined to protometh.py by implementation address). Thirteen of the
 * fourteen are the pipeline-cache key family -- `*FunctionKeyWith...:keySize:` and
 * `get*FunctionId:compilerOptions:compilerOptionsSize:` -- which is reached only once a
 * pipeline cache actually holds something; this is the fourteenth, and the first one
 * anything asked for.
 *
 * So the struct is real, and its contents are the ones Apple's own code writes in the branch
 * it takes for a device that does not respond (0x181a3ca04): zero, zero, and the device's
 * -name with the spaces removed. Its shape is known twice over, from two sources that agree
 * -- that branch, which builds one on its own stack, and the type MTLDeviceSPI records for
 * this method, `r^{MTLTargetDeviceArch=QI*}16@0:8`. Each field by its reader:
 *
 *   +0x00  nobody on this path reads it, and Apple's branch writes 0.
 *   +0x08  read by -[_MTLPipelineCache initWithFilePath:readOnly:deviceInfo:] (0x181a3b720),
 *          which pairs it with 1 into an MTLCompilerCache::Version for
 *          MTLCompilerCache::createPipelineDataCache. That version decides whether a cache
 *          FILE is stale; this cache is opened read-only (w3=1 at 0x181a3ca64) over a file
 *          no image here has, so there is nothing for it to invalidate, and 0 is the number
 *          Apple's own branch uses. It becomes a real question the day this driver WRITES a
 *          pipeline cache, and not before.
 *   +0x10  formatted into "%s/pipelines.%s" (0x181a3ca48) -- the per-GPU cache file inside
 *          QuartzCore.framework/default.pipelinelib. It must be a C string and not NULL:
 *          Metal's second cache, the one for `functions`, it builds with a zeroed struct and
 *          an EMPTY name itself (0x181a3ca7c), which is the measurement that says a zeroed
 *          struct is acceptable to _MTLPipelineCache.
 *
 * What this buys is a refusal with a reason instead of a crash, and the refusal is the
 * honest one: that image ships `functions` and `pipelines.desc` and no pipelines.* for any
 * GPU at all (not even the A11 this phone was born with), so the cache comes back nil,
 * Metal fills the NSError with "Could not open pipeline cache file: %s" (code 6,
 * 0x181a3cb2c), and QuartzCore logs "Metal failed to load pipeline library: %s" and carries
 * on -- 0x18847f6f0 is a `cbnz`, not an assert. Nothing is lost by it: a precompiled
 * pipeline in that cache would be A11 machine code, which this driver could not run anyway.
 * The pipelines CoreAnimation needs get compiled the ordinary way, through
 * -newRenderPipelineStateWithDescriptor: and AIR.
 */
- (const struct MTLTargetDeviceArch *)targetDeviceInfo
{
	/* The whole point of this method is that a NULL here is fatal, so it must not depend on
	 * an initialiser having run: an object built with plain -init rather than Metal's
	 * -initWithAcceleratorPort: has a zeroed ivar, and an empty name is what Apple's own
	 * second cache passes for itself anyway. The array is zeroed by the runtime, so it
	 * already spells "". */
	if (_target.name == NULL) {
		_target.name = _targetName;
	}
	RW_ONCE("Metal asked for targetDeviceInfo (pipelines.%s); it is answered "
		"with a real struct because Apple's own answer here is a NULL this driver does "
		"not get to decline\n", _target.name);
	return &_target;
}

/*
 * B2L (B1L-0081): -targetDeviceArchitecture. +[MTLLoader sliceIDForDevice:legacyDriverVersion:airntDriverVersion:]
 * (Metal 23G90) asks it when a binary archive or a pipeline cache is opened and aborts on nil, which is _MTLDevice's
 * stub: backboardd ended there twice in B1L-0080 (as in B1L-0046 with our first plug-in). A real
 * MTLTargetDeviceArchitecture with a CPU type of our own ('B2L\0') matches no slice of Apple's archives, so they are
 * refused and QuartzCore compiles its pipelines from AIR, as -targetDeviceInfo above already arranges.
 */
- (id)targetDeviceArchitecture
{
	static id architecture;
	static dispatch_once_t once;

	dispatch_once(&once, ^{
		Class cls = objc_getClass("MTLTargetDeviceArchitecture");
		if (cls == Nil) {
			rw_print("B2L: this system has no MTLTargetDeviceArchitecture\n");
			return;
		}
		id object = ((id (*)(id, SEL))objc_msgSend)(((id (*)(Class, SEL))objc_msgSend)(cls, @selector(alloc)),
		    @selector(init));
		((void (*)(id, SEL, uint64_t))objc_msgSend)(object, sel_registerName("setCpuType:"), (uint64_t)0x42324c00u);
		((void (*)(id, SEL, uint64_t))objc_msgSend)(object, sel_registerName("setSubType:"), (uint64_t)1);
		architecture = object;
		rw_print("B2L: targetDeviceArchitecture answers cpuType 'B2L', subType 1 (no Apple slice matches it)\n");
	});
	return architecture;
}

/* The two buffer entry points of MTLDevice that nothing in the chain answers. Anything
 * Metal would ask about storage modes is answered by the buffer itself. */
- (id)newBufferWithLength:(NSUInteger)length options:(NSUInteger)options
{
	(void)options;   /* every allocation here is CPU-visible; the buffer says so honestly */
	return [[HakiosMetalBuffer alloc] initWithDevice:self gpu:_gpu length:length];
}

- (id)newBufferWithBytes:(const void *)bytes length:(NSUInteger)length options:(NSUInteger)options
{
	HakiosMetalBuffer *buffer = [self newBufferWithLength:length options:options];

	if (buffer != nil && bytes != NULL && [buffer contents] != NULL) {
		memcpy([buffer contents], bytes, length);
	}
	return buffer;
}

/* Profile 0's own table says maxVertexAmplificationCount is 1, so anything above one is
 * not supported, and saying otherwise would be a lie Metal would act on. */
- (BOOL)supportsVertexAmplificationCount:(NSUInteger)count
{
	return count <= 1;
}

@end

/* beyond2lte: ANGLE (WebGL) hands every texture and buffer it makes to the page's process, so that the memory counts there.
 * A method of its own, not an answer over the base class's (b2l_answer): Metal has none to answer over, and Safari's GPU
 * process died in the first WebGL page. The memory stays counted in the process that made it; the answer is still yes,
 * because ANGLE writes an error to the log for every no and does nothing else with it. */
static kern_return_t
b2l_owner(mach_port_t task)
{
	(void)task;
	RW_ONCE("B2L: memory given to another process (setOwnerWithIdentity:), still counted in this one\n");
	return KERN_SUCCESS;
}

@implementation HakiosMetalBuffer

+ (void)load
{
	Protocol *p = objc_getProtocol("MTLBuffer");

	if (p != NULL && !class_conformsToProtocol(self, p) && !class_addProtocol(self, p)) {
		rw_print("class_addProtocol(MTLBuffer) refused\n");
	}
}

- (instancetype)initWithDevice:(HakiosMetalDevice *)device
			   gpu:(io_connect_t)gpu
			length:(NSUInteger)length
{
	B2L_MESA_SCOPE();   /* B2L (B1L-0259) */
	struct gem_new request = { .size = length, .flags = 0, .handle = 0 };
	size_t size = sizeof(request);

	self = [super init];
	if (self == nil) {
		return nil;
	}

	/* Two ways to the same kernel. When the compiler library is loaded, the memory comes
	 * from Mesa, because only such a buffer can be handed to a dispatch; without it the
	 * kernel's GEM interface is used directly, so that a device with no GPU library still
	 * gives memory a program can write. Which one happened is visible in -mesaBuffer. */
	if (mesa_available() && [device mesaDevice] != NULL) {
		char why[256] = { 0 };

		_mesa = mesa.buffer_create([device mesaDevice], length, why, sizeof(why));
		if (_mesa == NULL) {
			rw_print("Mesa would not allocate %lu bytes: %s\n",
			         (unsigned long)length, why);
			[self release];
			return nil;
		}
		_owner = device;
		_length = length;
		_contents = mesa.buffer_map(_mesa);
		return self;
	}
	if (gpu == IO_OBJECT_NULL || length == 0) {
		rw_print("a buffer of %lu bytes needs a gpu client\n",
		         (unsigned long)length);
		[self release];
		return nil;
	}
	if (IOConnectCallStructMethod(gpu, kMsmGemNew, &request, sizeof(request), &request,
				      &size) != KERN_SUCCESS || request.handle == 0) {
		rw_print("the kernel would not allocate %lu bytes\n",
		         (unsigned long)length);
		[self release];
		return nil;
	}
	_owner = device;
	_gpu = gpu;
	_handle = request.handle;
	_length = length;

	/* the address the GPU will see, which is what a command stream carries */
	struct gem_info info = { .handle = _handle, .info = MSM_INFO_GET_IOVA };

	size = sizeof(info);
	if (IOConnectCallStructMethod(gpu, kMsmGemInfo, &info, sizeof(info), &info,
				      &size) == KERN_SUCCESS) {
		_iova = info.value;
	}

	/* and the address this processor will see: the mapping is as the memory is made,
	 * write-combined, exactly as Mesa takes it */
	mach_vm_address_t address = 0;
	mach_vm_size_t mapped = 0;

	if (IOConnectMapMemory64(gpu, _handle, mach_task_self(), &address, &mapped,
				 kIOMapAnywhere) == KERN_SUCCESS) {
		_contents = (void *)(uintptr_t)address;
	} else {
		rw_print("buffer %u is allocated but could not be mapped\n", _handle);
	}
	return self;
}

- (struct rwa_buffer *)mesaBuffer
{
	return _mesa;
}

- (void)dealloc
{
	B2L_MESA_SCOPE();   /* B2L (B1L-0259) */
	/* B2L (B1L-0253): Metal calls a no-copy buffer's deallocator when the buffer goes; the block may be what keeps
	 * the caller's objects alive (IconRendering's SDF buffer: dropped, its weak reference went nil and
	 * iconservicesagent trapped at IconRendering+0x55208) */
	void (^deallocator)(void *, NSUInteger) = _b2lDeallocator;
	void *source = _b2lNoCopySource;
	NSUInteger sourceLength = _b2lNoCopyLength;
	_b2lDeallocator = nil;
	if (deallocator != nil) {
		deallocator(source, sourceLength);
		[deallocator release];
	}
	if (_mesa != NULL) {
		mesa.buffer_destroy(_mesa);
		[super dealloc];
		return;
	}
	if (_contents != NULL) {
		IOConnectUnmapMemory64(_gpu, _handle, mach_task_self(),
				       (mach_vm_address_t)(uintptr_t)_contents);
	}
	if (_handle != 0) {
		struct gem_close request = { .handle = _handle, .pad = 0 };
		size_t size = sizeof(request);

		IOConnectCallStructMethod(_gpu, kDrmGemClose, &request, sizeof(request), &request,
					  &size);
	}
	[super dealloc];
}

- (void *)contents          { return _contents; }

/* B2L (B1L-0236): a no-copy buffer is a copy here (B1L-0186), kept in step with the caller's bytes by hand: in
 * before the GPU reads it, out once the GPU has drawn into a texture over it. */
- (void)hakiosSetNoCopySource:(void *)bytes { _b2lNoCopySource = bytes; }
- (void)hakiosSetDeallocator:(void (^)(void *, NSUInteger))deallocator length:(NSUInteger)length
{
	[_b2lDeallocator release];
	_b2lDeallocator = [deallocator copy];
	_b2lNoCopyLength = length;
}
- (BOOL)hakiosIsNoCopy { return _b2lNoCopySource != NULL; }
- (void)hakiosSyncIn
{
	if (_b2lNoCopySource != NULL && _contents != NULL) {
		memcpy(_contents, _b2lNoCopySource, _length);
	}
}
- (void)hakiosSyncOut
{
	vm_address_t at = (vm_address_t)(uintptr_t)_b2lNoCopySource;
	vm_size_t sz = 0;
	vm_region_basic_info_data_64_t vi;
	mach_msg_type_number_t cnt = VM_REGION_BASIC_INFO_COUNT_64;
	mach_port_t obj = MACH_PORT_NULL;

	if (_b2lNoCopySource == NULL || _contents == NULL) {
		return;
	}
	/* B2L (B1L-0238): SpringBoard died in this memcpy in B1L-0237 (EXC_BAD_ACCESS at a page the caller had let go
	 * of): the caller's bytes are written only while the caller still holds this buffer (the texture over it holds
	 * the other reference) and only where they are still mapped and writable, in one region. */
	if ([self retainCount] <= 1) {
		return;
	}
	if (vm_region_64(mach_task_self(), &at, &sz, VM_REGION_BASIC_INFO_64, (vm_region_info_t)&vi, &cnt, &obj) !=
	    KERN_SUCCESS || at > (vm_address_t)(uintptr_t)_b2lNoCopySource ||
	    at + sz < (vm_address_t)(uintptr_t)_b2lNoCopySource + _length || !(vi.protection & VM_PROT_WRITE)) {
		RW_AGAIN("B2L WRITEBACK: the caller's %lu bytes at %p are no longer mapped writable: not written\n",
			 (unsigned long)_length, _b2lNoCopySource);
		return;
	}
	memcpy(_b2lNoCopySource, _contents, _length);
}
- (NSUInteger)length        { return _length; }
- (id)device                { return _owner; }
- (uint64_t)gpuAddress      { return _iova; }
- (NSUInteger)allocatedSize { return _length; }

/* The memory is write-combined and the GPU reads it through no cache of ours, so there is
 * nothing to push out; saying so is not the same as doing nothing by accident. */
- (void)didModifyRange:(NSRange)range    { (void)range; }

/* What was asked for does not change what was given: every allocation here is one kind of
 * memory, and the honest answer is the kind it is. */
- (NSUInteger)storageMode        { return 0; }   /* MTLStorageModeShared */
- (NSUInteger)cpuCacheMode       { return 1; }   /* MTLCPUCacheModeWriteCombined */
- (NSUInteger)resourceOptions    { return 0; }
- (NSUInteger)hazardTrackingMode { return 0; }   /* MTLHazardTrackingModeDefault */

/* MTLPurgeableStateNonVolatile (2), whatever was asked for, and that is the answer and not
 * a refusal: this memory is never volatile -- the kernel holds it from kMsmGemNew to
 * kDrmGemClose -- so there is no state for a caller to change and none to report but this
 * one. (Zero, which this used to answer, is not an MTLPurgeableState at all, and Metal has
 * a path that then believes the resource was purged: see -addPurgedResource: on the command
 * buffer.) */
- (NSUInteger)setPurgeableState:(NSUInteger)state { (void)state; return 2; }
- (kern_return_t)setOwnerWithIdentity:(mach_port_t)task { return b2l_owner(task); }
- (id)heap                      { return b2l_heap_of(self); }
- (NSUInteger)heapOffset        { return 0; }
- (BOOL)isAliasable             { return NO; }
- (void)makeAliasable           { }

/*
 * What <MTLResourceSPI> and <MTLBuffer> require and nothing in this chain answered: ten
 * methods, every one of them an abort in whatever daemon asked first. They are answers, and
 * most of them are true rather than evasive -- which is the point of counting what a
 * protocol demands instead of what our own tests happen to send.
 *
 * Aliasing: nothing here aliases anything. Every buffer is its own GEM allocation (or its
 * own Mesa allocation), there are no heaps and -makeAliasable does nothing, so "does this
 * overlap that" is NO for every pair, for certain.
 *
 * Completion: this driver's -commit runs the recorded work and -waitUntilCompleted fences
 * it, and nothing hands a resource back to a caller before the submission it was part of
 * has been made. There is no per-resource completion to wait for, so YES and a return are
 * the honest pair -- and if a second ring ever appears, these two are where it has to be
 * answered again.
 */
- (BOOL)doesAliasResource:(id)resource { (void)resource; return NO; }
- (BOOL)doesAliasAnyResources:(const id *)resources count:(NSUInteger)count
{
	(void)resources; (void)count;
	return NO;
}
- (BOOL)doesAliasAllResources:(const id *)resources count:(NSUInteger)count
{
	(void)resources; (void)count;
	return NO;
}
- (BOOL)isComplete        { return YES; }
- (void)waitUntilComplete { }
- (BOOL)isPurgeable       { return NO; }
/* Protected (DRM) memory is a kernel capability this port does not have; zero is "none of
 * the protection options", which is what this memory has. */
- (NSUInteger)protectionOptions { return 0; }
/* The options before the device filtered them: the device filters nothing, so this is the
 * same answer -resourceOptions gives. */
- (NSUInteger)unfilteredResourceOptions { return [self resourceOptions]; }
/* Whose allocation this is for the kernel's accounting. We do not tell the kernel, so the
 * only true answer is this process, and a setter that remembers what it was told. */
- (int)responsibleProcess
{
	return _responsibleProcess != 0 ? _responsibleProcess : getpid();
}
- (void)setResponsibleProcess:(int)pid { _responsibleProcess = pid; }
/*
 * A texture laid over this buffer's memory. Textures exist now -- the comment here used to say
 * they did not -- but the contract still has no call that lays one over a buffer we already own,
 * so this is nil with a reason rather than nil with a stale excuse.
 */
- (id)newTextureWithDescriptor:(id)descriptor offset:(NSUInteger)offset
		   bytesPerRow:(NSUInteger)bytesPerRow
{
	/* B2L (B1L-0231): RenderBox asks for these in SpringBoard and iconservicesagent, and nil left its draws
	 * without them. A private texture holding a copy of the buffer's bytes, brought up to date each time it is
	 * bound for drawing (the B1L-0136 live copy).
	 * shortcut: one way only -- what the GPU writes INTO this texture never reaches the buffer, and a write to the
	 * buffer by an earlier pass of the same command buffer is not seen; alias the memory when the kernel can map a
	 * buffer's pages under a texture. */
	NSUInteger w = [descriptor width], h = [descriptor height];
	void *base = [self contents];
	id t;

	if (base == NULL || [descriptor textureType] != MTLTextureType2D || [descriptor mipmapLevelCount] > 1 ||
	    w == 0 || h == 0 || bytesPerRow == 0 || offset + bytesPerRow * (h - 1) > [self length]) {
		RW_AGAIN("B2L BUFTEX: refused %lux%lu format %lu type %lu at offset %lu, %lu bytes a row, of a %lu-byte "
			 "buffer\n", (unsigned long)w, (unsigned long)h, (unsigned long)[descriptor pixelFormat],
			 (unsigned long)[descriptor textureType], (unsigned long)offset, (unsigned long)bytesPerRow,
			 (unsigned long)[self length]);
		return nil;
	}
	t = [_owner newTextureWithDescriptor:descriptor];
	if (t == nil) {
		RW_AGAIN("B2L BUFTEX: no texture %lux%lu format %lu\n", (unsigned long)w, (unsigned long)h,
			 (unsigned long)[descriptor pixelFormat]);
		return nil;
	}
	[t hakiosSetLiveBuffer:self offset:offset bytesPerRow:bytesPerRow];
	[t hakiosRefreshLiveCopy];
	RW_AGAIN("B2L BUFTEX: %lux%lu format %lu usage %#lx at offset %lu, %lu bytes a row: a live copy\n",
		 (unsigned long)w, (unsigned long)h, (unsigned long)[descriptor pixelFormat],
		 (unsigned long)[descriptor usage], (unsigned long)offset, (unsigned long)bytesPerRow);
	return t;
}

- (id)newLinearTextureWithDescriptor:(id)descriptor offset:(NSUInteger)offset
			 bytesPerRow:(NSUInteger)bytesPerRow
		       bytesPerImage:(NSUInteger)bytesPerImage
{
	(void)bytesPerImage;
	return [self newTextureWithDescriptor:descriptor offset:offset bytesPerRow:bytesPerRow];
}
- (void)addDebugMarker:(NSString *)marker range:(NSRange)range { (void)marker; (void)range; }
- (void)removeAllDebugMarkers { }

@end

static char b2l_parent_key;   /* B2L (B1L-0105): a texture view's parent, as an associated object */

/* B2L (B1L-0315): whether this texture (or the texture a view of it is of) was stale; it is not any more */
static BOOL
b2l_texture_take_stale(id texture)
{
	id parent = objc_getAssociatedObject(texture, &b2l_parent_key);
	id base = parent != nil ? parent : texture;
	return [base isKindOfClass:[HakiosMetalTexture class]] && [(HakiosMetalTexture *)base hakiosTakeStale];
}

/* B2L (B1L-0135): the bytes one texel of a Metal pixel format takes, for the one check a
 * boot log has to be able to make about an upload: is the caller's row at least a row of
 * the region it describes? -replaceRegion: gives the stride and the compiler library refuses
 * a short one by name, so this is here to say the two numbers side by side, and to know how
 * many bytes of the caller's memory belong to a region at all. Zero is "not in the table",
 * which is honest and not a guess. The formats named are the ones this port has seen. */
static unsigned
b2l_metal_pixel_bytes(unsigned format)
{
	switch (format) {
	case 1: case 10: case 11: case 12: case 13: case 14:
		return 1;
	case 20: case 22: case 23: case 24: case 25: case 30: case 31: case 32:
	case 33: case 34:
		return 2;
	case 40: case 41: case 42: case 45: case 46: case 47: case 48: case 49:
	case 60: case 62: case 63: case 65: case 66: case 70: case 71: case 72:
	case 73: case 75: case 76: case 80: case 81: case 90: case 94:
	case 53: case 54: case 55: case 550: case 551: case 552: case 553:
	case 554: case 555:
		return 4;
	case 103: case 104: case 105: case 110: case 112: case 113: case 114: case 115:
		return 8;
	case 123: case 124: case 125:
		return 16;
	default:
		return 0;
	}
}

/* B2L (B1L-0135): the distinct (fragment function, colour target shape, sampled texture
 * shapes) combinations a draw uses, once each. This is the inventory that says which shader
 * reads which format and size -- in particular whether a glyph is drawn from a one- or
 * two-byte mask the processor uploaded, or from something else entirely. 256 combinations,
 * then silent, because a boot has over a hundred pipelines and the interesting ones come
 * early.
 */
static void b2l_note_pass(HakiosMetalWork *work);

/* B2L: MTLPixelFormat 552-555 (BGRA10_XR, BGR10_XR and their sRGB twins) are kept as BGRA8, but
 * whoever reads the bytes was told the XR format: 10 bits a channel, (n - 384) / 510. ClockKitUI
 * hands them to CoreGraphics that way. 0: another format. */
static unsigned
b2l_xr_bytes(unsigned format)
{
	return format == 552 || format == 553 ? 8 : format == 554 || format == 555 ? 4 : 0;
}

static void
b2l_xr_from_bgra8(void *to, const uint8_t *from, unsigned texels, unsigned bytes)
{
	for (unsigned i = 0; i < texels; i++, from += 4) {
		uint32_t c[4];
		for (unsigned k = 0; k < 4; k++)
			c[k] = 384 + 2 * from[k];
		if (bytes == 8) {
			for (unsigned k = 0; k < 4; k++)
				((uint16_t *)to)[4 * i + k] = (uint16_t)(c[k] << 6);
		} else {
			((uint32_t *)to)[i] = c[0] | c[1] << 10 | c[2] << 20;
		}
	}
}

@implementation HakiosMetalTexture

+ (void)load
{
	/* MTLTexture is what an application sees. MTLTextureImplementation is what Metal
	 * itself checks: -[MTLRenderPassColorAttachmentDescriptorInternal setTexture:]
	 * (0x181a350a0) asks conformsToProtocol: for it and reports "texture is not a
	 * MTLTextureImplementation." Only the conformance is tested on that path -- nothing
	 * sends its 68 members -- so declaring it is honest and is what lets a texture of ours
	 * be a render target at all. */
	const char *names[] = { "MTLTexture", "MTLTextureImplementation" };

	for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
		Protocol *p = objc_getProtocol(names[i]);

		if (p == NULL) {
			continue;
		}
		if (!class_conformsToProtocol(self, p) && !class_addProtocol(self, p)) {
			rw_print("class_addProtocol(%s) refused\n", names[i]);
		}
	}
}

- (instancetype)initWithHakiosDevice:(HakiosMetalDevice *)device
			      texture:(struct rwa_texture *)texture
				shape:(const struct rwa_texture_shape *)shape
{
	B2L_MESA_SCOPE();   /* B2L (B1L-0259) */
	self = [super init];
	if (self == nil) {
		mesa.texture_destroy(texture);
		return nil;
	}
	_owner = device;
	_texture = texture;
	_shape = *shape;
	_b2lBorn = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);   /* B2L (B1L-0310) */
	return self;
}

- (void)dealloc
{
	B2L_MESA_SCOPE();   /* B2L (B1L-0259) */
	if (_texture != NULL) {
		uint64_t b2l_t0 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);   /* B2L (B1L-0310) */
		/* B2L (B1L-0311): a memoryless texture of its own (no surface, no buffer under it) waits for reuse */
		if (_b2lShared && !b2l_share_leave(_texture))
			;   /* beyond2lte: others still draw into it */
		else if (!(_b2lPoolable && _iosurface == NULL && _liveBuffer == nil && b2l_ml_give(&_shape, _texture, b2l_t0)))
			mesa.texture_destroy(_texture);
		uint64_t b2l_t1 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
		unsigned a = b2l_txl_area(&_shape);
		b2l_txl_dn[a]++;
		b2l_txl_dns[a] += b2l_t1 - b2l_t0;
		if (_b2lBorn) {
			uint64_t life = b2l_t1 - _b2lBorn;
			b2l_txl_life[a][life < 50000000ull ? 0 : life < 500000000ull ? 1 : 2]++;
		}
	}
	if (_iosurface != NULL) {
		CFRelease(_iosurface);
	}
	[_liveBuffer release];   /* B2L (B1L-0231) */
	[super dealloc];
}

- (struct rwa_texture *)mesaTexture { return _texture; }
/* B2L (B1L-0072): MTLTexture's -iosurface/-iosurfacePlane, which callers ask of a drawable's texture */
- (void)hakiosSetIOSurface:(void *)surface plane:(NSUInteger)plane
{
	if (surface != NULL) {
		CFRetain((CFTypeRef)surface);
	}
	if (_iosurface != NULL) {
		CFRelease(_iosurface);
	}
	_iosurface = (CFTypeRef)surface;
	_iosurfacePlane = plane;
}

- (void)hakiosSetPoolable { _b2lPoolable = YES; }   /* B2L (B1L-0311) */
- (void)hakiosSetMemoryless { _b2lMemoryless = YES; }   /* B2L (B1L-0329) */
- (BOOL)hakiosMemoryless { return _b2lMemoryless; }    /* B2L (B1L-0329) */
- (void)hakiosSetShared { _b2lShared = YES; }          /* beyond2lte */
/* beyond2lte: memory of its own, for a pass that has two attachments of one shape. Nothing has to move over: the pass is
 * only being set up, and before it the texture holds nothing. */
- (void)hakiosUnshare
{
	B2L_MESA_SCOPE();
	char why[256] = { 0 };

	if (!_b2lShared) {
		return;
	}
	struct rwa_texture *own = mesa.texture_create([_owner mesaDevice], &_shape, why, sizeof(why));
	if (own == NULL) {
		rw_print("a second attachment of one shape keeps the first one's memory: %s\n", why);
		return;
	}
	if (b2l_share_leave(_texture)) {
		mesa.texture_destroy(_texture);
	}
	_texture = own;
	_b2lShared = NO;
}
- (void)hakiosSetStale { _b2lStale = YES; }         /* B2L (B1L-0315) */
- (BOOL)hakiosTakeStale { BOOL was = _b2lStale; _b2lStale = NO; return was; }

/* B2L (B1L-0136): this texture is a private copy of a surface the caller keeps drawing into. */
- (void)hakiosSetLiveCopy
{
	_liveCopy = YES;
}

/* B1L-0460: QuartzCore's CA::OGL::MetalContext::update_image sends this after writing a texture's pixels with the CPU
 * (macOS); unanswered, WindowServer aborted once per boot and the first loginwindow (the one that auto-logs in) died
 * with it. A texture over an IOSurface already shares the bytes; a live copy is brought up to date. */
- (void)didModifyData
{
	[self hakiosRefreshLiveCopy];
}

/* A view over a live copy samples the same bytes, so it brings the copy itself up to date. */
- (void)hakiosInheritLiveCopyFrom:(HakiosMetalTexture *)source
{
	_liveCopy = YES;
	_liveSource = source->_liveSource != nil ? source->_liveSource : source;
}

/*
 * B1L-0470: a fault while writing a live copy is caught. WindowServer (macOS) died twice with SIGBUS inside
 * rwa_texture_write -> util_copy_rect: the store went to a page of the texture's map that was gone (translation fault,
 * ESR 0x92000047) while moving windows (shadows over buffers). Cause not found yet; the copy is dropped, the texture is
 * no longer refreshed, the facts are logged, and the compositor lives.
 * shortcut: the faulting transfer is never unmapped (a small leak per fault); fix the map's lifetime and remove this.
 */
static __thread sigjmp_buf *b2l_live_jb;
static struct sigaction b2l_live_old_bus, b2l_live_old_segv;
static void
b2l_live_fault(int sig, siginfo_t *info, void *uap)
{
	if (b2l_live_jb != NULL) {
		sigjmp_buf *jb = b2l_live_jb;
		b2l_live_jb = NULL;
		siglongjmp(*jb, 1);
	}
	struct sigaction *old = sig == SIGBUS ? &b2l_live_old_bus : &b2l_live_old_segv;
	if (old->sa_flags & SA_SIGINFO) {
		old->sa_sigaction(sig, info, uap);
	} else if (old->sa_handler != SIG_IGN && old->sa_handler != SIG_DFL) {
		old->sa_handler(sig);
	} else {
		signal(sig, SIG_DFL);   /* returning re-runs the faulting store: the usual crash and report */
	}
}
static void
b2l_live_fault_install(void)
{
	struct sigaction sa;
	memset(&sa, 0, sizeof(sa));
	sa.sa_sigaction = b2l_live_fault;
	sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
	sigemptyset(&sa.sa_mask);
	sigaction(SIGBUS, &sa, &b2l_live_old_bus);
	sigaction(SIGSEGV, &sa, &b2l_live_old_segv);
}

/*
 * B2L (B1L-0136): bring a live copy up to date from its IOSurface.
 *
 * Called when the renderer binds the texture, which is after the owning application has
 * drawn the new frame and before this command buffer is submitted. IOSurfaceLock keeps the
 * producer out for the length of the copy; the copy is one row per line, at the surface's
 * own pitch, because that is the geometry the texture was made for.
 */
- (void)hakiosRefreshLiveCopy
{
	B2L_MESA_SCOPE();   /* B2L (B1L-0259) */
	IOSurfaceRef io = (IOSurfaceRef)_iosurface;
	unsigned origin[3] = { 0, 0, 0 };
	unsigned extent[3];
	char why[256];

	if (!_liveCopy) {
		return;
	}
	if (_liveSource != nil) {
		[_liveSource hakiosRefreshLiveCopy];
		return;
	}
	if (_liveBuffer != nil && _texture != NULL) {   /* B2L (B1L-0231): a copy of a buffer's bytes */
		unsigned bo[3] = { 0, 0, 0 };

		/* B2L (B1L-0235): a texture the GPU may write (render target or shader write) holds what was drawn
		 * into it, and its buffer never saw that: copying the buffer in again at each bind erased RenderBox's
		 * own drawing (122x122 RGB10A2 and 120x120 R8 targets over buffers). Filled once, at creation.
		 * shortcut: the drawing never reaches the buffer either; write it back when a reader of the buffer
		 * itself turns up. */
		if (_liveRefreshes > 0 && (_shape.usage & (MTLTextureUsageShaderWrite | MTLTextureUsageRenderTarget)) != 0) {
			return;
		}
		[_liveBuffer hakiosSyncIn];   /* B2L (B1L-0236): the caller's bytes, if the buffer was a no-copy one */
		unsigned be[3] = { (unsigned)_shape.width, (unsigned)_shape.height, 1 };
		/* B1L-0470: copy only the rows the buffer really holds. WindowServer died with SIGBUS (window shadow, macOS)
		 * reading past the end of a buffer shorter than height x bytesPerRow from its offset. */
		NSUInteger blen = [_liveBuffer length];
		if (_liveBytesPerRow == 0 || _liveOffset >= blen) {
			return;
		}
		if ((blen - _liveOffset) / _liveBytesPerRow < be[1]) {
			RW_ONCE("B2L LIVE: texture %ux%u over a buffer of %lu bytes (offset %lu, %lu a row): only %lu rows copied (B1L-0470)\n",
				be[0], be[1], (unsigned long)blen, (unsigned long)_liveOffset, (unsigned long)_liveBytesPerRow,
				(unsigned long)((blen - _liveOffset) / _liveBytesPerRow));
			be[1] = (unsigned)((blen - _liveOffset) / _liveBytesPerRow);
			if (be[1] == 0) {
				return;
			}
		}

		static pthread_once_t once = PTHREAD_ONCE_INIT;
		pthread_once(&once, b2l_live_fault_install);
		sigjmp_buf jb;
		if (sigsetjmp(jb, 1) != 0) {
			static unsigned said;
			_liveCopy = NO;   /* not refreshed again: it keeps what it last held */
			if (said++ < 20) {
				rw_print("B2L LIVE: fault writing texture %ux%u format %u (usage %#x) from a buffer of %lu bytes at "
					 "offset %lu, %lu a row, refresh %u: copy dropped, no more refreshes (B1L-0470)\n",
					 be[0], be[1], (unsigned)_shape.pixel_format, (unsigned)_shape.usage,
					 (unsigned long)blen, (unsigned long)_liveOffset, (unsigned long)_liveBytesPerRow,
					 _liveRefreshes);
			}
			return;
		}
		b2l_live_jb = &jb;
		int wr = mesa.texture_write(_texture, 0, 0, bo, be, (char *)[_liveBuffer contents] + _liveOffset,
					    _liveBytesPerRow, why, sizeof(why));
		b2l_live_jb = NULL;
		if (wr != 0) {
			RW_AGAIN("B2L LIVE: refreshing a texture over a buffer failed: %s\n", why);
		}
		_liveRefreshes++;
		return;
	}
	if (io == NULL || _texture == NULL) {
		return;
	}
	extent[0] = (unsigned)_shape.width;
	extent[1] = (unsigned)_shape.height;
	extent[2] = 1;
	if (extent[1] > IOSurfaceGetHeightOfPlane(io, _iosurfacePlane)) {   /* B1L-0470: never read past the surface */
		extent[1] = (unsigned)IOSurfaceGetHeightOfPlane(io, _iosurfacePlane);
	}
	if (extent[0] == 0 || extent[1] == 0) {
		return;
	}
	if (IOSurfaceLock(io, kIOSurfaceLockReadOnly, NULL) != kIOReturnSuccess) {
		return;
	}
	if (mesa.texture_write(_texture, 0, 0, origin, extent,
			       IOSurfaceGetBaseAddressOfPlane(io, _iosurfacePlane),
			       IOSurfaceGetBytesPerRowOfPlane(io, _iosurfacePlane),
			       why, sizeof(why)) != 0) {
		RW_AGAIN("B2L LIVE: refreshing a copy of surface %u failed: %s\n", IOSurfaceGetID(io), why);
	} else if (_liveRefreshes < 3 || _liveRefreshes == 63 || _liveRefreshes == 1023) {
		unsigned luma = 0, alpha = 0;

		if (_shape.pixel_format == 30) {
			b2l_live_fill(io, _iosurfacePlane, extent[0], extent[1], &luma, &alpha);
		}
		rw_print("B2L LIVE: copy of surface %u %ux%u refreshed %u times, L %u%% A %u%%\n",
			 IOSurfaceGetID(io), extent[0], extent[1], _liveRefreshes, luma, alpha);
	}
	IOSurfaceUnlock(io, kIOSurfaceLockReadOnly, NULL);
	_liveRefreshes++;
}

- (id)device                       { return _owner; }
- (NSUInteger)width                { return _shape.width; }
- (NSUInteger)height               { return _shape.height; }
- (NSUInteger)depth                { return _shape.depth; }
- (NSUInteger)mipmapLevelCount     { return _shape.mip_levels; }
- (NSUInteger)arrayLength          { return _shape.array_length; }
- (NSUInteger)sampleCount          { return _shape.sample_count; }
- (NSUInteger)pixelFormat          { return _shape.pixel_format; }
- (NSUInteger)textureType          { return _shape.type; }
- (NSUInteger)usage                { return _shape.usage; }
- (BOOL)isFramebufferOnly          { return NO; }
- (BOOL)allowGPUOptimizedContents  { return NO; }
- (id)parentTexture                { return objc_getAssociatedObject(self, &b2l_parent_key); }   /* B2L (B1L-0105) */
- (NSUInteger)parentRelativeLevel  { return 0; }
- (NSUInteger)parentRelativeSlice  { return 0; }
- (id)buffer                       { return _liveBuffer; }   /* B2L (B1L-0231) */

/* B2L (B1L-0236): what the GPU drew into a texture laid over a buffer goes back into the buffer, and on into the
 * caller's own bytes if the buffer was a no-copy one -- RenderBox draws icons into its own bitmap memory that way
 * (62464 bytes = 122 rows of 512, 169728 = 204 of 832, 52224 = 204 of 256 in B1L-0230..0234) and reads them back. */
- (BOOL)hakiosOverBuffer
{
	return _liveBuffer != nil && _liveSource == nil;
}
- (void)hakiosWriteBack
{
	B2L_MESA_SCOPE();   /* B2L (B1L-0259) */
	unsigned origin[3] = { 0, 0, 0 };
	unsigned extent[3] = { (unsigned)_shape.width, (unsigned)_shape.height, 1 };
	char why[256];
	static unsigned said;

	if (_liveBuffer == nil || _texture == NULL || [_liveBuffer contents] == NULL) {
		return;
	}
	if (mesa.texture_read(_texture, 0, 0, origin, extent, (char *)[_liveBuffer contents] + _liveOffset,
			      _liveBytesPerRow, why, sizeof(why)) != 0) {
		RW_AGAIN("B2L WRITEBACK: %ux%u format %u failed: %s\n", extent[0], extent[1],
			 (unsigned)_shape.pixel_format, why);
		return;
	}
	[_liveBuffer hakiosSyncOut];
	{   /* B2L (B1L-0237, diagnostic): the 1st and 4th drawing of each size and format, to the Mac (B2LMOD l-img-...) */
		/* B1L-0239: 24 kinds, drawings 1, 4 and 16, named by process (Control Center glyphs and chronod too) */
		static struct { unsigned w, h, f, n; } kinds[24];
		static unsigned nkinds;
		unsigned k;

		for (k = 0; k < nkinds; k++) {
			if (kinds[k].w == extent[0] && kinds[k].h == extent[1] && kinds[k].f == (unsigned)_shape.pixel_format) {
				break;
			}
		}
		if (k == nkinds && nkinds < 24) {
			kinds[nkinds].w = extent[0];
			kinds[nkinds].h = extent[1];
			kinds[nkinds].f = (unsigned)_shape.pixel_format;
			kinds[nkinds].n = 0;
			nkinds++;
		}
		if (k < nkinds) {
			unsigned n = ++kinds[k].n;

			/* B1L-0262: and drawings 256 and 4096 of the colour ones, for what SpringBoard draws later on */
			if (n == 1 || n == 4 || n == 16 || ((n == 256 || n == 4096) && _shape.pixel_format == 80)) {
				char tag[96];

				snprintf(tag, sizeof(tag), "img-%.24s-%ux%u-f%u-r%lu-n%u", getprogname(), extent[0], extent[1], (unsigned)_shape.pixel_format,
					 (unsigned long)_liveBytesPerRow, n);
				b2l_dump_linked(tag, [NSData dataWithBytesNoCopy:(char *)[_liveBuffer contents] + _liveOffset
									  length:_liveBytesPerRow * extent[1] freeWhenDone:NO]);
			}
		}
	}
	if (said < 12) {
		said++;
		rw_print("B2L WRITEBACK: %ux%u format %u, %lu bytes a row, back into its buffer\n", extent[0], extent[1],
			 (unsigned)_shape.pixel_format, (unsigned long)_liveBytesPerRow);
	}
}

/* B2L (B1L-0231): this texture is a private copy of a buffer's bytes, brought up to date at each bind. */
- (void)hakiosSetLiveBuffer:(id)buffer offset:(NSUInteger)offset bytesPerRow:(NSUInteger)bpr
{
	[buffer retain];
	[_liveBuffer release];
	_liveBuffer = buffer;
	_liveOffset = offset;
	_liveBytesPerRow = bpr;
	_liveCopy = YES;
}
/* B2L (B1L-0251): Metal's answers for a texture made over a buffer (MTLTexture.bufferOffset / bufferBytesPerRow);
 * 0 for any other texture. IconRendering reads bufferBytesPerRow x height of its SDF texture over a no-copy buffer. */
- (NSUInteger)bufferOffset         { return _liveBuffer != nil ? _liveOffset : 0; }
- (NSUInteger)bufferBytesPerRow    { return _liveBuffer != nil ? _liveBytesPerRow : 0; }
- (id)iosurface                    { return (id)_iosurface; }
- (NSUInteger)iosurfacePlane       { return _iosurfacePlane; }
/* MTLStorageModeShared, except for a multisample texture, which Metal does not allow to be
 * one: "MTLTextureDescriptor: Multisample textures cannot be allocated with
 * MTLStorageModeShared on this device" is Metal's own sentence, in the framework's own
 * __cstring and not in the validation layer. Answering Private for one is not bookkeeping
 * -- Shared is what makes -replaceRegion: and -getBytes: legal, and those are exactly the
 * two calls the compiler library refuses on a multisample texture (and refuses because
 * neither side can give the samples of a texel a defined order through a map). So the
 * storage mode this reports and the calls that work on it say the same thing. */
- (NSUInteger)storageMode
{
	return _shape.sample_count > 1 ? 2 : 0;   /* MTLStorageModePrivate : Shared */
}
- (NSUInteger)cpuCacheMode         { return 1; }
- (NSUInteger)resourceOptions      { return 0; }
- (NSUInteger)hazardTrackingMode   { return 0; }
- (NSUInteger)allocatedSize        { return 0; }   /* not accounted for yet, and says so */
/* MTLPurgeableStateNonVolatile, for the reason written over the buffer's own: a texture of
 * the compiler library's is held until it is destroyed, so there is no volatile state to
 * report and zero was not a state at all. */
- (NSUInteger)setPurgeableState:(NSUInteger)state { (void)state; return 2; }
- (kern_return_t)setOwnerWithIdentity:(mach_port_t)task { return b2l_owner(task); }
- (id)heap                         { return b2l_heap_of(self); }
- (NSUInteger)heapOffset           { return 0; }
- (BOOL)isAliasable                { return NO; }
- (void)makeAliasable              { }

- (void)replaceRegion:(MTLRegion)region
	  mipmapLevel:(NSUInteger)level
		slice:(NSUInteger)slice
	    withBytes:(const void *)bytes
	  bytesPerRow:(NSUInteger)stride
	bytesPerImage:(NSUInteger)image
{
	B2L_MESA_SCOPE();   /* B2L (B1L-0259) */
	char why[256] = { 0 };
	(void)[self hakiosTakeStale];   /* B2L (B1L-0315): written by the processor from here on */
	unsigned origin[3] = { (unsigned)region.origin.x, (unsigned)region.origin.y,
			       (unsigned)region.origin.z };
	unsigned size[3] = { (unsigned)region.size.width, (unsigned)region.size.height,
			     (unsigned)region.size.depth };

	(void)image;
	if (_shape.pixel_format >= 552 && _shape.pixel_format <= 555) {
		RW_ONCE("the processor writes a texture of an extended-range format (552-555), whose memory is BGRA8 "
			"here: refused\n");
		return;
	}
	{   /* B2L (B1L-0135): each distinct upload, once (160 at most), with the four numbers
	     * a wrong-row image is made of: the texture's shape and format, the region, and the
	     * caller's stride beside the least stride that region allows. The share of non-zero
	     * bytes is there because an upload whose source is blank and an upload whose rows
	     * are read at the wrong width look the same on screen and differ here. */
		static struct { unsigned f, tw, th, ox, oy, w, h, l, s; size_t st; } seen[160];
		static unsigned nseen, written;
		unsigned bpp = b2l_metal_pixel_bytes(_shape.pixel_format);
		size_t least = bpp != 0 ? (size_t)size[0] * bpp : 0;
		size_t rowbytes = least != 0 ? least : (stride < 256 ? stride : 256);
		unsigned long nonzero = 0, total = 0;
		unsigned percent, k;
		/* B2L (B1L-0352): a compressed row covers several lines: only the first is sure to be the caller's */
		unsigned lines = (_shape.pixel_format >= 130 && _shape.pixel_format <= 236) ? 1 : size[1];

		for (unsigned y = 0; bytes != NULL && y < lines && total < 8192; y++) {
			const unsigned char *row = (const unsigned char *)bytes + (size_t)y * stride;
			size_t take = rowbytes < 8192 - total ? rowbytes : 8192 - total;

			for (size_t x = 0; x < take; x++) {
				if (row[x] != 0) {
					nonzero++;
				}
			}
			total += take;
		}
		percent = total != 0 ? (unsigned)(nonzero * 100 / total) : 0;
		written++;
		for (k = 0; k < nseen; k++) {
			if (seen[k].f == _shape.pixel_format && seen[k].tw == _shape.width &&
			    seen[k].th == _shape.height && seen[k].ox == origin[0] &&
			    seen[k].oy == origin[1] && seen[k].w == size[0] &&
			    seen[k].h == size[1] && seen[k].l == (unsigned)level &&
			    seen[k].s == (unsigned)slice && seen[k].st == stride) {
				break;
			}
		}
		if (k == nseen && nseen < sizeof(seen) / sizeof(seen[0])) {
			seen[nseen].f = _shape.pixel_format; seen[nseen].tw = _shape.width;
			seen[nseen].th = _shape.height; seen[nseen].ox = origin[0];
			seen[nseen].oy = origin[1]; seen[nseen].w = size[0]; seen[nseen].h = size[1];
			seen[nseen].l = (unsigned)level; seen[nseen].s = (unsigned)slice;
			seen[nseen].st = stride;
			nseen++;
			rw_print("B2L PUT: level %u slice %u %ux%u at (%u,%u) of %ux%u format %u, "
				 "%zu bytes a row (a row needs %zu%s), %u%% non-zero\n",
				 (unsigned)level, (unsigned)slice, size[0], size[1], origin[0],
				 origin[1], _shape.width, _shape.height, _shape.pixel_format,
				 stride, least, bpp == 0 ? ", format unknown" : "",
				 percent);
			/* B2L (B1L-0139): tag uploads that target an icon-snapshot-sized texture. */
			if (_shape.width == 240 && _shape.height == 240) {
				rw_print("B2L ICON: upload to 240x240 texture format %u, %u%% non-zero\n",
					 _shape.pixel_format, percent);
			}
		}
		if ((written & (written - 1)) == 0) {
			rw_print("B2L PUT: %u regions written so far\n", written);
		}
	}
	if (mesa.texture_write(_texture, (unsigned)level, (unsigned)slice, origin, size, bytes,
			       stride, why, sizeof(why)) != 0) {
		rw_print("writing texels: %s\n", why);
	}
}

- (void)replaceRegion:(MTLRegion)region
	  mipmapLevel:(NSUInteger)level
	    withBytes:(const void *)bytes
	  bytesPerRow:(NSUInteger)stride
{
	[self replaceRegion:region mipmapLevel:level slice:0 withBytes:bytes bytesPerRow:stride
	      bytesPerImage:0];
}

- (void)getBytes:(void *)bytes
     bytesPerRow:(NSUInteger)stride
   bytesPerImage:(NSUInteger)image
      fromRegion:(MTLRegion)region
     mipmapLevel:(NSUInteger)level
	   slice:(NSUInteger)slice
{
	B2L_MESA_SCOPE();   /* B2L (B1L-0259) */
	char why[256] = { 0 };
	unsigned origin[3] = { (unsigned)region.origin.x, (unsigned)region.origin.y,
			       (unsigned)region.origin.z };
	unsigned size[3] = { (unsigned)region.size.width, (unsigned)region.size.height,
			     (unsigned)region.size.depth };

	(void)image;
	unsigned xr = b2l_xr_bytes(_shape.pixel_format);   /* B2L */
	size_t row = (size_t)size[0] * 4;
	uint8_t *eight = xr && bytes && stride >= (size_t)size[0] * xr ? malloc(row * size[1]) : NULL;

	if ((xr && !eight) ||
	    mesa.texture_read(_texture, (unsigned)level, (unsigned)slice, origin, size, eight ? eight : bytes,
			      eight ? row : stride, why, sizeof(why)) != 0) {
		rw_print("reading texels: %s\n", why);
	} else if (eight) {
		for (unsigned y = 0; y < size[1]; y++)
			b2l_xr_from_bgra8((uint8_t *)bytes + y * stride, eight + y * row, size[0], xr);
	}
	free(eight);
	b2l_rd_get++;   /* B1L-0325 */
	b2l_rd_w = size[0]; b2l_rd_h = size[1]; b2l_rd_fmt = _shape.pixel_format;
	if (bytes != NULL)
		memcpy(b2l_rd_first, bytes, MIN(sizeof(b2l_rd_first), (size_t)stride));
}

- (void)getBytes:(void *)bytes
     bytesPerRow:(NSUInteger)stride
      fromRegion:(MTLRegion)region
     mipmapLevel:(NSUInteger)level
{
	[self getBytes:bytes bytesPerRow:stride bytesPerImage:0 fromRegion:region
	   mipmapLevel:level slice:0];
}

- (BOOL)hakiosReadDepth:(float *)depth
		 stencil:(uint8_t *)stencil
	      fromRegion:(MTLRegion)region
{
	B2L_MESA_SCOPE();   /* B2L (B1L-0259) */
	char why[256] = { 0 };
	unsigned origin[3] = { (unsigned)region.origin.x, (unsigned)region.origin.y,
			       (unsigned)region.origin.z };
	unsigned size[3] = { (unsigned)region.size.width, (unsigned)region.size.height,
			     (unsigned)region.size.depth };

	if (mesa.depth_read == NULL) {
		rw_print("this compiler library has no rwa_depth_read, so it is "
		         "older than this driver and cannot say what a depth buffer holds\n");
		return NO;
	}
	if (mesa.depth_read(_texture, 0, 0, origin, size, depth, stencil, why,
			    sizeof(why)) != 0) {
		rw_print("reading the depth of a texture: %s\n", why);
		return NO;
	}
	return YES;
}

/* A view of a texture is another texture over the same memory, and the compiler library has
 * no call for that yet; nil is the honest answer, and it is better than a view that aliases
 * nothing. */
- (id)newTextureViewWithPixelFormat:(NSUInteger)format
{
	/* B2L (B1L-0104): the whole texture, in another format */
	return [self newTextureViewWithPixelFormat:format textureType:_shape.type
					    levels:NSMakeRange(0, _shape.mip_levels ? _shape.mip_levels : 1)
					    slices:NSMakeRange(0, _shape.array_length ? _shape.array_length : 1)];
}

/*
 * THE REST OF WHAT <MTLTexture>, <MTLTextureSPI>, <MTLResource> AND <MTLResourceSPI>
 * REQUIRE: 27 methods with no answer anywhere in this chain before this section. The same
 * three kinds as everywhere else -- served, true by construction, or refused out loud.
 *
 * The two view calls are the only ones here that hand nothing back, and they say so: a view
 * is a second texture over the first one's memory, and rwa has no call that makes one. A
 * view that aliased nothing would be found much later, by a picture that did not change.
 */
- (id)newTextureViewWithPixelFormat:(NSUInteger)format
			textureType:(NSUInteger)type
			     levels:(NSRange)levels
			     slices:(NSRange)slices
{
	B2L_MESA_SCOPE();   /* B2L (B1L-0259) */
	/* B2L (B1L-0104): a view of the whole texture in another pixel format of the same block size -- what
	 * QuartzCore asks (compute_average_luma's source).
	 * B2L (B1L-0123): and of some levels or slices, which the blur and Liquid Glass passes draw into and sample (they
	 * were nil until here, and those passes drew nowhere). A view of another type is served between the 2D family
	 * (one slice of an array, one face of a cube, as 2D) and of one slice of a 1D array as 1D; other types are still nil, said. */
	unsigned levels_all = _shape.mip_levels ? _shape.mip_levels : 1;
	unsigned slices_all = _shape.array_length ? _shape.array_length : 1;
	BOOL whole = levels.location == 0 && levels.length == levels_all && slices.location == 0 &&
		     slices.length == slices_all && type == _shape.type;
	if (!whole && !B2L_PARTIAL_VIEWS) {   /* B2L (B1L-0125): off again, see the define */
		RW_ONCE("a texture view of some levels or slices is not served (B2L_PARTIAL_VIEWS 0); nil\n");
		return nil;
	}
	if (!whole) {
		BOOL twoD = (type == MTLTextureType2D || type == MTLTextureType2DArray) &&
			    (_shape.type == MTLTextureType2D || _shape.type == MTLTextureType2DArray ||
			     _shape.type == MTLTextureTypeCube || _shape.type == MTLTextureTypeCubeArray);
		BOOL oneD = type == MTLTextureType1D && _shape.type == MTLTextureType1DArray && slices.length == 1;
		if (mesa.texture_view_range == NULL || !(type == _shape.type || twoD || oneD) || levels.length == 0 ||
		    slices.length == 0) {
			RW_AGAIN("a texture view of type %lu of a type %u texture (levels %lu+%lu, slices %lu+%lu) is not "
				 "implemented; nil\n", (unsigned long)type, _shape.type, (unsigned long)levels.location,
				 (unsigned long)levels.length, (unsigned long)slices.location, (unsigned long)slices.length);
			return nil;
		}
		char why[512] = { 0 };
		struct rwa_texture *view = mesa.texture_view_range(_texture, (unsigned)format, (unsigned)levels.location,
								   (unsigned)levels.length, (unsigned)slices.location,
								   (unsigned)slices.length, why, sizeof(why));
		if (view == NULL) {
			RW_AGAIN("texture view refused: %s\n", why);
			return nil;
		}
		struct rwa_texture_shape shape = _shape;
		shape.pixel_format = (unsigned)format;
		shape.type = (unsigned)type;
		shape.width = MAX(_shape.width >> levels.location, 1u);
		if (_shape.height)
			shape.height = MAX(_shape.height >> levels.location, 1u);
		if (_shape.type == MTLTextureType3D)
			shape.depth = MAX(_shape.depth >> levels.location, 1u);
		shape.mip_levels = (unsigned)levels.length;
		shape.array_length = type == MTLTextureType2DArray || type == MTLTextureType1DArray ? (unsigned)slices.length : 1;
		HakiosMetalTexture *t = [[HakiosMetalTexture alloc] initWithHakiosDevice:_owner texture:view shape:&shape];
		if (t != nil) {
			objc_setAssociatedObject(t, &b2l_parent_key, self, OBJC_ASSOCIATION_RETAIN);
			if (_iosurface != NULL) {
				[t hakiosSetIOSurface:(void *)_iosurface plane:_iosurfacePlane];
			}
			if (_liveCopy) {
				[t hakiosInheritLiveCopyFrom:self];
			}
		}
		{
			static unsigned said;
			if (said < 8) {
				said++;
				rw_print("B2L VIEW: levels %lu+%lu slices %lu+%lu of a %ux%u (%u levels), format %lu\n",
					 (unsigned long)levels.location, (unsigned long)levels.length,
					 (unsigned long)slices.location, (unsigned long)slices.length, _shape.width,
					 _shape.height, levels_all, (unsigned long)format);
			}
		}
		return t;
	}
	if (mesa.texture_view == NULL) {
		RW_ONCE("a texture view without the library's rwa_texture_view is not implemented; nil\n");
		return nil;
	}
	char why[512] = { 0 };
	struct rwa_texture *view = mesa.texture_view(_texture, (unsigned)format, why, sizeof(why));
	if (view == NULL) {
		rw_print("texture view refused: %s\n", why);
		return nil;
	}
	struct rwa_texture_shape shape = _shape;
	shape.pixel_format = (unsigned)format;
	HakiosMetalTexture *t = [[HakiosMetalTexture alloc] initWithHakiosDevice:_owner texture:view shape:&shape];
	if (t != nil) {   /* B2L (B1L-0105): a view keeps its parent, and answers it */
		objc_setAssociatedObject(t, &b2l_parent_key, self, OBJC_ASSOCIATION_RETAIN);
		if (_liveCopy) {
			[t hakiosInheritLiveCopyFrom:self];
		}
	}
	if (t != nil && _iosurface != NULL) {
		[t hakiosSetIOSurface:(void *)_iosurface plane:_iosurfacePlane];
	}
	return t;
}
- (id)newTextureViewWithPixelFormat:(NSUInteger)format
			textureType:(NSUInteger)type
			     levels:(NSRange)levels
			     slices:(NSRange)slices
			    swizzle:(MTLTextureSwizzleChannels)swizzle
{
	id view = [self newTextureViewWithPixelFormat:format textureType:type levels:levels slices:slices];
	if ([view isKindOfClass:[HakiosMetalTexture class]])
		[(HakiosMetalTexture *)view hakiosSetSwizzle:swizzle];
	return view;
}
/* beyond2lte: for the shaders that sample this texture; passes draw into it as it is */
- (void)hakiosSetSwizzle:(MTLTextureSwizzleChannels)s
{
	const unsigned char channels[4] = { s.red, s.green, s.blue, s.alpha };

	_swizzle = s;
	_swizzled = s.red != MTLTextureSwizzleRed || s.green != MTLTextureSwizzleGreen ||
		    s.blue != MTLTextureSwizzleBlue || s.alpha != MTLTextureSwizzleAlpha;
	if (mesa.texture_set_swizzle != NULL) {
		mesa.texture_set_swizzle(_texture, channels);
	} else if (_swizzled) {
		RW_ONCE("a texture with another order of channels is drawn in the usual one: the compiler library is older\n");
	}
}
- (id)newSharedTextureHandle { return nil; }   /* nothing here is shared between processes */

/* Served out of the shape this texture was made with, which is the only place that
 * knowledge exists: a cube is six faces (MTLTextureTypeCube is 3, CubeArray is 4),
 * everything else is one. */
- (NSUInteger)numFaces
{
	return (_shape.type == 3 || _shape.type == 4) ? 6 : 1;
}
- (MTLTextureSwizzleChannels)swizzle
{
	if (_swizzled)
		return _swizzle;
	return MTLTextureSwizzleChannelsMake(MTLTextureSwizzleRed, MTLTextureSwizzleGreen,
					     MTLTextureSwizzleBlue, MTLTextureSwizzleAlpha);
}
- (unsigned int)swizzleKey { return 0; }   /* the key of "nothing is swizzled" */
/* Nothing here is a view, so every texture is its own root, and nil is what Apple's own
 * resource answers for one that was allocated rather than derived. */
- (id)rootResource { return nil; }

/*
 * True by construction, and each is a sentence about this driver rather than a shrug:
 *
 *   - nothing aliases: each texture is its own allocation of the compiler library's, there
 *     are no heaps, and -makeAliasable does nothing, so "does this overlap that" is NO for
 *     every pair, for certain;
 *   - nothing is compressed: the library allocates surfaces with no lossless-compression
 *     metadata, so there is no compression and nothing to feed back;
 *   - nothing is sparse: there is no tail, so its size and its first mipmap are zero;
 *   - nothing is a drawable: a texture of this driver never comes from a CAMetalLayer, it is
 *     the attachment a pass draws into and -getBytes: reads back;
 *   - nothing is purgeable or incomplete, for the reason written over the buffer's pair.
 */
- (BOOL)doesAliasResource:(id)resource { (void)resource; return NO; }
- (BOOL)doesAliasAnyResources:(const id *)resources count:(NSUInteger)count
{
	(void)resources; (void)count;
	return NO;
}
- (BOOL)doesAliasAllResources:(const id *)resources count:(NSUInteger)count
{
	(void)resources; (void)count;
	return NO;
}
- (BOOL)isCompressed             { return NO; }
- (NSInteger)compressionFeedback { return 0; }
- (BOOL)isSparse                 { return NO; }
- (NSUInteger)firstMipmapInTail  { return 0; }
- (NSUInteger)tailSizeInBytes    { return 0; }
- (BOOL)isShareable              { return NO; }
- (BOOL)isDrawable               { return NO; }
- (BOOL)isComplete               { return YES; }
- (void)waitUntilComplete        { }
- (BOOL)isPurgeable              { return NO; }
- (NSUInteger)protectionOptions  { return 0; }
- (NSUInteger)unfilteredResourceOptions { return [self resourceOptions]; }
/* Zero is "not rotated": this texture is not a rotated view of a display surface, which is
 * the only thing in Metal that sets this. */
- (NSUInteger)rotation { return 0; }
/*
 * The identifier an argument buffer would hold for this texture. This driver has no
 * argument buffers -- the device answers no to every tier of them -- and the compiler
 * library hands out no bindless handle, so there is no identifier to give; zero is the one
 * value that cannot be mistaken for a resource, and it is said once because a caller that
 * asks is a caller that was about to write it into a buffer a shader reads.
 */
- (MTLResourceID)gpuResourceID
{
	MTLResourceID resourceID = { 0 };

	RW_ONCE("a GPU resource ID was asked of a texture; this driver has no "
		"argument buffers and no bindless handles, so it answers zero\n");
	return resourceID;
}
- (NSUInteger)gpuHandle { return 0; }
/* Whose allocation this is for the kernel's accounting. We never tell the kernel, so the
 * true answer is this process until somebody says otherwise, and then it is what they said. */
- (int)responsibleProcess
{
	return _responsibleProcess != 0 ? _responsibleProcess : getpid();
}
- (void)setResponsibleProcess:(int)pid { _responsibleProcess = pid; }

@end

@implementation HakiosMetalSampler

- (instancetype)initWithHakiosDevice:(HakiosMetalDevice *)device
			      sampler:(struct rwa_sampler *)sampler
			   descriptor:(id)descriptor
{
	B2L_MESA_SCOPE();   /* B2L (B1L-0259) */
	/* the initialiser AGXA11FamilySampler sends to super; the descriptor is passed on
	 * because the base keeps it and the pipeline-state assertions taught us not to send
	 * nil to one of these */
	self = [super initWithDevice:device samplerDescriptor:descriptor];
	if (self == nil) {
		mesa.sampler_destroy(sampler);
		return nil;
	}
	_sampler = sampler;
	return self;
}

- (void)dealloc
{
	B2L_MESA_SCOPE();   /* B2L (B1L-0259) */
	if (_sampler != NULL) {
		mesa.sampler_destroy(_sampler);
	}
	[super dealloc];
}

- (struct rwa_sampler *)mesaSampler { return _sampler; }

@end

@implementation HakiosMetalDepthStencilState

- (instancetype)initWithHakiosDevice:(HakiosMetalDevice *)device
				state:(struct rwa_depth_stencil *)state
			   descriptor:(MTLDepthStencilDescriptor *)descriptor
{
	B2L_MESA_SCOPE();   /* B2L (B1L-0259) */
	/* The base class's own designated initialiser, which validates the descriptor,
	 * sends `init` to super and fills _device and _label (0x181a29b38). The descriptor
	 * is handed on for the same reason the sampler's is: the base reads it, and a nil
	 * there is reported by Apple's own validation. */
	self = [super initWithDevice:device depthStencilDescriptor:descriptor];
	if (self == nil) {
		mesa.depth_stencil_destroy(state);
		return nil;
	}
	_state = state;

	/*
	 * The four answers <MTLDepthStencilStateSPI> requires and the base class gives as
	 * NO (nil-stubs at 0x181b1b5e0 and its neighbours). They are the only methods of
	 * this object that are a statement about what it will do, so they are derived from
	 * the descriptor rather than left at a default that would be false for every state
	 * that writes anything.
	 *
	 * "Reads" means the test consults the buffer: MTLCompareFunctionAlways consults
	 * nothing, anything else does. For the stencil an operation other than Keep also
	 * reads it, because incrementing or inverting a value means fetching it first.
	 */
	MTLStencilDescriptor *faces[2] = { [descriptor frontFaceStencil],
					   [descriptor backFaceStencil] };

	_writesDepth = [descriptor isDepthWriteEnabled];
	_readsDepth = [descriptor depthCompareFunction] != MTLCompareFunctionAlways;
	for (unsigned i = 0; i < 2; i++) {
		MTLStencilDescriptor *f = faces[i];
		BOOL keeps;

		if (f == nil) {
			continue;   /* null_resettable, so this is Metal's default: no stencil */
		}
		keeps = [f stencilFailureOperation] == MTLStencilOperationKeep &&
			[f depthFailureOperation] == MTLStencilOperationKeep &&
			[f depthStencilPassOperation] == MTLStencilOperationKeep;
		if ([f stencilCompareFunction] != MTLCompareFunctionAlways || !keeps) {
			_readsStencil = YES;
		}
		if (!keeps && [f writeMask] != 0) {
			_writesStencil = YES;
		}
	}
	return self;
}

- (void)dealloc
{
	B2L_MESA_SCOPE();   /* B2L (B1L-0259) */
	if (_state != NULL) {
		mesa.depth_stencil_destroy(_state);
	}
	[super dealloc];
}

- (struct rwa_depth_stencil *)mesaDepthStencil { return _state; }

- (BOOL)readsDepth    { return _readsDepth; }
- (BOOL)writesDepth   { return _writesDepth; }
- (BOOL)readsStencil  { return _readsStencil; }
- (BOOL)writesStencil { return _writesStencil; }

@end

@implementation HakiosMetalComputePipeline

- (instancetype)initWithHakiosDevice:(HakiosMetalDevice *)device
			     compute:(struct rwa_compute *)compute
				info:(const struct rwa_compute_info *)info
			  descriptor:(id)descriptor
{
	B2L_MESA_SCOPE();   /* B2L (B1L-0259) */
	/* _MTLComputePipelineState's designated initialiser is the one AGX sends to super
	 * (0x2092477e0 -> 0x181a2e068). The descriptor must not be nil: the base asserts on
	 * that at its own line 1504, and the first version of this passed nil and was killed
	 * by it. */
	self = [super initWithDevice:device pipelineStateDescriptor:descriptor];
	if (self == nil) {
		mesa.compute_destroy(compute);
		return nil;
	}
	_owner = device;
	_compute = compute;
	_info = *info;
	/* and the same for a kernel with a set, for the same reason */
	if (_info.argbuf_mask != 0) {
		RW_ONCE("a compute pipeline declares argument buffers at Metal buffer indices "
			"%#x; their members are bound from what an MTLArgumentEncoder "
			"recorded\n", _info.argbuf_mask);
	}
	return self;
}

- (void)dealloc
{
	B2L_MESA_SCOPE();   /* B2L (B1L-0259) */
	if (_compute != NULL) {
		mesa.compute_destroy(_compute);
	}
	[super dealloc];
}

- (struct rwa_compute *)compute
{
	return _compute;
}

/* The three the base class answers with nothing at all (docs/metal.md 10.8), so they can
 * only come from whoever compiled the shader -- which is why the contract carries them. */
- (NSUInteger)maxTotalThreadsPerThreadgroup { return _info.max_threads_per_group; }
- (NSUInteger)threadExecutionWidth          { return _info.thread_execution_width; }
- (NSUInteger)staticThreadgroupMemoryLength { return _info.static_shared_bytes; }

- (id)device { return _owner; }

@end

@implementation HakiosMetalRenderPipeline

- (instancetype)initWithHakiosDevice:(HakiosMetalDevice *)device
			       render:(struct rwa_render *)render
				 info:(const struct rwa_render_info *)info
			   descriptor:(id)descriptor
{
	B2L_MESA_SCOPE();   /* B2L (B1L-0259) */
	/* the initialiser AGXA11FamilyRenderPipeline sends to super (0x181a294dc), and a real
	 * descriptor, for the reason the compute one learned at its own line 1504 */
	self = [super initWithDevice:device pipelineStateDescriptor:descriptor];
	if (self == nil) {
		mesa.render_destroy(render);
		return nil;
	}
	_owner = device;
	_render = render;
	_info = *info;
	{   /* B2L (B1L-0135): keep the fragment function's name for the per-pass inventory */
		id ff = [descriptor fragmentFunction];
		const char *nm = ff != nil ? [[ff name] UTF8String] : NULL;

		snprintf(_fragment_name, sizeof(_fragment_name), "%s", nm != NULL ? nm : "?");
	}
	if (strstr(_fragment_name, "glass") != NULL) {   /* B2L (B1L-0326, diagnostic): the Liquid Glass blend state */
		static int said;
		if (said < 24) {
			said++;
			char bl[240];
			size_t o = 0;
			for (unsigned i = 0; i < 3 && o < sizeof(bl); i++) {
				MTLRenderPipelineColorAttachmentDescriptor *ca = [[descriptor colorAttachments] objectAtIndexedSubscript:i];
				if (ca == nil || [ca pixelFormat] == 0)
					continue;
				o += (size_t)snprintf(bl + o, sizeof(bl) - o, " a%u f%lu blend %d rgb %lu/%lu op %lu alpha %lu/%lu op %lu mask 0x%lx",
				                      i, (unsigned long)[ca pixelFormat], [ca isBlendingEnabled] ? 1 : 0,
				                      (unsigned long)[ca sourceRGBBlendFactor], (unsigned long)[ca destinationRGBBlendFactor],
				                      (unsigned long)[ca rgbBlendOperation], (unsigned long)[ca sourceAlphaBlendFactor],
				                      (unsigned long)[ca destinationAlphaBlendFactor], (unsigned long)[ca alphaBlendOperation],
				                      (unsigned long)[ca writeMask]);
			}
			NSString *label = [descriptor label];
			b2l_say("B2L GLASSPIPE: %s %s:%s label %.120s", getprogname(), _fragment_name, bl,
			        label != nil ? [label UTF8String] : "(none)");
		}
	}
	{   /* B2L (B1L-0260, diagnostic) */
		id vf = [descriptor vertexFunction];
		const char *nm = vf != nil ? [[vf name] UTF8String] : NULL;

		snprintf(_vertex_name, sizeof(_vertex_name), "%s", nm != NULL ? nm : "?");
	}
	if (info->generated_vertex_stage) {
		rw_print("this pipeline's vertex stage was generated, so what it "
		         "draws is the fragment shader over the whole attachment\n");
	}
	/* The first pipeline of this process whose shaders declare an ARGUMENT BUFFER, named
	 * once: every measurement this port has of argument buffers is on the host, and this
	 * line is how a boot says a pipeline with a set was built at all. The indices matter
	 * because the draw binds nothing of that set out of the buffer table -- it binds what
	 * the encoder recorded for whatever buffer is bound there. */
	if (info->vertex_argbuf_mask != 0 || info->fragment_argbuf_mask != 0) {
		RW_ONCE("a render pipeline declares argument buffers: the vertex stage at "
			"Metal buffer indices %#x and the fragment stage at %#x. Their members "
			"are bound from what an MTLArgumentEncoder recorded, and a buffer "
			"bound there that nobody encoded is refused by name\n",
			info->vertex_argbuf_mask, info->fragment_argbuf_mask);
	}
	return self;
}

- (void)dealloc
{
	B2L_MESA_SCOPE();   /* B2L (B1L-0259) */
	if (_render != NULL) {
		mesa.render_destroy(_render);
	}
	[super dealloc];
}

- (struct rwa_render *)render { return _render; }
- (const char *)b2lFragmentName { return _fragment_name; }   /* B2L (B1L-0135) */
- (const char *)b2lVertexName { return _vertex_name; }       /* B2L (B1L-0260) */
- (BOOL)writesDepth           { return _info.fragment_writes_depth != 0; }
- (unsigned)vertexStreamMask  { return _info.vertex_stream_mask; }
- (unsigned)vertexStreamCount { return _info.vertex_streams; }
- (unsigned)vertexElementCount { return _info.vertex_attribute_count; }
- (unsigned)vertexElementAttribute:(unsigned)index
{
	unsigned n = sizeof(_info.vertex_attribute_index) /
		     sizeof(_info.vertex_attribute_index[0]);

	/* ~0u and not 0 for an index past the end: attribute 0 is a real answer, and a
	 * caller that asked for element 5 of a pipeline with two would otherwise read the
	 * mapping as if it had five. */
	return index < _info.vertex_attribute_count && index < n
	    ? _info.vertex_attribute_index[index] : ~0u;
}
- (id)device                  { return _owner; }

/* The base class answers this one with `mov x0, #0; ret` (0x181b0eee0), and a zero would read
 * as "no threads"; the number is the one the compiler library reports for a compiled stage. */
- (NSUInteger)maxTotalThreadsPerThreadgroup { return 1024; }
- (BOOL)threadgroupSizeMatchesTileSize      { return NO; }
- (NSUInteger)imageblockSampleLength        { return 0; }
- (NSUInteger)imageblockMemoryLengthForDimensions:(MTLSize)dimensions
{
	(void)dimensions;
	return 0;
}

/* The last two of <MTLRenderPipelineStateSPI> that nothing in this chain answered. Shader
 * debug information is what Metal's own debugger reads out of a pipeline built with it;
 * there is none here, and nil is the answer Apple's driver gives for a pipeline that was
 * built without it, so the caller already has this path. */
- (id)newVertexShaderDebugInfo   { return nil; }
- (id)newFragmentShaderDebugInfo { return nil; }

@end

/*
 * B2L (B1L-0112): a recorded piece of work keeps alive everything it names, as Metal does for a command buffer made with
 * retainedReferences:YES (the only kind this driver makes). Until here the fields were bare pointers: QuartzCore drops a
 * texture view, an autoreleased -setBytes: buffer or a one-pass sampler as soon as it has encoded with it, and -commit,
 * sometimes more than a second later when an app opens and shaders compile in between, then sent -mesaBuffer /
 * -mesaTexture to a freed object -- the objc_msgSend crash of B1L-0104 to B1L-0111, whose receiver never lay on the
 * command buffers' 0x300 grid and whose stack (walked by frame pointer, not by LR) sat in -commit's own frame.
 * Retained once, in -[HakiosMetalCommandBuffer recordWork:], the one door every draw, clear and dispatch goes through;
 * released when the command buffer drops its work.
 */
@implementation HakiosMetalWork {
	BOOL _hakiosRetained;
}

static void
hakios_work_each(HakiosMetalWork *w, void (*fn)(id))
{
	fn(w->pipeline);
	fn(w->render);
	for (unsigned i = 0; i < 8; i++)
		fn(w->color[i]);
	fn(w->depth);
	fn(w->depthStencilState);
	fn(w->indexBuffer);
	fn(w->visibilityBuffer);   /* beyond2lte */
	fn(w->blitSrc);   /* B2L (B1L-0122) */
	fn(w->blitDst);
	for (unsigned i = 0; i < RW_MAX_BUFFERS; i++) {
		fn(w->vertexBuffers[i]);
		fn(w->buffers[i]);
		fn(w->textures[i]);
		fn(w->samplers[i]);
	}
}

static void hakios_work_retain(id o)  { if (o != nil) [o retain]; }
static void hakios_work_release(id o) { if (o != nil) [o release]; }

- (void)hakiosRetainReferences
{
	if (_hakiosRetained)
		return;
	_hakiosRetained = YES;
	hakios_work_each(self, hakios_work_retain);
}

- (void)dealloc
{
	if (_hakiosRetained)
		hakios_work_each(self, hakios_work_release);
	[super dealloc];
}
@end

/*
 * THE SLOT EVERY COMMAND BUFFER TAKES FROM THE QUEUE, AND WHY IT HAS TO BE GIVEN BACK.
 *
 * -[_MTLCommandBuffer initWithQueue:retainedReferences:synchronousDebugMode:] -- the
 * designated initialiser this driver's command buffer calls, because docs/metal.md 10.13
 * says to call the real one -- does this, at 0x181a1ea14 and on:
 *
 *     ldr  x8, [x19, _MTLCommandBuffer._queue]
 *     ldr  x0, [x8, _MTLCommandQueue._commandBufferSemaphore]
 *     mov  x1, #-1                       ; DISPATCH_TIME_FOREVER
 *     bl   dispatch_semaphore_wait
 *
 * and just before it sets _MTLCommandBuffer._needsCommandBufferSemaphoreSignal to 1. The
 * semaphore is made in -[_MTLCommandQueue initWithDevice:descriptor:] (0x181a1d1fc), which
 * reads maxCommandBufferCount off the descriptor (0x181a1d268) and refuses zero; the
 * default for MTLCommandQueueDescriptor is 64. Every ivar name above is the cache's own
 * (`ipsw dyld a2s`: OBJC_IVAR_$__MTLCommandQueue._commandBufferSemaphore,
 * OBJC_IVAR_$__MTLCommandBuffer._needsCommandBufferSemaphoreSignal), not a guess.
 *
 * So each command buffer takes one of 64 slots AND OWES A SIGNAL -- that ivar is Apple's
 * own name for the debt. In Apple's driver something on the completion path pays it. This
 * driver has no completion path at all: it overrides -commit and -waitUntilCompleted and
 * never calls -enqueueCommandBuffer:, -commitCommandBuffer:wake: or any of the rest, so
 * nothing in Metal will ever pay it for us. The 65th -commandBuffer then waits for ever.
 *
 * MEASURED, not reasoned: logs/114823-run.log. A test that made 64 command buffers (one
 * per shader of an 8x8 mosaic) blocked on the 65th inside -[MTLCommandQueue commandBuffer]
 * and stayed blocked for four minutes, with a heartbeat thread proving the process alive.
 * It is not a test bug: an application makes a command buffer per frame, so this driver
 * would hang anything that drew for a couple of seconds.
 *
 * The debt is paid at -commit, and that is a choice with a reason. Metal holds the slot
 * until the buffer completes; here -commit IS the completion -- the recorded work runs
 * inside it and -waitUntilCompleted only fences -- so holding it any longer would throttle
 * an application for a wait this driver does not have. A buffer that is never committed
 * pays at -dealloc instead, which is the case Apple's flag exists for.
 *
 * Both are done through the runtime by ivar NAME, and a name that is not there is said out
 * loud rather than worked around: on an iOS whose Metal keeps this differently, the right
 * answer is to find out, not to run with a queue that silently blocks at 64.
 */
static dispatch_semaphore_t
hakios_queue_semaphore(id queue)
{
	static Ivar ivar;
	static BOOL looked;

	if (!looked) {
		Class base = objc_getClass("_MTLCommandQueue");

		looked = YES;
		ivar = base != Nil ? class_getInstanceVariable(base, "_commandBufferSemaphore")
				   : NULL;
		if (ivar == NULL) {
			rw_print("_MTLCommandQueue has no "
			         "_commandBufferSemaphore in this Metal, so the slot every "
			         "command buffer takes cannot be given back and this queue "
			         "will block on its maxCommandBufferCount'th buffer\n");
		}
	}
	return ivar != NULL ? (dispatch_semaphore_t)object_getIvar(queue, ivar) : nil;
}

/* Where a queue's completion queue lives: Apple's own _MTLCommandQueue._completionQueue,
 * found by NAME for the same reason the semaphore above is -- the base class already has
 * the getter for it, and a second copy in this file would mean a queue built from a
 * descriptor that carried one reading back as nil. A Metal without the ivar is said out
 * loud once and falls back to this driver's own field. */
static Ivar
hakios_completion_ivar(void)
{
	static Ivar ivar;
	static BOOL looked;

	if (!looked) {
		Class base = objc_getClass("_MTLCommandQueue");

		looked = YES;
		ivar = base != Nil ? class_getInstanceVariable(base, "_completionQueue") : NULL;
		if (ivar == NULL) {
			rw_print("_MTLCommandQueue has no _completionQueue in this "
			         "Metal, so -setCompletionQueue: keeps the queue in this driver's "
			         "own field instead of the one Apple's getter reads\n");
		}
	}
	return ivar;
}

/* Apple's own "this buffer still owes a signal" flag, cleared when we pay, so that its
 * bookkeeping and ours cannot disagree about a debt that has been settled. */
static void
hakios_clear_semaphore_debt(id commandBuffer)
{
	static Ivar ivar;
	static BOOL looked;

	if (!looked) {
		Class base = objc_getClass("_MTLCommandBuffer");

		looked = YES;
		ivar = base != Nil ?
		    class_getInstanceVariable(base, "_needsCommandBufferSemaphoreSignal") : NULL;
	}
	if (ivar != NULL) {
		*(unsigned char *)((char *)commandBuffer + ivar_getOffset(ivar)) = 0;
	}
}

@implementation HakiosMetalCommandQueue {
	HakiosMetalDevice *_owner;
	NSUInteger _outstanding;        /* buffers of this queue that still hold a slot */
	NSUInteger _made, _returned;
	/* What <MTLCommandQueueSPI> keeps about a queue and this driver cannot act on: the
	 * two priorities are remembered so that a caller reading back what it set is not
	 * lied to, and -setCompletionQueue: explains the third below. */
	NSUInteger _gpuPriority, _backgroundGPUPriority;
	dispatch_queue_t _completionQueue;   /* only used when Apple's own ivar is missing */
}

- (instancetype)initWithHakiosDevice:(HakiosMetalDevice *)device descriptor:(id)descriptor
{
	/* The initialiser IOGPUMetalCommandQueue itself sends to super (0x1ec16dabc). The
	 * descriptor is not optional: the base validates it at its own line 137 and the first
	 * version of this passed nil and was killed by that assertion. */
	self = [super initWithDevice:device descriptor:descriptor];
	if (self == nil) {
		return nil;
	}
	_owner = device;
	/* Said at birth and once: this number is how many command buffers may exist at a
	 * time before -commandBuffer blocks, and until this driver returned the slot it was
	 * also how many this process could ever make. */
	rw_print("this queue takes %lu command buffers at a time "
	         "(maxCommandBufferCount), and each one waits on the queue's semaphore in "
	         "-[_MTLCommandBuffer initWithQueue:...]; this driver gives the slot back at "
	         "-commit%s\n", (unsigned long)[self maxCommandBufferCount],
	         hakios_queue_semaphore(self) != nil ? "" :
	         ", EXCEPT that the semaphore was not found and it cannot");
	return self;
}

- (id)device { return _owner; }

/* What the queue itself thinks, for a test that wants the number rather than the
 * inference: how many command buffers of this queue still hold one of those slots. */
- (NSUInteger)hakiosOutstandingCommandBuffers { return _outstanding; }
- (NSUInteger)hakiosCommandBuffersMade        { return _made; }

- (void)hakiosTookSlot
{
	_outstanding++;
	_made++;
}

- (void)hakiosReturnedSlot
{
	if (_outstanding > 0) {
		_outstanding--;
	}
	_returned++;
}

- (id)commandBuffer
{
	return [[[HakiosMetalCommandBuffer alloc] initWithHakiosQueue:self] autorelease];
}

- (id)commandBufferWithUnretainedReferences
{
	return [self commandBuffer];
}

- (void)insertDebugCaptureBoundary { }

/*
 * THE TWO METHODS THE SYSTEM NAMED, AND WHAT THEY REALLY ARE.
 *
 * With metal=1 and launchd running, backboardd and mediaserverd sent this queue
 * -setGPUPriority: 58 times and -setCompletionQueue: 30 times in a hundred seconds, and
 * every one of them killed the daemon that sent it (logs/130132-run.log). Neither is in any
 * public header: both are required members of <MTLCommandQueueSPI>, which is declared in
 * AGXMetalA11.bundle and therefore does not exist in any process on this phone -- so
 * objc_getProtocol cannot be asked what this class owes, and the list was read out of the
 * cache instead (tools/metal/protometh.py, tools/metal/owes.py).
 *
 * -setGPUPriority: (B24@0:8Q16 -- NSUInteger in, BOOL out) is NOT bookkeeping.
 * -[IOGPUMetalCommandQueue setGPUPriority:] (0x1ec174cb8) calls _validateGPUPriority
 * (0x1ec178f74) and then -_setGPUPriority:backgroundPriority: (0x1ec178eec), which packs
 * the foreground and background numbers into a three-word request and hands it to the
 * kernel's own command-queue object (_IOGPUCommandQueueSetPriorityAndBackground); only if
 * the kernel accepts does it write the two ivars that -getGPUPriority reads back. So the
 * number is read by the GPU's scheduler, and the ivar is just a cache of what the scheduler
 * agreed to. The validation is worth copying exactly: anything above 5 is refused and 3 is
 * refused for a foreground queue -- "priority (%d) is not valid for foreground" is the
 * cache's own string -- and it only REPORTS, it does not stop the call, which is why
 * Apple's BOOL is the kernel's answer and not the validator's.
 *
 * This driver has one ring and one priority. Every command buffer goes to the kernel's
 * single msm ring in the order it was committed, and there is no second queue to be ahead
 * of; so there is nothing here to tell, and the honest answer is to remember the number,
 * report it back, and say once that it changes nothing.
 */
- (BOOL)setGPUPriority:(NSUInteger)priority
{
	if (priority > 5 || priority == 3) {
		RW_ONCE("GPU priority %lu is outside what Apple's own "
			"_validateGPUPriority allows (0..5, and 3 is the background-only "
			"one); it is remembered as asked, like Apple's own path, which "
			"reports such a value and carries on\n", (unsigned long)priority);
	}
	RW_ONCE("a GPU priority of %lu was asked for; this driver has one ring "
		"and one priority, so the number is remembered and reported back but nothing "
		"schedules by it\n", (unsigned long)priority);
	_gpuPriority = priority;
	return YES;
}

/* The offset is a place WITHIN a priority band (Apple's second argument is an unsigned
 * short, S24 in the encoding). With one ring there is no band to be placed in. */
- (BOOL)setGPUPriority:(NSUInteger)priority offset:(unsigned short)offset
{
	if (offset != 0) {
		RW_ONCE("a GPU priority offset of %u is ignored: this driver has "
			"one ring, so a place inside a priority band means nothing here\n",
			(unsigned)offset);
	}
	return [self setGPUPriority:priority];
}

/* The background priority is the one a queue gets while its process is not frontmost. Same
 * answer, kept separately so that the two reads do not lie about each other. */
- (BOOL)setBackgroundGPUPriority:(NSUInteger)priority
{
	RW_ONCE("a background GPU priority of %lu was asked for; remembered, "
		"not honoured, for the same reason as the foreground one\n",
		(unsigned long)priority);
	_backgroundGPUPriority = priority;
	return YES;
}

- (BOOL)setBackgroundGPUPriority:(NSUInteger)priority offset:(unsigned short)offset
{
	(void)offset;
	return [self setBackgroundGPUPriority:priority];
}

- (NSUInteger)getGPUPriority           { return _gpuPriority; }
- (NSUInteger)getBackgroundGPUPriority { return _backgroundGPUPriority; }

/*
 * -setCompletionQueue: (v24@0:8@16) names the dispatch queue on which this command queue
 * delivers what finishes. -[IOGPUMetalCommandQueue setCompletionQueue:] (0x1ec178e88)
 * releases the queue it held, retains the new one into _MTLCommandQueue._completionQueue --
 * the ivar the base class already has a getter for -- and re-targets the queue's own
 * dispatch source at it (0x1ec1765e8), so that every command buffer's completion handler
 * runs there instead of on whichever thread the kernel's notification arrived on. That is
 * exactly why backboardd sets one: a completion handler that runs on a daemon's render
 * thread is a completion handler that can stall a frame.
 *
 * So this one is SERVED, not declined: the queue is kept, and -[HakiosMetalCommandBuffer
 * commit] delivers the scheduled and completed handlers on it (see the note there -- before
 * this they ran inline, at the moment they were added, which is before the work they are
 * about). It is kept in Apple's ivar rather than in one of ours so that a queue built from
 * a descriptor that already carried a completion queue (there is a
 * -[MTLCommandQueueDescriptorInternal setCompletionQueue:]) reads back as what it is; the
 * retain is balanced by -[_MTLCommandQueue dealloc], the ivar's owner.
 */
- (void)setCompletionQueue:(dispatch_queue_t)queue
{
	Ivar ivar = hakios_completion_ivar();
	dispatch_queue_t held = ivar != NULL ?
	    (dispatch_queue_t)object_getIvar(self, ivar) : _completionQueue;

	if (held == queue) {
		return;
	}
	[queue retain];
	[held release];
	if (ivar != NULL) {
		object_setIvar(self, ivar, queue);
	} else {
		_completionQueue = queue;
	}
}

/* What this driver reads when it has something to deliver. Not an override of -completionQueue
 * (the base class's getter reads the same ivar): this is here for the Metal where that ivar
 * is not, so that one missing ivar does not quietly send every handler to the wrong thread. */
- (dispatch_queue_t)hakiosCompletionQueue
{
	Ivar ivar = hakios_completion_ivar();

	return ivar != NULL ? (dispatch_queue_t)object_getIvar(self, ivar) : _completionQueue;
}

- (void)dealloc
{
	/* Only the copy this driver keeps itself: the one in Apple's ivar belongs to
	 * -[_MTLCommandQueue dealloc], and releasing it twice would be worse than leaking
	 * one dispatch queue in the Metal where that dealloc does not. */
	[_completionQueue release];
	[super dealloc];
}

@end

/*
 * MTLCommandBufferStatus, AND WHAT A LOG FROM BEFORE THIS CHANGE SAYS.
 *
 * These are Metal's own numbers (MTLCommandBuffer.h): NotEnqueued 0, Enqueued 1, Committed 2,
 * Scheduled 3, Completed 4, Error 5. -[MTLCommandBuffer status] is how real code decides that a
 * buffer is done, so they are not cosmetic.
 *
 * Until 2026-10-21 this file answered 3 for committed, 4 for scheduled and 6 for completed -- and
 * 6 is not a status at all. Under those numbers an application comparing with
 * MTLCommandBufferStatusCompleted (4) saw completion the moment -commit returned, BEFORE the GPU
 * fence of -waitUntilCompleted was paid, and after the fence it saw a number Metal does not
 * define. Error was 5 by coincidence and has not moved.
 *
 * Every boot log under logs/ was written by the old numbering and none of them is going to be
 * regenerated, so those numbers have to be DATED rather than reinterpreted. That is what the
 * banner in -initWithHakiosQueue: below is for: it names the numbering of the log that carries
 * it, and it is printed out of these constants, so the line cannot drift from what -status
 * answers. A log without that line is older than this change, and in it "status 6" is this
 * completion, "status 4" is a buffer that was only submitted, and 2 and 3 do not occur at all.
 * That is the rule tools/air/metalcheck.py reads a log by, and the measurement that makes it
 * safe: over all 141 logs in logs/ the only statuses the test ever printed are 5 (128 times) and
 * 6 (990 times) -- never 4.
 *
 * One file more keys on the old numbers and is NOT part of this change: userland/src/
 * metal_drv_test.m compares [cmd status] with the literal 6 in five places (its lines 1200, 1526,
 * 2041, 2293, 2795) and prints the literal "status 6" in a sixth (2308). Until those move, a boot
 * with this driver has the test calling every completed buffer a failure: the sweep prints
 * "drvtest: drawall <name> status 4" with nothing after it and reads back no pixel, and the single
 * draw returns before its own readback. metalcheck.py names that shape when it sees it.
 */
enum {
	RW_CB_NOT_ENQUEUED = 0,
	RW_CB_ENQUEUED     = 1,
	RW_CB_COMMITTED    = 2,
	RW_CB_SCHEDULED    = 3,
	RW_CB_COMPLETED    = 4,
	RW_CB_ERROR        = 5,
};

/* B2L (B1L-0303, measure): where a command buffer's time under the Mesa lock goes, said every 10 s. Touched only
 * with the lock held (commit's work loop), so plain statics. */
enum { B2L_CT_BLIT, B2L_CT_CLEAR, B2L_CT_DRAW, B2L_CT_MESA_DRAW, B2L_CT_DISPATCH, B2L_CT_FLUSH, B2L_CT_N };
static uint64_t b2l_ct_ns[B2L_CT_N], b2l_ct_n[B2L_CT_N], b2l_ct_commits, b2l_ct_total, b2l_ct_max, b2l_ct_since;
static inline uint64_t b2l_ct_now(void) { return clock_gettime_nsec_np(CLOCK_UPTIME_RAW); }
static void
b2l_ct_add(unsigned k, uint64_t t0)
{
	b2l_ct_ns[k] += b2l_ct_now() - t0;
	b2l_ct_n[k]++;
}
static void
b2l_ct_commit(uint64_t t0)
{
	uint64_t now = b2l_ct_now(), d = now - t0;

	b2l_ct_commits++;
	b2l_ct_total += d;
	if (d > b2l_ct_max)
		b2l_ct_max = d;
	if (b2l_ct_since == 0)
		b2l_ct_since = now;
	if (now - b2l_ct_since < 10000000000ull)
		return;
	char line[400];
	int n = snprintf(line, sizeof(line), "B2L COMMIT: %s 10 s: %llu buffers %llu ms (longest %llu ms) | draws %llu %llu ms "
	                 "(Mesa draw %llu ms) | clears %llu %llu ms | blits %llu %llu ms | dispatches %llu %llu ms | flush %llu %llu ms",
	                 getprogname(), (unsigned long long)b2l_ct_commits, (unsigned long long)(b2l_ct_total / 1000000),
	                 (unsigned long long)(b2l_ct_max / 1000000),
	                 (unsigned long long)b2l_ct_n[B2L_CT_DRAW], (unsigned long long)(b2l_ct_ns[B2L_CT_DRAW] / 1000000),
	                 (unsigned long long)(b2l_ct_ns[B2L_CT_MESA_DRAW] / 1000000),
	                 (unsigned long long)b2l_ct_n[B2L_CT_CLEAR], (unsigned long long)(b2l_ct_ns[B2L_CT_CLEAR] / 1000000),
	                 (unsigned long long)b2l_ct_n[B2L_CT_BLIT], (unsigned long long)(b2l_ct_ns[B2L_CT_BLIT] / 1000000),
	                 (unsigned long long)b2l_ct_n[B2L_CT_DISPATCH], (unsigned long long)(b2l_ct_ns[B2L_CT_DISPATCH] / 1000000),
	                 (unsigned long long)b2l_ct_n[B2L_CT_FLUSH], (unsigned long long)(b2l_ct_ns[B2L_CT_FLUSH] / 1000000));
	(void)sysctlbyname("kern.hakios.say", NULL, NULL, line, (size_t)(n < (int)sizeof(line) ? n : (int)sizeof(line) - 1));
	memset(b2l_ct_ns, 0, sizeof(b2l_ct_ns));
	memset(b2l_ct_n, 0, sizeof(b2l_ct_n));
	b2l_ct_commits = b2l_ct_total = b2l_ct_max = 0;
	b2l_ct_since = now;
}

/* B2L (B1L-0298): Liquid Glass cost, said every 10 s whatever rw_print's cap: draws by kind and the size of their targets */
static void
b2l_lg_count(HakiosMetalWork *work)
{
	static uint64_t draws, glass, blur, glass_px, other_px, since;
	const char *nm = [work->render b2lFragmentName];
	id t = work->colorCount > 0 ? work->color[0] : nil;
	uint64_t px = t != nil ? (uint64_t)[t width] * [t height] : 0;
	uint64_t now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);

	__atomic_fetch_add(&draws, 1, __ATOMIC_RELAXED);
	if (strstr(nm, "glass") != NULL) {
		__atomic_fetch_add(&glass, 1, __ATOMIC_RELAXED);
		__atomic_fetch_add(&glass_px, px, __ATOMIC_RELAXED);
	} else if (strstr(nm, "blur") != NULL || strstr(nm, "downsample") != NULL) {
		__atomic_fetch_add(&blur, 1, __ATOMIC_RELAXED);
		__atomic_fetch_add(&glass_px, px, __ATOMIC_RELAXED);
	} else {
		__atomic_fetch_add(&other_px, px, __ATOMIC_RELAXED);
	}
	uint64_t was = __atomic_load_n(&since, __ATOMIC_RELAXED);
	if (was == 0) {
		__atomic_compare_exchange_n(&since, &was, now, false, __ATOMIC_RELAXED, __ATOMIC_RELAXED);
		return;
	}
	if (now - was < 10000000000ull ||
	    !__atomic_compare_exchange_n(&since, &was, now, false, __ATOMIC_RELAXED, __ATOMIC_RELAXED))
		return;
	char line[200];
	int n = snprintf(line, sizeof(line), "B2L LG: %s 10 s: %llu draws, %llu glass, %llu blur; targets %llu Mpx glass+blur, %llu Mpx other",
	                 getprogname(), (unsigned long long)__atomic_exchange_n(&draws, 0, __ATOMIC_RELAXED),
	                 (unsigned long long)__atomic_exchange_n(&glass, 0, __ATOMIC_RELAXED),
	                 (unsigned long long)__atomic_exchange_n(&blur, 0, __ATOMIC_RELAXED),
	                 (unsigned long long)(__atomic_exchange_n(&glass_px, 0, __ATOMIC_RELAXED) / 1000000),
	                 (unsigned long long)(__atomic_exchange_n(&other_px, 0, __ATOMIC_RELAXED) / 1000000));
	(void)sysctlbyname("kern.hakios.say", NULL, NULL, line, (size_t)(n < (int)sizeof(line) ? n : (int)sizeof(line) - 1));
}

static void
b2l_note_pass(HakiosMetalWork *work)
{
	static char seen[256][256];
	static unsigned nseen;
	char line[256];
	size_t off = 0;
	unsigned i, k;

	if (work == nil || work->render == nil) {
		return;
	}
	b2l_lg_count(work);   /* B2L (B1L-0298) */
	if (B2L_QUIET) {
		/* B2L (B1L-0384): not at every draw any more. Its snprintf, Objective-C calls and up to 256 strcmp ran in
		 * backboardd's display thread for each of ~5000 draws a second, and once its 256 kinds were seen, each
		 * new one was a printf + fflush to a stdout nobody reads (~2000 write calls a second, docs/gpu/ui-perf.md) */
		return;
	}
	line[0] = '\0';
	off += (size_t)snprintf(line + off, sizeof(line) - off, "B2L PASS: %s",
				[work->render b2lFragmentName]);
	for (i = 0; i < work->colorCount && i < 8 && off < sizeof(line); i++) {
		id t = work->color[i];

		if (t == nil) {
			continue;
		}
		off += (size_t)snprintf(line + off, sizeof(line) - off, " c%u %ux%u f%lu", i,
					(unsigned)[t width], (unsigned)[t height],
					(unsigned long)[t pixelFormat]);
	}
	for (i = 0; i < work->textureCount && i < 8 && off < sizeof(line); i++) {
		id t = work->textures[i];

		if (t == nil) {
			continue;
		}
		off += (size_t)snprintf(line + off, sizeof(line) - off, " t%u %ux%u f%lu", i,
					(unsigned)[t width], (unsigned)[t height],
					(unsigned long)[t pixelFormat]);
	}
	for (k = 0; k < nseen; k++) {
		if (strcmp(seen[k], line) == 0) {
			return;
		}
	}
	if (nseen < sizeof(seen) / sizeof(seen[0])) {
		snprintf(seen[nseen], sizeof(seen[nseen]), "%s", line);
		nseen++;
	}
	rw_print("%s\n", line);
}

/* B2L (B1L-0484): ONE SWEEP INSTEAD OF A TIMER PER COMMAND BUFFER. Every buffer used to arm two dispatch_after timers
 * on a global queue (30 s for "never committed", 2 s for the deferred release of B1L-0111): at 60 frames a second that
 * is ~120 timer wakeups and worker threads a second in backboardd, whose CPU time 0483 found two thirds in the kernel
 * (workq_kernreturn, mach_msg2). Both now go on one list swept once a second from one serial queue. The list holds a
 * reference to each entry, so a buffer is still let go no earlier than before (2 s / 30 s, rounded up to the sweep). */
static unsigned b2l_disp_waits, b2l_disp_late;   /* B2L (B1L-0486) */
static uint64_t b2l_disp_wait_ns;
/* B2L (B1L-0486): before any GPU work of this command buffer is submitted, wait until the panel no longer shows a
 * surface it draws into (kern.hakios.zc_busy, B2LFramebuffer.cpp). The flip itself no longer waits, so the caller has been
 * encoding this frame while the panel took the last one. 20 ms at most: a late panel tears rather than hangs. */
static void
b2l_wait_display(NSArray *works)
{
	static int mib[4];
	static size_t miblen;
	static int have = -1;
	uint32_t ids[16];
	unsigned nids = 0;

	if (have == 0) {
		return;
	}
	for (HakiosMetalWork *w in works) {
		for (unsigned i = 0; i <= w->colorCount && i < 9 && nids < 16; i++) {
			id t = i < w->colorCount ? w->color[i] : w->blitDst;
			if (t == nil || ![t isKindOfClass:[HakiosMetalTexture class]]) {
				continue;
			}
			id io = [t iosurface];
			if (io != nil) {
				ids[nids++] = IOSurfaceGetID((IOSurfaceRef)io);
			}
		}
	}
	if (nids == 0) {
		return;
	}
	if (have < 0) {
		miblen = 4;
		have = sysctlnametomib("kern.hakios.zc_busy", mib, &miblen) == 0;
		if (!have) {
			return;   /* an older kernel: its flips still wait for the panel */
		}
	}
	uint64_t t0 = 0;
	for (int k = 0; k < 80; k++) {
		uint32_t busy = 0;
		size_t len = sizeof(busy);
		if (sysctl(mib, (u_int)miblen, &busy, &len, NULL, 0) != 0 || busy == 0) {
			break;
		}
		BOOL hit = NO;
		for (unsigned i = 0; i < nids; i++) {
			hit |= ids[i] == busy;
		}
		if (!hit) {
			break;
		}
		if (t0 == 0) {
			t0 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
			b2l_disp_waits++;
		}
		if (k == 79) {
			b2l_disp_late++;
		}
		usleep(250);
	}
	if (t0 != 0) {
		b2l_disp_wait_ns += clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - t0;
	}
}

@interface HakiosMetalCommandBuffer (B2LSweep)
- (void)hakiosReturnSlot;
- (BOOL)b2lDroppedOn:(id)queue;
- (void)hakiosUnhold;
- (NSUInteger)b2lStatus;
@end
enum { B2L_SWEEP_RELEASE = 0, B2L_SWEEP_UNCOMMITTED = 1 };
static struct b2l_sweep_entry { id obj; uint64_t due; int kind; } *b2l_sweep_list;
static unsigned b2l_sweep_n, b2l_sweep_cap;
static pthread_mutex_t b2l_sweep_mu = PTHREAD_MUTEX_INITIALIZER;
static int b2l_sweep_armed;
static dispatch_queue_t b2l_sweep_queue;
static unsigned b2l_wake_commits, b2l_wake_waits, b2l_wake_delivers, b2l_wake_sweeps, b2l_wake_released;
static unsigned b2l_wake_signals;   /* B1L-0488: times the fence thread had to be woken (it was asleep) */
/* B1L-0488: ONE THREAD FOR THE FENCES, ALWAYS THERE. 0487's profile of backboardd: ~2800 samples of the kernel's
 * workqueue lock (workq_unpark_continue / park_and_unlock) -- every -commit's dispatch_async to the serial queue
 * "b2l.metal.completion" unparked a GCD thread that parked again after one fence. This thread stays: it takes every
 * waiting block in commit order, and is signalled only when it sleeps, so a burst of commits costs one wake-up. */
static pthread_mutex_t b2l_fw_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t b2l_fw_cv = PTHREAD_COND_INITIALIZER;
static NSMutableArray *b2l_fw_list;
static int b2l_fw_sleeping;
static void *
b2l_fw_main(void *arg)
{
	(void)arg;
	pthread_setname_np("b2l.metal.fences");
	for (;;) {
		pthread_mutex_lock(&b2l_fw_mu);
		while ([b2l_fw_list count] == 0) {
			b2l_fw_sleeping = 1;
			pthread_cond_wait(&b2l_fw_cv, &b2l_fw_mu);
			b2l_fw_sleeping = 0;
		}
		NSArray *todo = b2l_fw_list;
		b2l_fw_list = [[NSMutableArray alloc] init];
		pthread_mutex_unlock(&b2l_fw_mu);
		@autoreleasepool {
			for (dispatch_block_t b in todo)
				b();
		}
		[todo release];
	}
	return NULL;
}
static void
b2l_fw_add(dispatch_block_t b)
{
	static int started;   /* under b2l_fw_mu */
	pthread_mutex_lock(&b2l_fw_mu);
	if (!started) {
		pthread_attr_t a;
		pthread_t t;
		b2l_fw_list = [[NSMutableArray alloc] init];
		pthread_attr_init(&a);
		pthread_attr_setdetachstate(&a, PTHREAD_CREATE_DETACHED);
		pthread_attr_set_qos_class_np(&a, QOS_CLASS_USER_INTERACTIVE, 0);   /* as backboardd's display thread */
		started = pthread_create(&t, &a, b2l_fw_main, NULL) == 0 ? 1 : -1;
		pthread_attr_destroy(&a);
	}
	if (started < 0) {   /* no thread: the old serial queue */
		static dispatch_queue_t q;
		static dispatch_once_t qo;
		pthread_mutex_unlock(&b2l_fw_mu);
		dispatch_once(&qo, ^{ q = dispatch_queue_create("b2l.metal.completion", DISPATCH_QUEUE_SERIAL); });
		dispatch_async(q, b);
		return;
	}
	dispatch_block_t c = [b copy];
	[b2l_fw_list addObject:c];
	[c release];
	if (b2l_fw_sleeping) {
		b2l_wake_signals++;
		pthread_cond_signal(&b2l_fw_cv);
	}
	pthread_mutex_unlock(&b2l_fw_mu);
}
static uint64_t b2l_wake_said;
static void b2l_sweep_arm_locked(void);
static void
b2l_wake_say(uint64_t now)
{
	if (b2l_wake_said == 0) {
		b2l_wake_said = now;
		return;
	}
	if (now - b2l_wake_said < 10ull * NSEC_PER_SEC)
		return;
	char line[400];
	int n = snprintf(line, sizeof(line), "hakiosmetal[%s %d]: B2L WAKE: B1L-0484 10 s: %u commits, %u fence waits on "
			 "the completion queue, %u handler deliveries, %u sweeps, %u buffers let go, %u on the list; "
			 "B1L-0486 waits for the panel %u (%llu ms, %u over 20 ms); B1L-0488 fence thread woken %u",
			 getprogname(), getpid(), b2l_wake_commits, b2l_wake_waits, b2l_wake_delivers, b2l_wake_sweeps,
			 b2l_wake_released, b2l_sweep_n, b2l_disp_waits, (unsigned long long)(b2l_disp_wait_ns / 1000000),
			 b2l_disp_late, b2l_wake_signals);
	if (n > 0)
		(void)sysctlbyname("kern.hakios.say", NULL, NULL, line, (size_t)(n < (int)sizeof(line) ? n : (int)sizeof(line) - 1));
	b2l_wake_commits = b2l_wake_waits = b2l_wake_delivers = b2l_wake_sweeps = b2l_wake_released = 0;
	b2l_wake_signals = 0;
	b2l_disp_waits = b2l_disp_late = 0;
	b2l_disp_wait_ns = 0;
	b2l_wake_said = now;
}
static void
b2l_sweep_run(void)
{
	uint64_t now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
	id unhold[64], drop[256], dropped[64];
	unsigned nu = 0, nd = 0, ns = 0;

	pthread_mutex_lock(&b2l_sweep_mu);
	b2l_sweep_armed = 0;
	b2l_wake_sweeps++;
	unsigned w = 0;
	for (unsigned i = 0; i < b2l_sweep_n; i++) {
		struct b2l_sweep_entry e = b2l_sweep_list[i];
		BOOL committed = e.kind == B2L_SWEEP_UNCOMMITTED && [(HakiosMetalCommandBuffer *)e.obj b2lStatus] >= RW_CB_COMMITTED;
		if (nd < 256 && (committed || (e.due <= now && (e.kind == B2L_SWEEP_RELEASE || nu < 64)))) {
			if (e.kind == B2L_SWEEP_UNCOMMITTED && !committed)
				unhold[nu++] = e.obj;   /* still alive: the list's reference is dropped after the unhold */
			drop[nd++] = e.obj;
			continue;
		}
		if (e.kind == B2L_SWEEP_UNCOMMITTED && ns < 64 && [(HakiosMetalCommandBuffer *)e.obj b2lDroppedOn:nil])
			dropped[ns++] = [e.obj retain];   /* beyond2lte: see b2l_make_room */
		b2l_sweep_list[w++] = e;
	}
	b2l_sweep_n = w;
	b2l_wake_released += nd;
	b2l_wake_say(now);
	if (b2l_sweep_n)
		b2l_sweep_arm_locked();
	pthread_mutex_unlock(&b2l_sweep_mu);
	/* outside the lock: a release may dealloc, and an unhold adds to this list */
	for (unsigned i = 0; i < ns; i++) {
		[(HakiosMetalCommandBuffer *)dropped[i] hakiosReturnSlot];
		[dropped[i] release];
	}
	for (unsigned i = 0; i < nu; i++) {
		[(HakiosMetalCommandBuffer *)unhold[i] hakiosReturnSlot];
		[(HakiosMetalCommandBuffer *)unhold[i] hakiosUnhold];
	}
	for (unsigned i = 0; i < nd; i++)
		[drop[i] release];
}
static void
b2l_sweep_arm_locked(void)
{
	if (b2l_sweep_armed)
		return;
	b2l_sweep_armed = 1;
	if (b2l_sweep_queue == NULL)
		b2l_sweep_queue = dispatch_queue_create("b2l.metal.sweep", DISPATCH_QUEUE_SERIAL);
	dispatch_after(dispatch_time(DISPATCH_TIME_NOW, NSEC_PER_SEC), b2l_sweep_queue, ^{ b2l_sweep_run(); });
}
/* takes over the caller's reference to obj */
static void
b2l_sweep_add(id obj, uint64_t after_ns, int kind)
{
	pthread_mutex_lock(&b2l_sweep_mu);
	if (b2l_sweep_n == b2l_sweep_cap) {
		unsigned cap = b2l_sweep_cap ? b2l_sweep_cap * 2 : 256;
		void *grown = realloc(b2l_sweep_list, cap * sizeof(*b2l_sweep_list));
		if (grown == NULL) {
			pthread_mutex_unlock(&b2l_sweep_mu);
			/* out of memory: the old per-buffer timer, which needs no list */
			dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)after_ns), dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
				if (kind == B2L_SWEEP_UNCOMMITTED && [(HakiosMetalCommandBuffer *)obj b2lStatus] < RW_CB_COMMITTED) {
					[(HakiosMetalCommandBuffer *)obj hakiosReturnSlot];
					[(HakiosMetalCommandBuffer *)obj hakiosUnhold];
				}
				[obj release];
			});
			return;
		}
		b2l_sweep_list = grown;
		b2l_sweep_cap = cap;
	}
	b2l_sweep_list[b2l_sweep_n++] = (struct b2l_sweep_entry){ obj, clock_gettime_nsec_np(CLOCK_UPTIME_RAW) + after_ns, kind };
	b2l_sweep_arm_locked();
	pthread_mutex_unlock(&b2l_sweep_mu);
}
/* beyond2lte: a buffer made and dropped is held for 30 s (B1L-0107), and kept its queue slot as long. Health asks for a
 * command buffer before it looks whether there is anything to draw: after 64 such frames its main thread waited in
 * -commandBuffer, and FrontBoard killed the app. Metal frees such a buffer, and its slot, at once. Here the buffer stays
 * held, for a late -commit, and only the slot goes back: when the queue has none left (here), and with every sweep, for
 * a thread that is waiting already. A buffer that gave its slot back can still be committed. */
static void
b2l_make_room(id queue)
{
	dispatch_semaphore_t semaphore = hakios_queue_semaphore(queue);
	id dropped[64];
	unsigned n = 0;

	if (semaphore == nil)
		return;
	if (dispatch_semaphore_wait(semaphore, DISPATCH_TIME_NOW) == 0) {
		dispatch_semaphore_signal(semaphore);
		return;
	}
	pthread_mutex_lock(&b2l_sweep_mu);
	for (unsigned i = 0; i < b2l_sweep_n && n < 64; i++)
		if (b2l_sweep_list[i].kind == B2L_SWEEP_UNCOMMITTED && [(HakiosMetalCommandBuffer *)b2l_sweep_list[i].obj b2lDroppedOn:queue])
			dropped[n++] = [b2l_sweep_list[i].obj retain];
	pthread_mutex_unlock(&b2l_sweep_mu);
	for (unsigned i = 0; i < n; i++) {
		[(HakiosMetalCommandBuffer *)dropped[i] hakiosReturnSlot];
		[dropped[i] release];
	}
}

@implementation HakiosMetalCommandBuffer {
	HakiosMetalCommandQueue *_queue;
	NSMutableArray *_work;
	NSError *_error;
	NSUInteger _status;
	BOOL _owesSlot;                 /* this buffer holds one of the queue's slots */
	NSMutableArray *_scheduled, *_completed;   /* handler blocks, copied to the heap */
	NSUInteger _protectionOptions;  /* what the window server asked for; see -setProtectionOptions: */
	void *_b2lFence;                /* B2L (B1L-0105): the fence of what -commit submitted, until waited for */
	BOOL _b2lHeld;                  /* B2L (B1L-0106): this driver holds a reference until the handlers are delivered */
	NSMutableArray *_b2lWriteBack;  /* B2L (B1L-0236): textures over buffers this buffer draws into */
	NSMutableArray *_b2lSignals;    /* B2L (B1L-0246): { event, value } set when this buffer completes */
	/* beyond2lte: the occlusion queries of the pass being run; see -b2lCollectVisibility */
	struct b2l_seen { void *query; HakiosMetalWork *work; } *_seen;
	unsigned _seenCount, _seenRoom;
}

/* B2L (B1L-0465): -[MPSCommandBufferImageCache initWithCommandBuffer:] returns nil unless the buffer
 * conformsToProtocol:@protocol(MTLCommandBuffer) (Guacamole NOTES 2026-11-09, their 0206), and MPSAutoCache then reads
 * through nil: WindowServer died in SkyLight desktop_window_effects_update after the macOS login. @protocol() and not
 * objc_getProtocol, which finds a protocol only once some loaded image registered it. */
+ (void)load
{
	Protocol *p = @protocol(MTLCommandBuffer);

	if (!class_conformsToProtocol(self, p) && !class_addProtocol(self, p)) {
		rw_print("class_addProtocol(MTLCommandBuffer) refused\n");
	}
}

/*
 * The window server sends this to every command buffer it makes, and until it was answered the
 * boot of 22 October 01:51 ended it 78 times with
 *
 *   NSInvalidArgumentException: -[HakiosMetalCommandBuffer setProtectionOptions:]:
 *   unrecognized selector sent to instance
 *
 * -- an uncaught Objective-C exception out of CA::WindowServer::IOMFBServer::thread_body, which
 * is terminate() and not a refusal we could read.
 *
 * It was missed by owes.py for a reason worth keeping: that tool counts what the PROTOCOLS
 * require, and this pair is declared on a CLASS -- IOGPUMetalCommandBuffer, whose own
 * _protectionOptions ivar it is. Our command buffer descends from _MTLCommandBuffer and not
 * from IOGPU's, so nothing in the chain answers it and nothing in the protocol lists says it is
 * missing. Every selector Apple's own counterpart class declares is a selector a caller may
 * send, and the protocols are only part of that list.
 *
 * The value is kept and not honoured. Protected content means memory the GPU can read and the
 * processor cannot, which this port has nothing to provide: a buffer of ours is ordinary memory
 * on both sides. So a non-zero request says so once rather than being refused -- the window
 * server asks for it on buffers that carry no protected content at all, and refusing would stop
 * a composite that is in no danger.
 */
- (void)setProtectionOptions:(NSUInteger)options
{
	if (options != 0 && _protectionOptions != options) {
		RW_ONCE("a command buffer was asked for protection options %lu, and this "
			"driver has no protected memory to give: the request is kept and not honoured, "
			"because nothing it would protect is protected here either\n",
			(unsigned long)options);
	}
	_protectionOptions = options;
}

- (NSUInteger)protectionOptions
{
	return _protectionOptions;
}

- (instancetype)initWithHakiosQueue:(HakiosMetalCommandQueue *)queue
{
	/* what IOGPUMetalCommandBuffer sends to super, retained references and no debug mode.
	 * THIS CALL BLOCKS when the queue's semaphore is empty -- see the long note above
	 * HakiosMetalCommandQueue -- so by the time it returns, a slot is held and owed. */
	b2l_make_room(queue);
	self = [super initWithQueue:queue retainedReferences:YES synchronousDebugMode:NO];
	if (self == nil) {
		return nil;
	}
	_queue = [queue retain];
	_work = [[NSMutableArray alloc] init];
	/* The numbering this log is written in, said once per process and printed out of the
	 * constants that answer -status: a log that does NOT carry this line was written before
	 * the numbers became Metal's, and says committed 3, scheduled 4, completed 6 (see the
	 * note above this class). */
	RW_ONCE("MTLCommandBufferStatus: committed %u, scheduled %u, completed %u, "
		"error %u -- Metal's own numbers; a log without this line was written by the old "
		"ones (committed 3, scheduled 4, completed 6)\n",
		(unsigned)RW_CB_COMMITTED, (unsigned)RW_CB_SCHEDULED,
		(unsigned)RW_CB_COMPLETED, (unsigned)RW_CB_ERROR);
	_status = RW_CB_ENQUEUED;   /* nothing is pending yet */
	_owesSlot = YES;
	[queue hakiosTookSlot];
	/* B2L (B1L-0107): held from its making, as Metal's queue holds what it hands out: QuartzCore's flush block still
	 * sent -commitAndWaitUntilSubmitted to a freed buffer at B1L-0106 -- one with no handler, which the hold of
	 * B1L-0106 never covered. Let go once its handlers are delivered after -commit, or after 30 s if it is never
	 * committed (a buffer made and dropped must not keep its queue slot for ever, or the queue would block). One
	 * second (B1L-0107) was too short: opening an app, QuartzCore commits more than a second after making the buffer
	 * (shaders compiled meanwhile), and the hold was gone just before. */
	[self hakiosHold];
	/* never committed after 30 s: its queue slot back first (idempotent), then the hold (B1L-0484: on the sweep list,
	 * which drops the entry as soon as the buffer is committed) */
	b2l_sweep_add([self retain], 30 * NSEC_PER_SEC, B2L_SWEEP_UNCOMMITTED);
	return self;
}

/*
 * Give the queue's slot back, exactly once. Called at the end of -commit, where this
 * driver's work is already done, and at -dealloc for a buffer that was never committed --
 * which is the case Apple's _needsCommandBufferSemaphoreSignal exists for and the one that
 * would otherwise lose a slot for the life of the process.
 */
- (void)hakiosReturnSlot
{
	dispatch_semaphore_t semaphore;

	if (!__atomic_exchange_n(&_owesSlot, NO, __ATOMIC_ACQ_REL)) {   /* beyond2lte: -commit and the sweep may both come */
		return;
	}
	hakios_clear_semaphore_debt(self);
	[_queue hakiosReturnedSlot];
	semaphore = hakios_queue_semaphore(_queue);
	if (semaphore != nil) {
		dispatch_semaphore_signal(semaphore);
	}
}

- (void)dealloc
{
	B2L_MESA_SCOPE();   /* B2L (B1L-0259) */
	if (_status != 4 || _b2lHeld) {   /* B2L (B1L-0109); beyond2lte: not the completed ones, they used up a process's lines */
		static unsigned said;
		if (said < 20) {
			said++;
			rw_print("B2L CB %p dealloc: status %lu held %d thread %p\n", self, (unsigned long)_status,
				 (int)_b2lHeld, (void *)pthread_self());
		}
	}
	if (_b2lFence != NULL && mesa.fence_release != NULL) {   /* B2L (B1L-0105) */
		mesa.fence_release([[_queue device] mesaDevice], _b2lFence);
		_b2lFence = NULL;
	}
	[self hakiosReturnSlot];
	[_b2lWriteBack release];   /* B2L (B1L-0236) */
	[_b2lSignals release];     /* B2L (B1L-0246) */
	[_work release];
	[_error release];
	[_scheduled release];
	[_completed release];
	[_queue release];
	[super dealloc];
}

- (id)device       { return [_queue device]; }
- (id)commandQueue { return _queue; }
- (NSUInteger)status { return _status; }
- (NSError *)error { return _error; }
- (BOOL)retainedReferences { return YES; }

- (id)computeCommandEncoder
{
	return [[[HakiosMetalComputeEncoder alloc] initWithHakiosCommandBuffer:self]
		   autorelease];
}

- (id)renderCommandEncoderWithDescriptor:(id)descriptor
{
	if (descriptor == nil) {
		rw_print("a render pass needs a descriptor\n");
		return nil;
	}
	return [[[HakiosMetalRenderEncoder alloc] initWithHakiosCommandBuffer:self
								    descriptor:descriptor]
		   autorelease];
}

- (id)parallelRenderCommandEncoderWithDescriptor:(id)descriptor
{
	(void)descriptor;
	return nil;   /* one encoder at a time here; a parallel pass needs the split */
}

/* The rest of what MTLCommandBuffer requires of a driver. Each declines rather than being
 * absent, for the reason the device's own 44 were answered: a missing selector aborts the
 * caller, and these are the four that were still missing. */
- (id)blitCommandEncoder   /* B2L (B1L-0122): it was nil, and every copy sent to it silently vanished */
{
	if (mesa.texture_copy == NULL) {
		RW_ONCE("a blit encoder needs rwa_texture_copy, and this compiler library does not have it\n");
		return nil;
	}
	return [[[HakiosMetalBlitEncoder alloc] initWithCommandBuffer:self] autorelease];
}
- (id)blitCommandEncoderWithDescriptor:(id)descriptor
{
	(void)descriptor;   /* sample buffer attachments: this device has no counters */
	return [self blitCommandEncoder];
}

/* B2L (B1L-0122): one recorded copy, run in order with the draws */
- (void)runBlit:(HakiosMetalWork *)work
{
	B2L_MESA_SCOPE();   /* B2L (B1L-0259) */
	char why[512] = { 0 };
	int rc = 0;

	switch (work->blitOp) {
	case 1: {   /* texture to texture */
		struct rwa_texture *src = [work->blitSrc mesaTexture], *dst = [work->blitDst mesaTexture];
		if (src == NULL || dst == NULL) {
			snprintf(why, sizeof(why), "a texture copy %s a texture of the compiler library (%s to %s)",
				 src == NULL && dst == NULL ? "between no" : "with no", object_getClassName(work->blitSrc),
				 object_getClassName(work->blitDst));
			rc = -1;
			break;
		}
		rc = mesa.texture_copy(src, work->blitSrcLevel, work->blitSrcSlice, work->blitSrcOrigin, work->blitSize,
				       dst, work->blitDstLevel, work->blitDstSlice, work->blitDstOrigin, why, sizeof(why));
		break;
	}
	case 2:   /* mipmaps */
		rc = mesa.texture_mipmaps != NULL ? mesa.texture_mipmaps([work->blitDst mesaTexture], why, sizeof(why)) : -1;
		break;
	case 3:   /* buffer to buffer */
		rc = mesa.buffer_copy != NULL ? mesa.buffer_copy([work->blitSrc mesaBuffer], work->blitSrcOffset,
								 [work->blitDst mesaBuffer], work->blitDstOffset,
								 work->blitLength, why, sizeof(why)) : -1;
		break;
	case 4:   /* fill */
		rc = mesa.buffer_fill != NULL ? mesa.buffer_fill([work->blitDst mesaBuffer], work->blitDstOffset,
								 work->blitLength, work->blitValue, why, sizeof(why)) : -1;
		break;
	case 5:     /* B2L (B1L-0243): buffer to texture, through the processor once the GPU work before it is done */
	case 6: {   /* texture to buffer, likewise */
		BOOL in = work->blitOp == 5;
		id buffer = in ? work->blitSrc : work->blitDst;
		id texture = in ? work->blitDst : work->blitSrc;
		struct rwa_texture *tx = [texture respondsToSelector:@selector(mesaTexture)] ? [texture mesaTexture] : NULL;
		char *bytes = (char *)[buffer contents];

		if (tx == NULL || bytes == NULL) {
			snprintf(why, sizeof(why), "a %s copy with no %s", in ? "buffer-to-texture" : "texture-to-buffer",
				 tx == NULL ? "texture of the compiler library" : "buffer contents");
			rc = -1;
			break;
		}
		if (mesa.finish != NULL && (rc = mesa.finish([[_queue device] mesaDevice], why, sizeof(why))) != 0) {
			break;
		}
		if (in) {
			if ([buffer respondsToSelector:@selector(hakiosSyncIn)]) {
				[buffer hakiosSyncIn];
			}
			rc = mesa.texture_write(tx, work->blitDstLevel, work->blitDstSlice, work->blitDstOrigin, work->blitSize,
						bytes + work->blitSrcOffset, work->blitRowBytes, why, sizeof(why));
		} else {
			rc = mesa.texture_read(tx, work->blitSrcLevel, work->blitSrcSlice, work->blitSrcOrigin, work->blitSize,
					       bytes + work->blitDstOffset, work->blitRowBytes, why, sizeof(why));
		}
		break;
	}
	}
	if (rc != 0) {
		RW_AGAIN("B2L BLIT: copy %u refused: %s\n", work->blitOp, why[0] ? why : "no library call for it");
	}
}
- (id)resourceStateCommandEncoder { return nil; }
- (id)accelerationStructureCommandEncoder { return nil; }
- (void)encodeSignalEvent:(id)event value:(uint64_t)value
{
	if (![event respondsToSelector:@selector(setSignaledValue:)]) {   /* B2L (B1L-0246): only our own events */
		return;
	}
	if (_b2lSignals == nil) {
		_b2lSignals = [[NSMutableArray alloc] init];
	}
	[_b2lSignals addObject:@[ event, @(value) ]];
}
- (void)encodeWaitForEvent:(id)event value:(uint64_t)value { (void)event; (void)value; }

- (id)computeCommandEncoderWithDispatchType:(NSUInteger)type
{
	(void)type;   /* serial and concurrent dispatch are the same here: one queue, in order */
	return [self computeCommandEncoder];
}

- (void)recordWork:(HakiosMetalWork *)work
{
	[work hakiosRetainReferences];   /* B2L (B1L-0112) */
	[_work addObject:work];
}

- (void)enqueue { }

/* Metal's own rule, kept: the recorded dispatches run here and not when they were encoded. */
- (void)commit
{
	char why[512] = { 0 };

	b2l_wake_commits++;   /* B1L-0484 diagnostic */
	b2l_wait_display(_work);   /* B2L (B1L-0486) */
	_status = RW_CB_COMMITTED;
	for (HakiosMetalWork *work in _work) {   /* B2L (B1L-0236): the targets that live over a buffer */
		/* B2L (B1L-0243): and no-copy buffers a copy or a fill writes into, so the caller's own bytes get it too.
		 * shortcut: copies only; a no-copy buffer a compute kernel writes is not sent back (sending every bound
		 * buffer back could overwrite what the caller wrote since); do it when a caller needs it. */
		if ((work->blitOp == 3 || work->blitOp == 4 || work->blitOp == 6) &&
		    [work->blitDst respondsToSelector:@selector(hakiosIsNoCopy)] && [work->blitDst hakiosIsNoCopy]) {
			if (_b2lWriteBack == nil) {
				_b2lWriteBack = [[NSMutableArray alloc] init];
			}
			if (![_b2lWriteBack containsObject:work->blitDst]) {
				[_b2lWriteBack addObject:work->blitDst];
			}
		}
		for (unsigned i = 0; !work->blitOp && i < work->colorCount && i < 8; i++) {
			id t = work->color[i];
			if ([t isKindOfClass:[HakiosMetalTexture class]] && [(HakiosMetalTexture *)t hakiosOverBuffer]) {
				if (_b2lWriteBack == nil) {
					_b2lWriteBack = [[NSMutableArray alloc] init];
				}
				if (![_b2lWriteBack containsObject:t]) {
					[_b2lWriteBack addObject:t];
				}
			}
		}
	}
	b2l_mesa_lock_timed("-[HakiosMetalCommandBuffer commit] work loop");   /* B2L (B1L-0259): released at done: */
	uint64_t b2l_ct0 = b2l_ct_now(), b2l_ct1;   /* B2L (B1L-0303) */
	for (HakiosMetalWork *work in _work) {
		if (_seenCount != 0 && work->render == nil)   /* beyond2lte: the pass is over, and this may read its results */
			[self b2lCollectVisibility];
		b2l_ct1 = b2l_ct_now();   /* B2L (B1L-0303) */
		if (work->blitOp) {   /* B2L (B1L-0122): a failed copy is said and the rest still runs */
			[self runBlit:work];
			b2l_ct_add(B2L_CT_BLIT, b2l_ct1);
			continue;
		}
		if (work->clearOnly) {
			BOOL ok = [self runClear:work why:why size:sizeof(why)];
			b2l_ct_add(B2L_CT_CLEAR, b2l_ct1);
			if (!ok) {
				[self b2lSkipped:nil];
			}
			[self b2lTrace:work];
			continue;
		}
		/* B1L-0456 (diagnostic): a solid fill (A2Xh, A2Xghc) on a big target -- the pixel at the middle of its first
		 * 4 vertices (vb1, 48 bytes each, float4 position at 0, half4 colour at 32) before and after the draw */
		uint32_t b2l_fill_pre = 0;
		unsigned b2l_fill_xy[2] = { 0, 0 };
		BOOL b2l_fill = NO;
		if (work->render != nil && work->colorCount && [work->color[0] pixelFormat] == 80 &&
		    [work->color[0] width] >= 1000 && work->vertexBufferCount > 1 &&
		    [work->vertexBuffers[1] respondsToSelector:@selector(contents)] && [work->vertexBuffers[1] contents] != NULL &&
		    [work->color[0] respondsToSelector:@selector(mesaTexture)] && [work->color[0] mesaTexture] != NULL &&
		    strcmp(getprogname(), "WindowServer") == 0) {
			static int fills;
			const char *fn = [work->render b2lFragmentName];
			if (fills < 40 && (strcmp(fn, "A2Xh") == 0 || strcmp(fn, "A2Xghc") == 0)) {
				const uint8_t *v = (const uint8_t *)[work->vertexBuffers[1] contents] + work->vertexBufferOffsets[1];
				float cx = 0, cy = 0;
				for (int k = 0; k < 4; k++) {
					const float *p = (const float *)(v + 48 * k);
					cx += p[0] / 4;
					cy += p[1] / 4;
				}
				unsigned w = (unsigned)[work->color[0] width], h = (unsigned)[work->color[0] height];
				if (cx >= 0 && cy >= 0 && cx < w && cy < h) {
					unsigned org[3] = { (unsigned)cx, (unsigned)cy, 0 }, sz[3] = { 1, 1, 1 };
					char pw[64];
					fills++;
					b2l_fill = YES;
					b2l_fill_xy[0] = org[0];
					b2l_fill_xy[1] = org[1];
					mesa.texture_read([work->color[0] mesaTexture], 0, 0, org, sz, &b2l_fill_pre, 4, pw, sizeof(pw));
					const uint16_t *c = (const uint16_t *)(v + 32);
					b2l_say("B2L FILL: %s on %p %ux%u, v0 %g,%g v2 %g,%g colour halves %04x %04x %04x %04x, "
					        "pixel %u,%u before %08x", fn, work->color[0], w, h, ((const float *)v)[0],
					        ((const float *)v)[1], ((const float *)(v + 96))[0], ((const float *)(v + 96))[1],
					        c[0], c[1], c[2], c[3], org[0], org[1], b2l_fill_pre);
				}
			}
		}
		if (work->render != nil) {
			BOOL ok = [self runDraw:work why:why size:sizeof(why)];
			if (b2l_fill) {   /* B1L-0456 */
				uint32_t px = 0;
				unsigned org[3] = { b2l_fill_xy[0], b2l_fill_xy[1], 0 }, sz[3] = { 1, 1, 1 };
				char pw[64];
				mesa.texture_read([work->color[0] mesaTexture], 0, 0, org, sz, &px, 4, pw, sizeof(pw));
				b2l_say("B2L FILL: after %08x", px);
			}
			b2l_ct_add(B2L_CT_DRAW, b2l_ct1);
			if (!ok) {
				[self b2lSkipped:work];
			}
			[self b2lTrace:work];
			{   /* B2L (B1L-0448, diagnostic): macOS's white screen. After a colour pass, 5 pixels of each texture it
			     * reads (t) and of each target (c): white before the pass, or made by it? 6 times each kind */
				const char *fn = [work->render b2lFragmentName];
				{   /* B1L-0452: the geometry of the wallpaper's draw (TimgA2Xh_Isrc) and of the fills (A2Xh) */
					static int geo[2];
					int g = strcmp(fn, "TimgA2Xh_Isrc") == 0 ? 0 : strcmp(fn, "A2Xh") == 0 ? 1 : -1;
					if (g >= 0 && geo[g] < 8 && strcmp(getprogname(), "WindowServer") == 0) {
						geo[g]++;
						b2l_say("B2L GEO: %s + %s prim %u start %u count %u index %s off %zu type %u base %d inst %u "
						        "viewport %d %.1f %.1f %.1f %.1f scissor %d %d %d %d %d c0 %ux%u",
						        [work->render b2lVertexName], fn, work->primitive, work->vertexStart, work->vertexCount,
						        work->indexBuffer ? "yes" : "no", work->indexBufferOffset, work->indexType,
						        work->baseVertex, work->instanceCount, (int)work->hasViewport, work->viewport[0],
						        work->viewport[1], work->viewport[2], work->viewport[3], (int)work->hasScissor,
						        work->scissor[0], work->scissor[1], work->scissor[2], work->scissor[3],
						        work->colorCount ? (unsigned)[work->color[0] width] : 0,
						        work->colorCount ? (unsigned)[work->color[0] height] : 0);
						for (unsigned i = 0; i < work->vertexBufferCount && i < RW_MAX_BUFFERS; i++) {
							id vb = work->vertexBuffers[i];
							b2l_say("B2L GEOVB: %s vb%u %s len %lu off %lu contents %p", fn, i,
							        vb ? object_getClassName(vb) : "nil",
							        vb && [vb respondsToSelector:@selector(length)] ? (unsigned long)[vb length] : 0,
							        (unsigned long)work->vertexBufferOffsets[i],
							        vb && [vb respondsToSelector:@selector(contents)] ? [vb contents] : NULL);   /* B1L-0453 */
							if (vb == nil || ![vb respondsToSelector:@selector(contents)] || [vb contents] == NULL)
								continue;
							NSUInteger off = work->vertexBufferOffsets[i], len = [vb length];
							NSUInteger nb = len > off ? MIN(len - off, (NSUInteger)128) : 0;
							const uint8_t *p = (const uint8_t *)[vb contents] + off;
							char hx[260];
							size_t o = 0;
							for (NSUInteger k = 0; k < nb && o + 3 < sizeof(hx); k++)
								o += (size_t)snprintf(hx + o, sizeof(hx) - o, "%02x", p[k]);
							hx[o] = 0;
							b2l_say("B2L GEOBUF: %s vb%u len %lu off %lu: %s", fn, i, (unsigned long)len,
							        (unsigned long)off, hx);
						}
						for (unsigned i = 0; i < work->samplerCount && i < RW_MAX_BUFFERS; i++)   /* B1L-0453 */
							if (work->samplers[i] != nil)
								b2l_say("B2L GEOSAMP: %s s%u %.400s", fn, i,
								        [[[work->samplers[i] description] stringByReplacingOccurrencesOfString:@"\n"
								                                                                    withString:@" "] UTF8String]);
						for (unsigned i = 0; i < work->count && i < RW_MAX_BUFFERS; i++) {   /* B1L-0453: fragment side */
							id fb = work->buffers[i];
							if (fb == nil || ![fb respondsToSelector:@selector(contents)] || [fb contents] == NULL)
								continue;
							const float *f = (const float *)((const uint8_t *)[fb contents] + work->bufferOffsets[i]);
							b2l_say("B2L GEOFB: %s fb%u off %lu: %g %g %g %g", fn, i, (unsigned long)work->bufferOffsets[i],
							        f[0], f[1], f[2], f[3]);
						}
						if (work->indexBuffer != nil && [work->indexBuffer respondsToSelector:@selector(contents)] &&
						    [work->indexBuffer contents] != NULL) {
							const uint8_t *p = (const uint8_t *)[work->indexBuffer contents] + work->indexBufferOffset;
							char hx[80];
							size_t o = 0;
							for (unsigned k = 0; k < 24 && o + 3 < sizeof(hx); k++)
								o += (size_t)snprintf(hx + o, sizeof(hx) - o, "%02x", p[k]);
							b2l_say("B2L GEOIDX: %s %s", fn, hx);
						}
					}
				}
				if (strcmp(getprogname(), "WindowServer") == 0) {
					/* B1L-0455: on demand (/private/tmp/b2l-dump-now, looked for every 100 draws), the target of each of
					 * the next 60 draws, a quarter size (whole below 512), as /private/tmp/b2l-d-NNN.ppm */
					static unsigned draws, left, seq;
					static struct stat last;   /* B1L-0456: a root-owned file cannot be unlinked here; once per file */
					struct stat now;
					if (left == 0 && ++draws % 100 == 0 && stat("/private/tmp/b2l-dump-now", &now) == 0 &&
					    (now.st_ino != last.st_ino || now.st_mtimespec.tv_sec != last.st_mtimespec.tv_sec)) {
						last = now;
						unlink("/private/tmp/b2l-dump-now");
						left = 60;
						b2l_say("B2L DRAWDUMP: armed at draw %u", draws);
					}
					id t = left && work->colorCount ? work->color[0] : nil;
					if (t != nil && [t respondsToSelector:@selector(mesaTexture)] && [t mesaTexture] != NULL &&
					    [t pixelFormat] == 80) {
						unsigned w = (unsigned)[t width], h = (unsigned)[t height], k = w > 512 || h > 512 ? 4 : 1;
						uint8_t *all = malloc((size_t)w * h * 4), *out = malloc((size_t)(w / k) * (h / k) * 3);
						unsigned org[3] = { 0, 0, 0 }, sz[3] = { w, h, 1 };
						char pw[128] = { 0 }, path[128];
						left--;
						seq++;
						if (all != NULL && out != NULL &&
						    mesa.texture_read([t mesaTexture], 0, 0, org, sz, all, w * 4, pw, sizeof(pw)) == 0) {
							for (unsigned y = 0; y < h / k; y++)
								for (unsigned x = 0; x < w / k; x++) {
									const uint8_t *q = all + ((size_t)y * k * w + x * k) * 4;
									uint8_t *o = out + ((size_t)y * (w / k) + x) * 3;
									o[0] = q[2]; o[1] = q[1]; o[2] = q[0];
								}
							snprintf(path, sizeof(path), "/private/tmp/b2l-d-%03u.ppm", seq);
							FILE *f = fopen(path, "wb");
							if (f) {
								fprintf(f, "P6\n%u %u\n255\n", w / k, h / k);
								fwrite(out, 1, (size_t)(w / k) * (h / k) * 3, f);
								fclose(f);
							}
							b2l_say("B2L DRAWDUMP: %03u %s c0 %p %ux%u t3 %p t0 %p -> %s", seq, fn, t, w, h,
							        work->textures[3], work->textures[0], f ? path : "failed");
						}
						free(all);
						free(out);
					}
				}
				if (strncmp(fn, "SimpleTexture", 13) == 0 && strcmp(getprogname(), "WindowServer") == 0) {
					/* B1L-0454: the whole picture the last pass puts on the panel (t0) and what it made (c0), a quarter
					 * size, as PPM files in /private/tmp, at a few of its calls */
					static int calls;
					calls++;
					if (calls == 1 || calls == 3 || calls == 10 || calls == 40 || calls == 150 || calls == 400) {
						for (int which = 0; which < 2; which++) {
							id t = which == 0 ? work->textures[0] : (work->colorCount ? work->color[0] : nil);
							if (t == nil || ![t respondsToSelector:@selector(mesaTexture)] || [t mesaTexture] == NULL ||
							    [t pixelFormat] != 80)
								continue;
							unsigned w = (unsigned)[t width], h = (unsigned)[t height];
							uint8_t *all = malloc((size_t)w * h * 4), *out = malloc((size_t)(w / 4) * (h / 4) * 3);
							unsigned org[3] = { 0, 0, 0 }, sz[3] = { w, h, 1 };
							char pw[128] = { 0 }, path[128];
							if (all != NULL && out != NULL &&
							    mesa.texture_read([t mesaTexture], 0, 0, org, sz, all, w * 4, pw, sizeof(pw)) == 0) {
								for (unsigned y = 0; y < h / 4; y++)
									for (unsigned x = 0; x < w / 4; x++) {
										const uint8_t *q = all + ((size_t)y * 4 * w + x * 4) * 4;
										uint8_t *o = out + ((size_t)y * (w / 4) + x) * 3;
										o[0] = q[2]; o[1] = q[1]; o[2] = q[0];   /* BGRA -> RGB */
									}
								snprintf(path, sizeof(path), "/private/tmp/b2l-%s-%03d.ppm", which ? "c0" : "t0", calls);
								FILE *f = fopen(path, "wb");
								if (f) {
									fprintf(f, "P6\n%u %u\n255\n", w / 4, h / 4);
									fwrite(out, 1, (size_t)(w / 4) * (h / 4) * 3, f);
									fclose(f);
								}
								b2l_say("B2L PICDUMP: %s %ux%u -> %s %s", which ? "c0" : "t0", w, h, path, f ? "written" : "failed");
							} else {
								b2l_say("B2L PICDUMP: %s %ux%u read failed: %s", which ? "c0" : "t0", w, h, pw);
							}
							free(all);
							free(out);
						}
					}
				}
				static int probed, seen;
				if (strcmp(getprogname(), "WindowServer") == 0 && probed < 60 && seen < 4000) {
					/* B1L-0451: only the draws where some pixel is neither black nor transparent */
					char lines[RW_MAX_BUFFERS + 8][240];
					unsigned nl = 0;
					BOOL odd = NO;
					seen++;
					for (unsigned k = 0; k < RW_MAX_BUFFERS + 8; k++) {
						BOOL tgt = k >= RW_MAX_BUFFERS;
						unsigned ix = tgt ? k - RW_MAX_BUFFERS : k;
						id t = tgt ? (ix < work->colorCount ? work->color[ix] : nil) : work->textures[ix];
						if (t == nil || ![t respondsToSelector:@selector(mesaTexture)] || [t mesaTexture] == NULL)
							continue;
						unsigned w = (unsigned)[t width], h = (unsigned)[t height];
						unsigned pts[5][2] = { { w / 2, h / 2 }, { w / 4, h / 4 }, { 3 * w / 4, h / 4 },
						                       { w / 4, 3 * h / 4 }, { 3 * w / 4, 3 * h / 4 } };
						char hx[200];
						size_t o = 0;
						unsigned bpp = [t pixelFormat] == 115 ? 8 : 4;
						for (unsigned q = 0; q < 5; q++) {
							uint8_t px[16] = { 0 };
							unsigned org[3] = { pts[q][0], pts[q][1], 0 }, sz[3] = { 1, 1, 1 };
							char pw[128] = { 0 };
							if (mesa.texture_read([t mesaTexture], 0, 0, org, sz, px, 16, pw, sizeof(pw)) != 0) {
								o += (size_t)snprintf(hx + o, sizeof(hx) - o, " ?");
								continue;
							}
							for (unsigned b = 0; b < bpp; b++) {
								/* black: all 0 but the alpha, 0 or 1.0 (ff, or 3c00 as a half) */
								BOOL alpha = bpp == 4 ? b == 3 : b >= 6;
								if (px[b] != 0 && !(alpha && (px[b] == 0xff || px[b] == 0x3c)))
									odd = YES;
							}
							o += (size_t)snprintf(hx + o, sizeof(hx) - o, " ");
							for (unsigned b = 0; b < bpp && o + 3 < sizeof(hx); b++)
								o += (size_t)snprintf(hx + o, sizeof(hx) - o, "%02x", px[b]);
						}
						if (nl < RW_MAX_BUFFERS + 8)
							snprintf(lines[nl++], sizeof(lines[0]), "%c%u %p %ux%u format %lu:%s", tgt ? 'c' : 't',
							         ix, t, w, h, (unsigned long)[t pixelFormat], hx);
					}
					if (odd) {
						probed++;
						b2l_say("B2L COLORDRAW: draw %d (logged %d) %s clears %d mask %x c0clear %.3f %.3f %.3f %.3f",
						        seen, probed, fn, (int)work->clears, work->clearMask, work->clearColors[0][0],
						        work->clearColors[0][1], work->clearColors[0][2], work->clearColors[0][3]);
						for (unsigned i = 0; i < nl; i++)
							b2l_say("B2L COLORPIX: %d %s %s", seen, fn, lines[i]);
					}
				}
			}
			continue;
		}
		struct rwa_buffer *buffers[RW_MAX_BUFFERS] = { NULL };
		struct rwa_texture *textures[RW_MAX_BUFFERS] = { NULL };
		struct rwa_sampler *samplers[RW_MAX_BUFFERS] = { NULL };
		/* Metal's one [[buffer(n)]] table, passed BOTH ways: `buffers` is what is
		 * bound at each index, `table` is the same thing with Metal's own offset
		 * beside it, and the library takes from each side what that side owns -- an
		 * argument buffer's encoding offset and a buffer argument's own offset come
		 * from the table, and which an index is nobody but the shader knows. */
		struct rwa_buffer_bind table[RW_MAX_BUFFERS] = { { NULL, 0 } };

		for (unsigned i = 0; i < work->count; i++) {
			buffers[i] = [work->buffers[i] mesaBuffer];
			table[i].buffer = buffers[i];
			table[i].offset = work->bufferOffsets[i];
			if (buffers[i] == NULL && work->buffers[i] != nil) {
				rw_print("buffer %u of this dispatch did not come "
				         "from the compiler library, so it cannot be bound\n", i);
			}
		}
		for (unsigned i = 0; i < work->textureCount; i++) {
			textures[i] = [work->textures[i] mesaTexture];
			if (textures[i] == NULL && work->textures[i] != nil) {   /* B2L (B1L-0093) */
				id t = work->textures[i];
				rw_print("texture %u of this dispatch is a %s with no texture of the compiler "
				         "library under it (pixel format %lu, %lux%lu, iosurface %p)\n", i,
				         object_getClassName(t),
				         [t respondsToSelector:@selector(pixelFormat)] ? (unsigned long)[t pixelFormat] : 0ul,
				         [t respondsToSelector:@selector(width)] ? (unsigned long)[t width] : 0ul,
				         [t respondsToSelector:@selector(height)] ? (unsigned long)[t height] : 0ul,
				         [t respondsToSelector:@selector(iosurface)] ? (void *)[t iosurface] : NULL);
			}
		}
		for (unsigned i = 0; i < work->samplerCount; i++) {
			samplers[i] = [work->samplers[i] mesaSampler];
		}
		struct rwa_bindings bindings = {
			.buffers = buffers, .buffer_count = work->count,
			.textures = textures, .texture_count = work->textureCount,
			.samplers = samplers, .sampler_count = work->samplerCount,
		};

		/* rwa_dispatch_buffers when the library has it, which is the same call with
		 * Metal's offsets passed as well; a library too old to have it is used
		 * through rwa_dispatch, and then a kernel with a set is refused by name
		 * there and every offset is read as zero -- which is what an older library
		 * did with one in any case, out loud. */
		if (mesa.set_threadgroup_memory != NULL)
			mesa.set_threadgroup_memory([work->pipeline compute], work->threadgroupBytes);
		int rc = work->threads[0] != 0
			    ? mesa.dispatch_threads([work->pipeline compute], &bindings,
						    table, work->count, work->threads,
						    work->size, why, sizeof(why))
			    : mesa.dispatch_buffers != NULL
			    ? mesa.dispatch_buffers([work->pipeline compute], &bindings,
						    table, work->count, work->groups,
						    work->size, why, sizeof(why))
			    : mesa.dispatch([work->pipeline compute], &bindings, work->groups,
					    work->size, why, sizeof(why));
		b2l_ct_add(B2L_CT_DISPATCH, b2l_ct1);   /* B2L (B1L-0303) */
		if (rc != 0) {
			rw_print("the dispatch failed: %s\n", why);
			/* beyond2lte: the rest still runs, as after a draw (-b2lSkipped:), but the buffer ends as failed:
			 * its caller may be waiting for numbers and has another way to get them */
			[_error release];
			_error = [[NSError errorWithDomain:@"HakiosMetal" code:2
						  userInfo:@{ NSLocalizedDescriptionKey:
							      [NSString stringWithUTF8String:why] }]
				     retain];
		}
	}
	/* B2L (B1L-0074): draws no longer wait one by one; what they recorded goes to the GPU now, and
	 * -waitUntilCompleted (or a completed handler) waits for all of it at once */
	if (_seenCount != 0)
		[self b2lCollectVisibility];   /* beyond2lte */
	b2l_ct1 = b2l_ct_now();   /* B2L (B1L-0303) */
	if (mesa.flush_fence != NULL && mesa.fence_wait != NULL && mesa.fence_release != NULL) {
		/* B2L (B1L-0105): this buffer's own fence, for -waitUntilCompleted and the completed handlers to wait
		 * for off this thread */
		_b2lFence = mesa.flush_fence([[_queue device] mesaDevice]);
	} else if (mesa.flush != NULL) {
		mesa.flush([[_queue device] mesaDevice]);
	}
	b2l_ct_add(B2L_CT_FLUSH, b2l_ct1);   /* B2L (B1L-0303) */
	/* submitted; the fence below is what makes it completed */
	_status = _error != nil ? RW_CB_ERROR : RW_CB_SCHEDULED;
	b2l_ct_commit(b2l_ct0);   /* B2L (B1L-0303) */
	b2l_mesa_release();   /* B2L (B1L-0259, 0267) */
	/* The queue's slot goes back here and on every way out of this method, a failed draw
	 * included: a buffer that errored is as finished as one that drew, and a slot kept
	 * because of an error would turn one bad draw into a queue that blocks for ever. */
	[self hakiosReturnSlot];
	/* and only then the handlers, so that a handler which makes the next command buffer
	 * is not waiting for a slot this one still holds */
	[self hakiosDeliverHandlers];
}

/* A draw, built out of what the encoder recorded. Separate from the dispatch loop because the
 * two have different bindings -- a draw has them per stage -- and folding them together would
 * mean a struct whose fields mean different things depending on a flag. */
- (BOOL)runClear:(HakiosMetalWork *)work why:(char *)why size:(size_t)size
{
	B2L_MESA_SCOPE();   /* B2L (B1L-0259) */
	/* B2L (B1L-0070): the load actions of a pass that has no draw */
	struct rwa_texture *color[8] = { NULL };

	if (mesa.render_clear == NULL) {
		snprintf(why, size, "a pass that only clears needs rwa_render_clear, and this compiler "
				    "library does not have it");
		[self failWith:why];
		return NO;
	}
	for (unsigned i = 0; i < work->colorCount; i++) {
		color[i] = [work->color[i] mesaTexture];
	}
	struct rwa_draw draw = {
		.color = color,
		.color_count = work->colorCount,
		.clear_color = work->clears ? work->clearColor : NULL,
		.b2l_clear_colors = &work->clearColors[0][0],   /* B2L (B1L-0129) */
		.b2l_clear_mask = work->clears ? work->clearMask : 0,
		.b2l_dontcare_mask = work->b2lDontCare,   /* B2L (B1L-0485) */
		.depth = [work->depth mesaTexture],
		.clear_depth = work->clearsDepth ? &work->clearDepth : NULL,
		.clear_stencil = work->clearsStencil ? &work->clearStencil : NULL,
	};
	if (mesa.render_clear([[_queue device] mesaDevice], &draw, why, size) != 0) {
		rw_print("the clear failed: %s\n", why);
		[self failWith:why];
		return NO;
	}
	return YES;
}

- (BOOL)runDraw:(HakiosMetalWork *)work why:(char *)why size:(size_t)size
{
	B2L_MESA_SCOPE();   /* B2L (B1L-0259) */
	struct rwa_texture *color[8] = { NULL };
	struct rwa_buffer *vertex_buffers[RW_MAX_BUFFERS] = { NULL };
	struct rwa_vertex_stream vertex_streams[RW_MAX_BUFFERS] = { { NULL, 0 } };
	struct rwa_buffer *fragment_buffers[RW_MAX_BUFFERS] = { NULL };
	struct rwa_texture *fragment_textures[RW_MAX_BUFFERS] = { NULL };
	struct rwa_sampler *fragment_samplers[RW_MAX_BUFFERS] = { NULL };
	/* and Metal's own table for each stage: the same entries as the arrays above with
	 * the OFFSET beside each, which rwa_bindings has nowhere to put. One array for
	 * both of the things an offset means -- which encoding of an argument buffer, and
	 * which block of a buffer argument -- because Metal has one call behind both. */
	struct rwa_buffer_bind vertex_table[RW_MAX_BUFFERS] = { { NULL, 0 } };
	struct rwa_buffer_bind fragment_table[RW_MAX_BUFFERS] = { { NULL, 0 } };

	if (mesa.render_draw == NULL) {
		snprintf(why, size, "this compiler library can compute but not yet draw");
		[self failWith:why];
		return NO;
	}
	for (unsigned i = 0; i < work->colorCount; i++) {
		color[i] = [work->color[i] mesaTexture];
	}
	/*
	 * Metal's one vertex buffer table, split in two by the pipeline's own mask: an index
	 * the vertex descriptor fetches attributes from is a STREAM, with its offset, and
	 * every other index is a [[buffer(n)]] ARGUMENT of the vertex stage. The library
	 * refuses a descriptor that claims an index the module also reads as a buffer
	 * (air_metal.h), so the two sets cannot overlap and this split cannot drop a
	 * binding.
	 *
	 * The offset is honoured on the stream side and still unimplemented on the argument
	 * side, and that asymmetry is said out loud rather than left in a comment: the
	 * library takes a stream's offset as Metal's own `offset:` and rwa_bindings has
	 * nowhere to put one.
	 */
	unsigned stream_mask = [work->render vertexStreamMask];

	for (unsigned i = 0; i < work->vertexBufferCount; i++) {
		/* Metal's own offset, for whichever of the other two things index i is: an
		 * argument buffer (which encoding to read) or a buffer argument (which
		 * block). The library takes it from here and judges it there, where the
		 * shader's own address space is in hand; a stream's offset is the stream
		 * array's below and an index is never both. */
		if (!(stream_mask & (1u << i))) {
			vertex_table[i].buffer = [work->vertexBuffers[i] mesaBuffer];
			vertex_table[i].offset = work->vertexBufferOffsets[i];
		}
		if (i < RWA_MAX_VERTEX_BUFFERS && (stream_mask & (1u << i))) {
			vertex_streams[i].buffer = [work->vertexBuffers[i] mesaBuffer];
			vertex_streams[i].offset = work->vertexBufferOffsets[i];
			if (work->vertexBuffers[i] != nil &&
			    vertex_streams[i].buffer == NULL) {
				snprintf(why, size, "the buffer bound as vertex stream %u did "
						    "not come from the compiler library, so "
						    "there is nothing to fetch vertices out "
						    "of", i);
				[self failWith:why];
				return NO;
			}
			continue;
		}
		vertex_buffers[i] = [work->vertexBuffers[i] mesaBuffer];
	}
	if ([work->render vertexStreamCount] > RW_MAX_BUFFERS) {
		snprintf(why, size, "this pipeline fetches from %u vertex stream slots and "
				    "this driver's table holds %u", [work->render
				    vertexStreamCount], RW_MAX_BUFFERS);
		[self failWith:why];
		return NO;
	}
	for (unsigned i = 0; i < work->count; i++) {
		fragment_buffers[i] = [work->buffers[i] mesaBuffer];
		fragment_table[i].buffer = fragment_buffers[i];
		fragment_table[i].offset = work->bufferOffsets[i];
		if (work->buffers[i] != nil && fragment_buffers[i] == NULL) {
			snprintf(why, size, "the buffer bound at fragment buffer index %u did "
					    "not come from the compiler library, so there is "
					    "nothing to bind", i);
			[self failWith:why];
			return NO;
		}
	}
	for (unsigned i = 0; i < work->textureCount; i++) {
		fragment_textures[i] = [work->textures[i] mesaTexture];
	}
	for (unsigned i = 0; i < work->samplerCount; i++) {
		fragment_samplers[i] = [work->samplers[i] mesaSampler];
	}
	struct rwa_draw draw = {
		.color = color,
		.color_count = work->colorCount,
		.clear_color = work->clears ? work->clearColor : NULL,
		.b2l_clear_colors = &work->clearColors[0][0],   /* B2L (B1L-0129) */
		.b2l_clear_mask = work->clears ? work->clearMask : 0,
		.b2l_dontcare_mask = work->b2lDontCare,   /* B2L (B1L-0485) */
		/* The depth attachment, its two load actions, the state that was bound and
		 * the depth range of the viewport -- which is where the quad's own depth
		 * comes from, the generated vertex stage putting every corner at clip z = 0
		 * (-setViewport: has the whole of it). Without a viewport the contract's
		 * default [0, 1] applies and the quad sits at 0, the near plane. */
		.depth = [work->depth mesaTexture],
		.clear_depth = work->clearsDepth ? &work->clearDepth : NULL,
		.clear_stencil = work->clearsStencil ? &work->clearStencil : NULL,
		.depth_stencil = [work->depthStencilState mesaDepthStencil],
		.stencil_reference = { work->stencilReference[0], work->stencilReference[1] },
		.b2l_blend_color = work->blendColor,   /* beyond2lte */
		.b2l_cull = work->cull,
		.b2l_winding = work->winding,
		.b2l_depth_clamp = work->depthClamp,
		.b2l_depth_bias = work->depthBias,
		.depth_range = work->hasDepthRange ? work->depthRange : NULL,
		.b2l_viewport = work->hasViewport ? work->viewport : NULL,   /* B2L (B1L-0099) */
		.b2l_scissor = work->hasScissor ? work->scissor : NULL,
		.vertex = { .buffers = vertex_buffers, .buffer_count = work->vertexBufferCount },
		/* and the streams the layout fetches from, at Metal's own indices with
		 * Metal's own offsets; the count is what the library needs covered, which
		 * is the highest index the pipeline fetches from plus one. */
		.vertex_streams = vertex_streams,
		.vertex_stream_count = [work->render vertexStreamCount],
		.fragment = {
			.buffers = fragment_buffers, .buffer_count = work->count,
			.textures = fragment_textures, .texture_count = work->textureCount,
			.samplers = fragment_samplers, .sampler_count = work->samplerCount,
		},
		.primitive = work->primitive,
		.vertex_start = work->vertexStart,
		.vertex_count = work->vertexCount,
		/* The index buffer, by the same rule as every other resource here: it has to
		 * be one of ours, because what the library needs is the Gallium resource
		 * behind it and a buffer from the kernel path (or from another driver) has
		 * none. -mesaBuffer is nil for such a buffer, and nil here would be a draw
		 * the library reads as non-indexed -- the vertices in the wrong order, which
		 * is the one outcome worse than an error. So it is caught where the mapping
		 * fails and not left to the library, which has no way to tell the two apart. */
		.index_buffer = [work->indexBuffer mesaBuffer],
		.index_type = work->indexType,
		.index_buffer_offset = work->indexBufferOffset,
		.base_vertex = work->baseVertex,
		.instance_count = work->instanceCount,
		.base_instance = work->baseInstance,
		/* Metal's own table for each stage, at Metal's own indices: the offsets the
		 * arrays above have nowhere to put. The library takes an argument buffer's
		 * whole binding from here and a buffer argument's offset only, so the two
		 * readings cannot disagree -- and where both name a buffer it checks that
		 * they name the same one. */
		.vertex_buffer_table = vertex_table,
		.vertex_buffer_table_count = work->vertexBufferCount,
		.fragment_buffer_table = fragment_table,
		.fragment_buffer_table_count = work->count,
	};

	if (work->indexBuffer != nil && draw.index_buffer == NULL) {
		snprintf(why, size, "the index buffer of this draw did not come from the "
		         "compiler library, so there is nothing to read the indices out of");
		[self failWith:why];
		return NO;
	}

	b2l_note_pass(work);   /* B2L (B1L-0135): which shader reads which format and size */
	uint64_t b2l_md0 = b2l_ct_now();   /* B2L (B1L-0303) */
	void *b2l_query = NULL;
	if (work->visibilityBuffer != nil && mesa.visibility_result != NULL) {   /* beyond2lte */
		if (_seenCount == _seenRoom) {
			unsigned room = _seenRoom ? _seenRoom * 2 : 16;
			struct b2l_seen *grown = realloc(_seen, room * sizeof(*grown));
			if (grown != NULL) {
				_seen = grown;
				_seenRoom = room;
			}
		}
		if (_seenCount < _seenRoom) {
			b2l_query = mesa.visibility_begin([[_queue device] mesaDevice], work->visibilityCounts);
			_seen[_seenCount++] = (struct b2l_seen){ b2l_query, work };
		}
	}
	int b2l_md_rc = mesa.render_draw([work->render render], &draw, why, size);
	if (b2l_query != NULL)
		mesa.visibility_end([[_queue device] mesaDevice], b2l_query);
	b2l_ct_add(B2L_CT_MESA_DRAW, b2l_md0);
	/* B2L (B1L-0329; off from 0334 for yellow corners; back in 0486 with panfrost_b2l_discard keeping the stores of a
	 * batch that holds an earlier pass too -- B1L-0332's case) */
	/* B1L-0487: off again -- 0486 brought the yellow back even with that guard; the cause is not the merged batch */
	if (0 && b2l_md_rc == 0 && mesa.texture_discard != NULL && (work->b2lDiscardMask || work->b2lDiscardDepth)) {
		for (unsigned i = 0; i < work->colorCount && i < 8; i++)
			if ((work->b2lDiscardMask & (1u << i)) && [work->color[i] isKindOfClass:[HakiosMetalTexture class]])
				b2l_txl_discarded += (uint64_t)mesa.texture_discard([(HakiosMetalTexture *)work->color[i] mesaTexture]);
		if (work->b2lDiscardDepth && [work->depth isKindOfClass:[HakiosMetalTexture class]])
			b2l_txl_discarded += (uint64_t)mesa.texture_discard([(HakiosMetalTexture *)work->depth mesaTexture]);
	}
	if (b2l_md_rc != 0) {
		rw_print("the draw failed: %s\n", why);
		[self failWith:why];
		return NO;
	}
	return YES;
}

/*
 * beyond2lte: the occlusion results of a pass, written where its draws said, before anything after the pass runs: ANGLE
 * adds them up in a compute pass of the same command buffer. shortcut: this waits for the GPU; let the GPU write them
 * (get_query_result_resource) if a page with many queries turns out slow.
 */
- (void)b2lCollectVisibility
{
	struct rwa_device *device = [[_queue device] mesaDevice];

	for (unsigned i = 0; i < _seenCount; i++) {   /* the draws of one offset add up */
		HakiosMetalWork *w = _seen[i].work;
		if (w->visibilityOffset + sizeof(uint64_t) <= [w->visibilityBuffer length])
			memset((char *)[w->visibilityBuffer contents] + w->visibilityOffset, 0, sizeof(uint64_t));
	}
	for (unsigned i = 0; i < _seenCount; i++) {
		HakiosMetalWork *w = _seen[i].work;
		uint64_t passed = mesa.visibility_result(device, _seen[i].query, w->visibilityCounts), sum;
		if (w->visibilityOffset + sizeof(uint64_t) > [w->visibilityBuffer length])
			continue;
		char *at = (char *)[w->visibilityBuffer contents] + w->visibilityOffset;
		memcpy(&sum, at, sizeof(sum));
		sum += passed;
		memcpy(at, &sum, sizeof(sum));
	}
	free(_seen);
	_seen = NULL;
	_seenCount = _seenRoom = 0;
}

/*
 * beyond2lte: a draw or clear the compiler library refused is left out, said in the log, and the rest of the command
 * buffer runs. Metal has no draw that fails; giving up the whole buffer turned one refused draw into an empty picture.
 * The first draw of a pass carries the pass's clears, so those still have to happen.
 */
- (void)b2lSkipped:(HakiosMetalWork *)work
{
	char why[512] = { 0 };

	if (work != nil && (work->clears || work->clearsDepth || work->clearsStencil)) {
		(void)[self runClear:work why:why size:sizeof(why)];
	}
	[_error release];
	_error = nil;
	_status = RW_CB_COMMITTED;
}

- (void)b2lTrace:(HakiosMetalWork *)work
{
#ifdef B2L_TRACE_PROG
	static unsigned n;
	char px[8 * 3 + 40] = "none", tx[4 * 48] = "", why[128];

	if (!b2l_tracing() || n >= 1500) {
		return;
	}
	n++;
	for (unsigned k = 0; k < 5; k++) {
		id t = k == 0 ? (work->colorCount ? work->color[0] : nil) : work->textures[k - 1];
		uint8_t b[16] = { 0 };
		if (t == nil || ![t respondsToSelector:@selector(mesaTexture)] || [t mesaTexture] == NULL ||
		    (k && work->vertexCount > 6)) {
			continue;
		}
		unsigned at[3] = { (unsigned)[t width] / 2, (unsigned)[t height] / 2, 0 }, one[3] = { 1, 1, 1 };
		const char *bad = mesa.texture_read([t mesaTexture], 0, 0, at, one, b, 16, why, sizeof(why)) != 0 ? "?" : "";
		if (k == 0) {
			snprintf(px, sizeof(px), "%s%02x%02x%02x%02x %02x%02x%02x%02x", bad, b[0], b[1], b[2], b[3], b[4], b[5], b[6], b[7]);
		} else {
			size_t o = strlen(tx);
			snprintf(tx + o, sizeof(tx) - o, " t%u %lux%lu f%lu %s%02x%02x%02x%02x%02x%02x%02x%02x", k - 1, (unsigned long)[t width],
				 (unsigned long)[t height], (unsigned long)[t pixelFormat], bad, b[0], b[1], b[2], b[3], b[4], b[5], b[6], b[7]);
		}
	}
	id c = work->colorCount ? work->color[0] : nil;
	rw_print("B2L TRACE %u: %s %s n %u x%u -> %p %lux%lu f%lu s%lu depth %p clr %d/%d mid %s%s\n", n,
		 work->render ? [work->render b2lVertexName] : "clear", work->render ? [work->render b2lFragmentName] : "", work->vertexCount,
		 work->instanceCount, c, (unsigned long)[c width], (unsigned long)[c height], (unsigned long)[c pixelFormat],
		 (unsigned long)[c sampleCount], work->depth, (int)work->clears, (int)work->clearsDepth, px, tx);
#else
	(void)work;
#endif
}

- (void)failWith:(const char *)reason
{
	_error = [[NSError errorWithDomain:@"HakiosMetal" code:4
				  userInfo:@{ NSLocalizedDescriptionKey:
					      [NSString stringWithUTF8String:reason] }] retain];
	_status = RW_CB_ERROR;
}

/* The fence is the whole point: a dispatch that the GPU does not finish must not read as a
 * result. air_run learned that the expensive way (docs/air.md section 5). */
- (void)waitUntilCompleted
{
	char why[512] = { 0 };

	if (_status == RW_CB_ERROR) {
		return;
	}
	@synchronized (self) {   /* B2L (B1L-0105): this buffer's fence, from any thread */
		if (_status == RW_CB_COMPLETED) {
			return;
		}
		if (_b2lFence != NULL) {
			struct rwa_device *dev = [[_queue device] mesaDevice];
			int failed = mesa.fence_wait(dev, _b2lFence, 2000000000ull);
			mesa.fence_release(dev, _b2lFence);
			_b2lFence = NULL;
			if (failed) {
				rw_print("THE GPU DID NOT FINISH a command buffer within two seconds\n");
				_error = [[NSError errorWithDomain:@"HakiosMetal" code:3
							  userInfo:@{ NSLocalizedDescriptionKey: @"the GPU did not finish within two seconds" }]
					     retain];
				_status = RW_CB_ERROR;
				return;
			}
			[self b2lWriteBack];   /* B2L (B1L-0236) */
			_status = RW_CB_COMPLETED;
			return;
		}
	}
	int b2l_finish_rc;
	b2l_mesa_lock_timed("-[HakiosMetalCommandBuffer waitUntilCompleted] finish");   /* B2L (B1L-0259, 0267) */
	b2l_finish_rc = mesa.finish([[_queue device] mesaDevice], why, sizeof(why));
	b2l_mesa_release();
	if (b2l_finish_rc != 0) {
		rw_print("THE GPU DID NOT FINISH: %s\n", why);
		_error = [[NSError errorWithDomain:@"HakiosMetal" code:3
					  userInfo:@{ NSLocalizedDescriptionKey:
						      [NSString stringWithUTF8String:why] }] retain];
		_status = RW_CB_ERROR;
		return;
	}
	[self b2lWriteBack];   /* B2L (B1L-0236) */
	_status = RW_CB_COMPLETED;   /* the fence has been paid, and only now */
}

/* B2L (B1L-0236): once the GPU is done, its drawing into textures over buffers goes back to the buffers. */
- (void)b2lWriteBack
{
	NSArray *list = _b2lWriteBack;

	_b2lWriteBack = nil;
	NSArray *signals = _b2lSignals;   /* B2L (B1L-0246): after the writes back, as Metal orders them */
	_b2lSignals = nil;
	[signals autorelease];
	for (NSArray *e in signals) {
		[e[0] setSignaledValue:[e[1] unsignedLongLongValue]];
	}
	for (id t in list) {
		if ([t isKindOfClass:[HakiosMetalTexture class]]) {
			[(HakiosMetalTexture *)t hakiosWriteBack];
		} else {
			[t hakiosSyncOut];   /* B2L (B1L-0243): a no-copy buffer a copy wrote into */
		}
	}
	[list release];
}

- (void)waitUntilScheduled { }

/* B2L (B1L-0105): _MTLCommandBuffer's own reads state this subclass never set (backboardd died in it, objc_msgSend
 * on a garbage pointer, opening the Calculator). This -commit has submitted the work by the time it returns. */
- (BOOL)commitAndWaitUntilSubmitted
{
	/* B2L (B1L-0109): what this buffer is when QuartzCore's flush block sends this (it died in the [self commit]
	 * below at B1L-0105..0108, the buffer freed in between) */
	static unsigned said;
	if (said < 400) {
		said++;
		rw_print("B2L CB %p commitAndWait: status %lu held %d retainCount %lu thread %p\n", self,
			 (unsigned long)_status, (int)_b2lHeld, (unsigned long)[self retainCount], (void *)pthread_self());
	}
	if (_status >= RW_CB_COMMITTED) {
		return _status != RW_CB_ERROR;   /* already sent: Metal would call a second commit an error, not a commit */
	}
	[self retain];   /* alive through the commit whatever another thread does meanwhile */
	[self commit];
	[self autorelease];
	return _status != RW_CB_ERROR;   /* B2L (B1L-0106): Apple's answers a BOOL, which QuartzCore stores */
}

/* B2L (B1L-0106): THE QUEUE'S REFERENCE. backboardd died twice a boot opening an app, in QuartzCore's
 * MetalContext::flush block (run under BlockMonitoring) sending -commitAndWaitUntilSubmitted to a command buffer
 * already freed: Metal keeps a command buffer alive until its work is done, and QuartzCore relies on it. Here a
 * buffer that is given a handler is held from then until its handlers have been delivered. */
- (NSUInteger)b2lStatus { return _status; }
/* beyond2lte: holds a slot (of this queue, if one is given), and only the hold and the sweep list still refer to it */
- (BOOL)b2lDroppedOn:(id)queue
{
	return _owesSlot && (queue == nil || queue == _queue) && _status < RW_CB_COMMITTED && [self retainCount] <= 2;
}
- (void)hakiosHold
{
	@synchronized (self) {
		if (!_b2lHeld) {
			_b2lHeld = YES;
			[self retain];
		}
	}
}
- (void)hakiosUnhold
{
	BOOL held;
	@synchronized (self) {
		held = _b2lHeld;
		_b2lHeld = NO;
	}
	if (held) {
		/* B2L (B1L-0111): let go two seconds later, not now. B1L-0109's trace saw every buffer alive (3 references)
		 * when QuartzCore's monitored flush block sent -commitAndWaitUntilSubmitted, and the crash still came: a
		 * buffer used again after its work was done and it was destroyed. What it holds is dropped at once. */
		if (_status >= RW_CB_COMPLETED || _status == RW_CB_ERROR) {
			@synchronized (self) {
				[_work removeAllObjects];
			}
		}
		b2l_sweep_add(self, 2 * NSEC_PER_SEC, B2L_SWEEP_RELEASE);   /* B1L-0484: the hold's reference, let go by the sweep */
	}
}

/*
 * HANDLERS, AND WHERE THEY RUN.
 *
 * Both of these used to call the block the moment it was added -- which is before the work
 * the block is about, on whichever thread encoded it. That was defensible while the only
 * caller was this port's own test; it is not once backboardd is the caller, and it is the
 * other half of why the system sends -[MTLCommandQueueSPI setCompletionQueue:]: a daemon
 * says WHERE its completion handlers may run precisely because it must not have them on its
 * own thread.
 *
 * So handlers are kept and delivered where the work happens: -commit. A scheduled handler
 * is delivered as soon as the recorded work has been submitted, a completed handler after
 * the GPU fence has been paid for -- the fence is only taken when somebody is actually
 * waiting on one, because this driver's -commit is otherwise asynchronous and a fence
 * nobody asked for would cost every frame. A handler added after the fact is delivered at
 * once rather than dropped: Metal calls that undefined, and losing it would be the kind of
 * silence this driver is trying to stop having.
 */
- (void)hakiosDeliver:(void (^)(id))handler
{
	dispatch_queue_t queue = [_queue hakiosCompletionQueue];

	if (queue != nil) {
		/* dispatch_async copies the block, which retains both this buffer and the
		 * handler it carries, so the buffer outlives its own completion. */
		dispatch_async(queue, ^{ handler(self); });
		return;
	}
	handler(self);
}

- (void)addScheduledHandler:(void (^)(id))handler
{
	if (handler == NULL) {
		return;
	}
	/* scheduled or further, an error included (3, 4, 5): the work this handler is about has
	 * already run, so it is delivered rather than kept */
	if (_status >= RW_CB_SCHEDULED) {
		[self hakiosDeliver:handler];
		return;
	}
	if (_scheduled == nil) {
		_scheduled = [[NSMutableArray alloc] init];
	}
	[_scheduled addObject:[[handler copy] autorelease]];
	[self hakiosHold];   /* B2L (B1L-0106) */
}

- (void)addCompletedHandler:(void (^)(id))handler
{
	if (handler == NULL) {
		return;
	}
	if (_status >= RW_CB_SCHEDULED) {
		[self hakiosDeliver:handler];
		return;
	}
	if (_completed == nil) {
		_completed = [[NSMutableArray alloc] init];
	}
	[_completed addObject:[[handler copy] autorelease]];
	[self hakiosHold];   /* B2L (B1L-0106) */
}

/* Called from the one place the work is done. The order is Metal's: scheduled first, then
 * the fence, then completed. */
- (void)hakiosDeliverHandlers
{
	NSArray *scheduled = _scheduled;
	NSArray *completed = _completed;

	_scheduled = nil;
	_completed = nil;
	for (id handler in scheduled) {
		[self hakiosDeliver:(void (^)(id))handler];
	}
	/* B2L (B1L-0240): drawings into textures over buffers went back to the buffer only when somebody waited (a
	 * -waitUntilCompleted or a completed handler). A caller that waits otherwise (status, an event) never got its
	 * icon back: the Clock that shows once in a while. Such a buffer now waits for its fence like one with handlers. */
	BOOL writeBack = [_b2lWriteBack count] > 0 || [_b2lSignals count] > 0;   /* B1L-0246: events too */
	if (writeBack && [completed count] == 0) {
		static unsigned unawaited;
		if ((++unawaited & (unawaited - 1)) == 0) {
			rw_print("B2L WRITEBACK: %u command buffers with nobody waiting, written back anyway\n", unawaited);
		}
	}
	if (([completed count] > 0 || writeBack) && _status != RW_CB_ERROR && _b2lFence != NULL) {
		/* B2L (B1L-0105): the fence is waited for on a queue of this driver's, in commit order, and the handlers
		 * delivered from there: -commit returns at once, and CoreAnimation encodes the next frame while the GPU
		 * draws this one */
		[scheduled release];
		b2l_wake_waits++;   /* B1L-0484 diagnostic; racy counts are fine */
		b2l_fw_add(^{   /* B1L-0488: the fence thread, not a GCD queue */
			[self waitUntilCompleted];
			dispatch_queue_t to = [_queue hakiosCompletionQueue];
			b2l_wake_delivers += [completed count];
			if (to != nil && [completed count] > 1) {
				/* B1L-0484: one hop to the caller's queue for all of them, in order, not one per handler */
				dispatch_async(to, ^{
					for (id handler in completed)
						((void (^)(id))handler)(self);
					[completed release];
					[self hakiosUnhold];   /* B2L (B1L-0106) */
				});
				return;
			}
			for (id handler in completed) {
				[self hakiosDeliver:(void (^)(id))handler];
			}
			[completed release];
			[self hakiosUnhold];   /* B2L (B1L-0106) */
		});
		return;
	}
	if (([completed count] > 0 || writeBack) && _status != RW_CB_ERROR) {
		/* A completed handler is a promise about the GPU, so it is made true before it
		 * is kept: -waitUntilCompleted is this driver's fence and sets the status the
		 * handler will read. */
		[self waitUntilCompleted];
	}
	for (id handler in completed) {
		[self hakiosDeliver:(void (^)(id))handler];
	}
	[scheduled release];
	[completed release];
	[self hakiosUnhold];   /* B2L (B1L-0106): last, it may be the last reference */
}

/* -commitWithDeadline: is an abstract entry of _MTLCommandBuffer, so inheriting it aborts
 * rather than defaulting. The deadline is for work that is worthless if it is late (a frame
 * that misses its vsync); Apple's drivers hand it to the GPU's scheduler. There is one
 * scheduler here and one priority, so the deadline cannot be honoured -- but the COMMIT
 * must happen, and a deadline that is merely unmet is a late frame while a commit that
 * never happens is a daemon waiting for ever. */
- (void)commitWithDeadline:(NSUInteger)deadline
{
	(void)deadline;
	RW_ONCE("a command buffer was committed with a deadline; this driver "
		"has one ring and no scheduler to tell, so the work is committed and the "
		"deadline is not promised\n");
	[self commit];
}

- (void)addPurgedResource:(id)resource { (void)resource; [self hakiosPurgedNote]; }
- (void)addPurgedHeap:(id)heap         { (void)heap; [self hakiosPurgedNote]; }

/* Metal records on a command buffer every resource of its that was purged while the buffer
 * referenced it, so that -commit can fail the buffer instead of reading pages that are
 * gone. Nothing of this driver's is ever volatile -- -setPurgeableState: answers
 * MTLPurgeableStateNonVolatile for every resource, which is what they are -- so a report
 * here means Metal and this driver disagree about a resource, and that is worth a line
 * rather than a silent buffer that fails later for no stated reason. */
- (void)hakiosPurgedNote
{
	RW_ONCE("Metal reported a purged resource on a command buffer, but "
		"nothing this driver allocates is volatile; the report is noted and the "
		"buffer is not failed\n");
}


@end

/*
 * beyond2lte: an encoder owns what it was given until it ends, as Apple's do. The recorded
 * draws retain their objects, but only from the draw on: a caller that made a pass over a
 * new texture and let go of it before the first draw (Unity 2025's multisample target), or
 * that called -setVertexBytes: inside its own autorelease pool, left a dangling pointer here.
 */
static void
rw_hold(id *slot, id value)
{
	id old = *slot;

	if (old != value) {
		*slot = [value retain];
		[old release];
	}
}

static void
rw_drop(id *slots, unsigned count)
{
	for (unsigned i = 0; i < count; i++) {
		rw_hold(&slots[i], nil);
	}
}

@implementation HakiosMetalRenderEncoder {
	NSMutableArray *_b2lViews;   /* B2L (B1L-0123): views of attachment levels/slices, kept while encoding */
	id _b2lResolve[8];           /* B2L (B1L-0245): each colour attachment's resolveTexture, or nil */
	HakiosMetalCommandBuffer *_commandBuffer;   /* not retained: it owns the encoder */
	HakiosMetalRenderPipeline *_pipeline;
	id _color[8];
	unsigned _colorCount;
	float _clearColor[4];
	BOOL _clears;
	float _clearColors[8][4];   /* B2L (B1L-0129) */
	unsigned _clearMask;
	unsigned _b2lDontCare;      /* B2L (B1L-0485) */
	id _depth;
	id _depthStencilState;
	float _clearDepth;
	unsigned _clearStencil;
	BOOL _clearsDepth, _clearsStencil;
	unsigned _stencilReference[2];
	float _blendColor[4];   /* beyond2lte */
	unsigned _cull, _winding, _depthClamp;   /* beyond2lte */
	float _depthBias[3];
	id _visibilityBuffer;
	NSUInteger _visibilityMode, _visibilityOffset;
	float _depthRange[2];
	BOOL _hasDepthRange;
	float _viewport[4];    /* B2L (B1L-0099) */
	BOOL _hasViewport;
	int _scissor[4];
	BOOL _hasScissor;
	id _vertexBuffers[RW_MAX_BUFFERS];
	NSUInteger _vertexBufferOffsets[RW_MAX_BUFFERS];
	id _fragmentBuffers[RW_MAX_BUFFERS];
	NSUInteger _fragmentBufferOffsets[RW_MAX_BUFFERS];
	id _fragmentTextures[RW_MAX_BUFFERS];
	id _fragmentSamplers[RW_MAX_BUFFERS];
	unsigned _vertexBufferCount, _fragmentBufferCount;
	unsigned _fragmentTextureCount, _fragmentSamplerCount;
	BOOL _complained;
	BOOL _drew;     /* B2L (B1L-0070): whether this pass has recorded a draw */
	unsigned _b2lDiscardMask;          /* B2L (B1L-0329): colour attachments memoryless or stored DontCare */
	BOOL _b2lDiscardDepth;
	HakiosMetalWork *_b2lLastDraw;     /* the pass's last draw (the command buffer holds it) */
}

- (void)rwDropAll   /* beyond2lte: what rw_hold keeps */
{
	rw_drop((id *)&_pipeline, 1);
	rw_drop(_color, 8);
	rw_drop(_b2lResolve, 8);
	rw_drop(&_visibilityBuffer, 1);
	rw_drop(&_depth, 1);
	rw_drop(&_depthStencilState, 1);
	rw_drop(_vertexBuffers, RW_MAX_BUFFERS);
	rw_drop(_fragmentBuffers, RW_MAX_BUFFERS);
	rw_drop(_fragmentTextures, RW_MAX_BUFFERS);
	rw_drop(_fragmentSamplers, RW_MAX_BUFFERS);
}

- (void)dealloc   /* B2L (B1L-0123) */
{
	[self rwDropAll];
	[_b2lViews release];
	[super dealloc];
}

- (instancetype)initWithHakiosCommandBuffer:(HakiosMetalCommandBuffer *)commandBuffer
				  descriptor:(MTLRenderPassDescriptor *)descriptor
{
	self = [super initWithCommandBuffer:commandBuffer];
	if (self == nil) {
		return nil;
	}
	_commandBuffer = commandBuffer;

	rw_hold(&_visibilityBuffer, [descriptor visibilityResultBuffer]);   /* beyond2lte */
	/* What the pass is drawing into, and whether it begins by clearing. Metal keeps this in
	 * the pass descriptor rather than in the pipeline, so it belongs to the encoder. */
	for (unsigned i = 0; i < 8; i++) {
		MTLRenderPassColorAttachmentDescriptor *attachment =
		    [[descriptor colorAttachments] objectAtIndexedSubscript:i];
		id texture = attachment != nil ? [attachment texture] : nil;

		if (texture == nil) {
			continue;
		}
		{   /* B2L (B1L-0128): what QuartzCore's mip-chain passes ask, attachment by attachment */
			static unsigned said;
			if (said < 16 && ([attachment level] != 0 || [attachment slice] != 0 || i != 0)) {
				said++;
				rw_print("B2L ATT: attachment %u load %lu format %lu level %lu slice %lu of a %lux%lu (%lu levels, type %lu, class %s)\n", i,
					 (unsigned long)[attachment loadAction], (unsigned long)[texture pixelFormat],
					 (unsigned long)[attachment level], (unsigned long)[attachment slice],
					 (unsigned long)[texture width], (unsigned long)[texture height],
					 (unsigned long)[texture mipmapLevelCount], (unsigned long)[texture textureType],
					 object_getClassName(texture));
			}
		}
		/* B2L (B1L-0123): a level or slice of the texture is drawn into through a view of it */
		if (B2L_PARTIAL_VIEWS && ([attachment level] != 0 || [attachment slice] != 0 || [attachment depthPlane] != 0)) {
			NSUInteger slice = [texture textureType] == MTLTextureType3D ? [attachment depthPlane]
										 : [attachment slice];
			id view = [texture newTextureViewWithPixelFormat:[texture pixelFormat]
							     textureType:MTLTextureType2D
								  levels:NSMakeRange([attachment level], 1)
								  slices:NSMakeRange(slice, 1)];
			if (view == nil) {
				RW_AGAIN("colour attachment %u: level %lu slice %lu could not be drawn into (no view); "
					 "the pass draws into level 0\n", i, (unsigned long)[attachment level],
					 (unsigned long)slice);
			} else {
				texture = [view autorelease];
				if (_b2lViews == nil) {
					_b2lViews = [[NSMutableArray alloc] init];
				}
				[_b2lViews addObject:texture];   /* kept until the encoder goes */
			}
		}
		rw_hold(&_color[i], texture);
		_colorCount = i + 1;
		/*
		 * A resolve is the one thing a multisample pass asks for that this driver
		 * cannot do, and it is said out loud rather than ignored. The compiler
		 * library makes multisample attachments and renders into them
		 * (docs/metal.md 10.34), but it stores what it has and resolves nothing --
		 * so for an application the one-sample texture it means to READ is the
		 * resolveTexture, and that one would come back holding whatever it held
		 * before. Silence here would read as a pass that drew nothing. The same
		 * goes for MTLStoreActionMultisampleResolve on the depth attachment, which
		 * nothing has asked for yet.
		 */
		NSUInteger store = [attachment storeAction];
		/* B2L (B1L-0329, 0333): memoryless only. panfrost keeps the passes drawn into the same framebuffer in ONE batch,
		 * so invalidating a DontCare attachment also dropped what an earlier pass had stored there (0332: yellow
		 * corners around glass and text); a memoryless texture holds nothing that outlives any pass. */
		if ([texture isKindOfClass:[HakiosMetalTexture class]] &&
		    ([(HakiosMetalTexture *)texture hakiosMemoryless] || store == MTLStoreActionDontCare))
			_b2lDiscardMask |= 1u << i;   /* B1L-0486: DontCare too, guarded in panfrost_b2l_discard */

		/* B2L (B1L-0245): resolved now, by a copy recorded at -endEncoding (Gallium's blit resolves). shortcut:
		 * level 0, slice 0 of the resolve texture and the attachment's whole size; resolveLevel/Slice when asked. */
		if ((store == MTLStoreActionMultisampleResolve || store == MTLStoreActionStoreAndMultisampleResolve) &&
		    [attachment resolveTexture] != nil) {
			rw_hold(&_b2lResolve[i], [attachment resolveTexture]);
			RW_ONCE("colour attachment resolved into its resolveTexture at the end of the pass (B1L-0245)\n");
		}
		/* B2L (B1L-0315): a reused render target still holds another texture's pixels: loading it clears it to
		 * zero, what a new texture held when B1L-0185 zeroed it */
		BOOL b2l_stale = b2l_texture_take_stale(texture);
		if (b2l_stale && [attachment loadAction] == MTLLoadActionLoad) {
			memset(_clearColors[i], 0, sizeof(_clearColors[i]));
			_clearMask |= 1u << i;
			_clears = YES;
			if (i == 0) {
				memset(_clearColor, 0, sizeof(_clearColor));
			}
			b2l_txl_stale_cleared++;
		}
		if (!b2l_stale && [attachment loadAction] == MTLLoadActionDontCare) {
			_b2lDontCare |= 1u << i;   /* B2L (B1L-0485): nothing to read in */
		}
		/* B2L (B1L-0129): every attachment's load action, not attachment 0's for all of them -- QuartzCore's
		 * path passes keep the picture (Load) and clear the coverage attachment (Clear) */
		if ([attachment loadAction] == MTLLoadActionClear) {
			MTLClearColor c = [attachment clearColor];

			_clearColors[i][0] = (float)c.red;
			_clearColors[i][1] = (float)c.green;
			_clearColors[i][2] = (float)c.blue;
			_clearColors[i][3] = (float)c.alpha;
			_clearMask |= 1u << i;
			_clears = YES;
			if (i == 0) {
				memcpy(_clearColor, _clearColors[0], sizeof(_clearColor));
			}
		}
	}
	/*
	 * The depth/stencil attachment, which is two descriptors over one texture: for
	 * MTLPixelFormatDepth32Float_Stencil8 an application sets the same texture on
	 * both, and for a depth-only format it sets only the first. So whichever of the
	 * two carries a texture is the attachment, and both carrying DIFFERENT textures is
	 * refused out loud -- a Gallium framebuffer has one zsbuf, and quietly taking the
	 * depth one would drop the stencil half of what was asked for.
	 *
	 * Each aspect keeps its own load action, because the one struct Metal has behind
	 * both descriptors holds clearDepth and clearStencil separately
	 * (MTLRenderPassAttachmentDescriptorPrivate) and a pass that clears the depth and
	 * loads the stencil is an ordinary pass.
	 */
	_b2lDontCare |= 1u << 16;   /* B2L (B1L-0486): the first draw of this pass, for panfrost_b2l_pass_start */
	MTLRenderPassDepthAttachmentDescriptor *za = [descriptor depthAttachment];
	MTLRenderPassStencilAttachmentDescriptor *sa = [descriptor stencilAttachment];
	id ztex = [za texture];
	id stex = [sa texture];
	{   /* B2L (B1L-0329): the depth/stencil texture is dropped after the pass only when neither aspect is kept */
		id zs = ztex != nil ? ztex : stex;
		BOOL ml = [zs isKindOfClass:[HakiosMetalTexture class]] && [(HakiosMetalTexture *)zs hakiosMemoryless];
		BOOL dc = (ztex == nil || [za storeAction] == MTLStoreActionDontCare) &&
			  (stex == nil || [sa storeAction] == MTLStoreActionDontCare);   /* B1L-0486: both aspects dropped */
		_b2lDiscardDepth = zs != nil && (ml || dc);
	}

	if ([za resolveTexture] != nil || [sa resolveTexture] != nil)   /* beyond2lte */
		RW_ONCE("a pass asks for its depth or stencil to be resolved, which is not implemented: the resolve texture "
			"keeps what it held\n");
	if (ztex != nil && stex != nil && ztex != stex) {
		rw_print("the depth attachment and the stencil attachment are two "
		         "different textures; one texture carries both aspects here, so this "
		         "pass is encoded with neither\n");
	} else {
		rw_hold(&_depth, ztex != nil ? ztex : stex);
		if (_depth != nil && b2l_texture_take_stale(_depth)) {   /* B2L (B1L-0315): as the colour attachments */
			if (ztex != nil && [za loadAction] == MTLLoadActionLoad) {
				_clearDepth = 0.0f;
				_clearsDepth = YES;
			}
			if (stex != nil && [sa loadAction] == MTLLoadActionLoad) {
				_clearStencil = 0;
				_clearsStencil = YES;
			}
		}
		if (ztex != nil && [za loadAction] == MTLLoadActionDontCare) {
			_b2lDontCare |= 1u << 8;   /* B2L (B1L-0485) */
		}
		if (stex != nil && [sa loadAction] == MTLLoadActionDontCare) {
			_b2lDontCare |= 1u << 9;
		}
		if (ztex != nil && [za loadAction] == MTLLoadActionClear) {
			_clearDepth = (float)[za clearDepth];
			_clearsDepth = YES;
		}
		if (stex != nil && [sa loadAction] == MTLLoadActionClear) {
			_clearStencil = (unsigned)[sa clearStencil];
			_clearsStencil = YES;
		}
	}
	/* beyond2lte: two colour attachments over the same shared memory (b2l_shares). Depth has a format of its own. */
	for (unsigned i = 1; i < _colorCount; i++) {
		for (unsigned k = 0; k < i; k++) {
			if (_color[i] != _color[k] && [_color[i] isKindOfClass:[HakiosMetalTexture class]] &&
			    [_color[k] isKindOfClass:[HakiosMetalTexture class]] && [_color[i] mesaTexture] != NULL &&
			    [_color[i] mesaTexture] == [_color[k] mesaTexture]) {
				[(HakiosMetalTexture *)_color[i] hakiosUnshare];
			}
		}
	}
	return self;
}

- (id)device { return [_commandBuffer device]; }

- (void)setRenderPipelineState:(id)state { rw_hold((id *)&_pipeline, state); }

/*
 * One table, two meanings, and the offset is no longer thrown away.
 *
 * Metal keeps vertex streams and the vertex stage's [[buffer(n)]] arguments in the SAME
 * table, and which an index is depends on the pipeline's vertex descriptor -- which may
 * not even be set yet when this is called. So the offset is RECORDED here and judged at
 * the draw: for a stream it is Metal's own `offset:` and goes to the library, and for a
 * buffer argument it is still unimplemented and the draw says so by name, having the
 * pipeline's own mask to tell the two apart. Dropping it here is what would draw the
 * wrong mesh out of a buffer that holds several.
 */
- (void)setVertexBuffer:(id)buffer offset:(NSUInteger)offset atIndex:(NSUInteger)index
{
	if (index >= RW_MAX_BUFFERS) {
		rw_print("vertex buffer %lu is past this driver's limit of %u\n",
		         (unsigned long)index, RW_MAX_BUFFERS);
		_complained = YES;
		return;
	}
	rw_hold(&_vertexBuffers[index], buffer);
	_vertexBufferOffsets[index] = offset;
	if (index + 1 > _vertexBufferCount) {
		_vertexBufferCount = (unsigned)index + 1;
	}
}

/*
 * And the fragment stage's table, which is now the same shape as the vertex one: the
 * offset is RECORDED and judged at the draw rather than refused here.
 *
 * It used to be refused on the spot, because the contract bound whole buffers and
 * ignoring an offset would read the wrong bytes quietly. An ARGUMENT BUFFER is bound
 * through this very call with an offset of its own -- Metal lets one allocation hold many
 * encodings and the offset is which one -- and whether index n is a set or a plain buffer
 * argument is the pipeline's answer and may not be known yet when this is called. So the
 * draw decides: a set takes the offset, a buffer argument with a non-zero offset is still
 * refused there, by name.
 */
- (void)setFragmentBuffer:(id)buffer offset:(NSUInteger)offset atIndex:(NSUInteger)index
{
	if (index >= RW_MAX_BUFFERS) {
		rw_print("fragment buffer %lu is past this driver's limit of %u\n",
		         (unsigned long)index, RW_MAX_BUFFERS);
		_complained = YES;
		return;
	}
	rw_hold(&_fragmentBuffers[index], buffer);
	_fragmentBufferOffsets[index] = offset;
	if (index + 1 > _fragmentBufferCount) {
		_fragmentBufferCount = (unsigned)index + 1;
	}
}

- (void)setVertexBytes:(const void *)bytes length:(NSUInteger)length atIndex:(NSUInteger)index
{
	id buffer = [[self device] newBufferWithBytes:bytes length:length options:0];

	if (buffer != nil) {
		[self setVertexBuffer:[buffer autorelease] offset:0 atIndex:index];
	}
}

- (void)setFragmentBytes:(const void *)bytes length:(NSUInteger)length atIndex:(NSUInteger)index
{
	id buffer = [[self device] newBufferWithBytes:bytes length:length options:0];

	if (buffer != nil) {
		[self setFragmentBuffer:[buffer autorelease] offset:0 atIndex:index];
	}
}

- (void)setFragmentTexture:(id)texture atIndex:(NSUInteger)index
{
	if (index >= RW_MAX_BUFFERS) {
		return;
	}
	/* B2L (B1L-0136): a private copy of a live surface is stale the moment it is made; it is
	 * brought up to date here, after the producer drew and before this buffer is submitted. */
	if ([texture isKindOfClass:[HakiosMetalTexture class]]) {
		[(HakiosMetalTexture *)texture hakiosRefreshLiveCopy];
	}
	/* B2L (B1L-0139): note when a 240x240 texture is bound to a fragment sampler,
	 * to find who (if anyone) samples an app-icon snapshot. */
	if ([texture isKindOfClass:[HakiosMetalTexture class]]) {
		unsigned w = (unsigned)[(HakiosMetalTexture *)texture width];
		unsigned h = (unsigned)[(HakiosMetalTexture *)texture height];
		if (w == 240 && h == 240) {
			static unsigned seen_w = 0, seen_h = 0;
			if (seen_w != w || seen_h != h) {
				seen_w = w; seen_h = h;
				rw_print("B2L ICON: bound 240x240 texture at fragment sampler %u\n", index);
			}
		}
	}
	rw_hold(&_fragmentTextures[index], texture);
	if (index + 1 > _fragmentTextureCount) {
		_fragmentTextureCount = (unsigned)index + 1;
	}
}

- (void)setFragmentSamplerState:(id)sampler atIndex:(NSUInteger)index
{
	if (index >= RW_MAX_BUFFERS) {
		return;
	}
	rw_hold(&_fragmentSamplers[index], sampler);
	if (index + 1 > _fragmentSamplerCount) {
		_fragmentSamplerCount = (unsigned)index + 1;
	}
}

/*
 * The viewport, of which exactly one half is served and the other half is declined, and the
 * split is the contract's: rwa_draw carries znear and zfar and carries no rectangle, because
 * the library's draw always covers the whole attachment.
 *
 * The depth range half is not a convenience either. It is the only thing in Metal that moves
 * a quad in z through this driver -- the generated vertex stage puts all four corners at
 * clip z = 0, and Metal's NDC z starts at 0 on the near plane, so the window depth of what
 * is drawn is znear exactly. Without it every draw here would be at depth 0 and no depth
 * test could ever be measured on the device.
 *
 * The rectangle half says so once, as it did before: a viewport silently ignored draws the
 * right triangle in the wrong place.
 */
- (void)setViewport:(MTLViewport)viewport
{
	id first = _colorCount > 0 ? _color[0] : _depth;
	NSUInteger w = [first width], h = [first height];

	/* B2L (B1L-0099): the rectangle is served now (rwa_draw.b2l_viewport). Ignored, every downsample of
	 * QuartzCore's blur chain drew over its whole target: 1126 times a boot. */
	_viewport[0] = (float)viewport.originX;
	_viewport[1] = (float)viewport.originY;
	_viewport[2] = (float)viewport.width;
	_viewport[3] = (float)viewport.height;
	_hasViewport = viewport.originX != 0.0 || viewport.originY != 0.0 ||
		       (NSUInteger)viewport.width != w || (NSUInteger)viewport.height != h;
	_depthRange[0] = (float)viewport.znear;
	_depthRange[1] = (float)viewport.zfar;
	_hasDepthRange = YES;
}
- (void)setScissorRect:(MTLScissorRect)rect
{
	/* B2L (B1L-0099): served (rwa_draw.b2l_scissor); it was dropped, and with it every clip of a layer */
	_scissor[0] = (int)rect.x;
	_scissor[1] = (int)rect.y;
	_scissor[2] = (int)rect.width;
	_scissor[3] = (int)rect.height;
	_hasScissor = YES;
}
/* beyond2lte: recorded with each draw; they were dropped, and WebGL turned its scenes inside out */
- (void)setCullMode:(NSUInteger)mode                  { _cull = (unsigned)mode; }
- (void)setFrontFacingWinding:(NSUInteger)winding     { _winding = (unsigned)winding; }
- (void)setTriangleFillMode:(NSUInteger)mode
{
	if (mode != MTLTriangleFillModeFill)
		RW_ONCE("MTLTriangleFillModeLines is not implemented: the triangles are drawn filled\n");
}

/* The depth/stencil state, recorded like the pipeline state: nothing runs at encode time,
 * so what a draw tests against is whatever was bound when that draw was encoded. A state
 * from another driver -- or nil, which is Metal's "no test, no write" -- is passed on as
 * nil, and the library draws with its own zeroed state, which is the same thing. */
- (void)setDepthStencilState:(id)state
{
	if (state != nil && ![state isKindOfClass:[HakiosMetalDepthStencilState class]]) {
		rw_print("this depth/stencil state is a %s and not one of ours, so "
		         "it cannot be bound; this pass draws with no depth test\n",
		         class_getName(object_getClass(state)));
		state = nil;
	}
	rw_hold(&_depthStencilState, state);
}
- (void)setBlendColorRed:(float)r green:(float)g blue:(float)b alpha:(float)a
{
	/* beyond2lte: kept with each draw, as the stencil reference is; it was dropped */
	_blendColor[0] = r;
	_blendColor[1] = g;
	_blendColor[2] = b;
	_blendColor[3] = a;
}

- (void)recordDraw:(NSUInteger)primitive
       vertexStart:(NSUInteger)start
	     count:(NSUInteger)count
       indexBuffer:(id)indexBuffer
	 indexType:(NSUInteger)indexType
       indexOffset:(NSUInteger)indexOffset
	baseVertex:(NSInteger)baseVertex
     instanceCount:(NSUInteger)instances
      baseInstance:(NSUInteger)baseInstance
{
	HakiosMetalWork *work = [[HakiosMetalWork alloc] init];

	if (_pipeline == nil || (_colorCount == 0 && _depth == nil)) {
		rw_print("this draw has %s and is dropped\n",
		         _pipeline == nil ? "no pipeline state" : "nothing to draw into");
		[work release];
		return;
	}
	/*
	 * What the contract carries in 32 bits and Metal hands over in 64. These are not
	 * limits of this driver's choosing: `index_bias` in Gallium is a signed int and
	 * instance counts there are unsigned, so a number that does not fit is a number
	 * that would be recorded as a DIFFERENT number -- a base vertex of 2^32 as 0, and
	 * an instance count of 2^32 + 3 as 3. Saying so is the only answer that is not a
	 * wrong picture.
	 */
	if (baseVertex < INT32_MIN || baseVertex > INT32_MAX || instances > UINT32_MAX ||
	    baseInstance > UINT32_MAX || count > UINT32_MAX || start > UINT32_MAX) {
		rw_print("this draw does not fit the contract's 32 bits (count %lu, "
		         "start %lu, base vertex %ld, %lu instances from %lu) and is dropped "
		         "rather than wrapped\n", (unsigned long)count, (unsigned long)start,
		         (long)baseVertex, (unsigned long)instances, (unsigned long)baseInstance);
		[work release];
		return;
	}
	/* Said at the draw and not at the pass, because it is the pipeline that knows:
	 * Metal drops a [[depth]] write when there is no depth attachment, and so does
	 * this -- but a caller measuring such a shader would otherwise be left reading a
	 * colour attachment that holds its clear value and nothing else. */
	if ([_pipeline writesDepth] && _depth == nil && !_complained) {
		rw_print("this pipeline's fragment shader stores to [[depth]] and "
		         "this pass has no depth attachment, so those writes go nowhere\n");
		_complained = YES;
	}
	{   /* B2L (B1L-0260, diagnostic): each distinct draw shape of a pipeline, said once (60 a process): the custom
	     * effect's vertex stage builds its quad from vid 0..3 alone, and half of each such quad comes out wrong */
		static struct { char v[24], f[24]; unsigned p, s, c, it, n; } seen[60];
		static unsigned nseen;
		static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
		const char *vn = [_pipeline b2lVertexName], *fn = [_pipeline b2lFragmentName];
		unsigned k, it = indexBuffer != nil ? (unsigned)indexType + 1 : 0;

		pthread_mutex_lock(&mu);
		for (k = 0; k < nseen; k++) {
			if (seen[k].p == primitive && seen[k].s == start && seen[k].c == count && seen[k].it == it &&
			    seen[k].n == instances && !strncmp(seen[k].v, vn, 23) && !strncmp(seen[k].f, fn, 23)) {
				break;
			}
		}
		if (k == nseen && nseen < 60) {
			nseen++;
			snprintf(seen[k].v, sizeof(seen[k].v), "%s", vn);
			snprintf(seen[k].f, sizeof(seen[k].f), "%s", fn);
			seen[k].p = (unsigned)primitive; seen[k].s = (unsigned)start; seen[k].c = (unsigned)count;
			seen[k].it = it; seen[k].n = (unsigned)instances;
			char idx[96] = "";
			if (indexBuffer != nil && [indexBuffer respondsToSelector:@selector(contents)] && [indexBuffer contents] != NULL) {
				const uint8_t *ib = (const uint8_t *)[indexBuffer contents] + indexOffset;
				size_t o = 0;
				for (unsigned i = 0; i < count && i < 8 && o < sizeof(idx) - 12; i++) {
					o += snprintf(idx + o, sizeof(idx) - o, " %u", indexType == 0 ? ((const uint16_t *)ib)[i]
											       : ((const uint32_t *)ib)[i]);
				}
			}
			rw_print("B2L DRAW: %s + %s primitive %lu start %lu count %lu index %s%s base %ld instances %lu from %lu\n",
				 vn, fn, (unsigned long)primitive, (unsigned long)start, (unsigned long)count,
				 it == 0 ? "none" : it == 1 ? "u16" : "u32", idx, (long)baseVertex,
				 (unsigned long)instances, (unsigned long)baseInstance);
		}
		pthread_mutex_unlock(&mu);
	}
	{   /* B2L (B1L-0445, diagnostic): macOS's white screen. The colour passes (CA's Tc3x/Tcim...c3m..., SkyLight's
	     * SimpleTextureFragment): their fragment buffers and textures, 6 times each kind */
		const char *fn = [_pipeline b2lFragmentName];
		static int said[3];
		int kind = strstr(fn, "c3m") != NULL ? 0 : strncmp(fn, "Tc3x", 4) == 0 ? 1 :
		           strncmp(fn, "SimpleTexture", 13) == 0 ? 2 : -1;
		if (kind >= 0 && said[kind] < 6) {
			said[kind]++;
			for (unsigned bi = 0; bi < _fragmentBufferCount && bi < RW_MAX_BUFFERS; bi++) {
				id fb = _fragmentBuffers[bi];
				if (fb == nil || ![fb respondsToSelector:@selector(contents)] || [fb contents] == NULL)
					continue;
				NSUInteger off = _fragmentBufferOffsets[bi], len = [fb length];
				NSUInteger nb = len > off ? MIN(len - off, (NSUInteger)160) : 0;
				const uint8_t *p = (const uint8_t *)[fb contents] + off;
				char hx[330];
				size_t o = 0;
				for (NSUInteger k = 0; k < nb && o + 3 < sizeof(hx); k++)
					o += (size_t)snprintf(hx + o, sizeof(hx) - o, "%02x", p[k]);
				hx[o] = 0;
				b2l_say("B2L COLORBUF: %s %s b%u len %lu off %lu: %s", getprogname(), fn, bi, (unsigned long)len,
				        (unsigned long)off, hx);
			}
			for (unsigned ti = 0; ti < _fragmentTextureCount && ti < RW_MAX_BUFFERS; ti++) {
				id t = _fragmentTextures[ti];
				if (t == nil)
					continue;
				b2l_say("B2L COLORTEX: %s %s t%u %lux%lux%lu type %lu format %lu", getprogname(), fn, ti,
				        (unsigned long)[t width], (unsigned long)[t height], (unsigned long)[t depth],
				        (unsigned long)[t textureType], (unsigned long)[t pixelFormat]);
			}
			for (unsigned ci = 0; ci < _colorCount && ci < 8; ci++) {
				id ct = _color[ci];
				if (ct != nil)
					b2l_say("B2L COLORTGT: %s %s c%u %lux%lu format %lu", getprogname(), fn, ci,
					        (unsigned long)[ct width], (unsigned long)[ct height], (unsigned long)[ct pixelFormat]);
			}
		}
	}
	if (strncmp([_pipeline b2lFragmentName], "glass_background", 16) == 0) {   /* B2L (B1L-0326, diagnostic) */
		static int dumped;
		if (dumped < 8) {
			dumped++;
			for (unsigned bi = 0; bi < _fragmentBufferCount && bi < RW_MAX_BUFFERS; bi++) {
				id fb = _fragmentBuffers[bi];
				if (fb == nil || ![fb respondsToSelector:@selector(contents)] || [fb contents] == NULL)
					continue;
				NSUInteger off = _fragmentBufferOffsets[bi], len = [fb length];
				NSUInteger nb = len > off ? MIN(len - off, (NSUInteger)240) : 0;
				const uint8_t *p = (const uint8_t *)[fb contents] + off;
				char hx[490];
				size_t o = 0;
				for (NSUInteger k = 0; k < nb && o + 3 < sizeof(hx); k++)
					o += (size_t)snprintf(hx + o, sizeof(hx) - o, "%02x", p[k]);
				hx[o] = 0;
				b2l_say("B2L GLASSBUF: %s #%d %s b%u len %lu off %lu: %s", getprogname(), dumped,
				        [_pipeline b2lFragmentName], bi, (unsigned long)len, (unsigned long)off, hx);
			}
		}
	}
	work->render = _pipeline;
	work->colorCount = _colorCount;
	for (unsigned i = 0; i < _colorCount; i++) {
		work->color[i] = _color[i];
	}
	work->clears = _clears;
	for (unsigned i = 0; i < 4; i++) {
		work->clearColor[i] = _clearColor[i];
	}
	work->clearMask = _clearMask;   /* B2L (B1L-0129) */
	work->b2lDontCare = _b2lDontCare;   /* B2L (B1L-0485) */
	memcpy(work->clearColors, _clearColors, sizeof(_clearColors));
	work->depth = _depth;
	work->depthStencilState = _depthStencilState;
	work->clearDepth = _clearDepth;
	work->clearStencil = _clearStencil;
	work->clearsDepth = _clearsDepth;
	work->clearsStencil = _clearsStencil;
	work->stencilReference[0] = _stencilReference[0];
	work->stencilReference[1] = _stencilReference[1];
	memcpy(work->blendColor, _blendColor, sizeof(_blendColor));   /* beyond2lte */
	work->cull = _cull;
	work->winding = _winding;
	work->depthClamp = _depthClamp;
	memcpy(work->depthBias, _depthBias, sizeof(_depthBias));
	if (_visibilityMode != MTLVisibilityResultModeDisabled) {
		work->visibilityBuffer = _visibilityBuffer;
		work->visibilityOffset = _visibilityOffset;
		work->visibilityCounts = _visibilityMode == MTLVisibilityResultModeCounting;
	}
	work->depthRange[0] = _depthRange[0];
	work->depthRange[1] = _depthRange[1];
	work->hasDepthRange = _hasDepthRange;
	memcpy(work->viewport, _viewport, sizeof(_viewport));   /* B2L (B1L-0099) */
	work->hasViewport = _hasViewport;
	memcpy(work->scissor, _scissor, sizeof(_scissor));
	work->hasScissor = _hasScissor;
	work->primitive = (unsigned)primitive;
	work->vertexStart = (unsigned)start;
	work->vertexCount = (unsigned)count;
	work->indexBuffer = indexBuffer;
	work->indexType = (unsigned)indexType;
	work->indexBufferOffset = indexOffset;
	work->baseVertex = (int)baseVertex;
	work->instanceCount = (unsigned)instances;
	work->baseInstance = (unsigned)baseInstance;
	work->vertexBufferCount = _vertexBufferCount;
	for (unsigned i = 0; i < _vertexBufferCount; i++) {
		work->vertexBuffers[i] = _vertexBuffers[i];
		work->vertexBufferOffsets[i] = (size_t)_vertexBufferOffsets[i];
	}
	work->count = _fragmentBufferCount;
	for (unsigned i = 0; i < _fragmentBufferCount; i++) {
		work->buffers[i] = _fragmentBuffers[i];
		work->bufferOffsets[i] = (size_t)_fragmentBufferOffsets[i];
	}
	work->textureCount = _fragmentTextureCount;
	for (unsigned i = 0; i < _fragmentTextureCount; i++) {
		work->textures[i] = _fragmentTextures[i];
	}
	work->samplerCount = _fragmentSamplerCount;
	for (unsigned i = 0; i < _fragmentSamplerCount; i++) {
		work->samplers[i] = _fragmentSamplers[i];
	}
	[_commandBuffer recordWork:work];
	_b2lLastDraw = work;   /* B2L (B1L-0329) */
	[work release];
	/* B2L (B1L-0070): the load actions belong to the PASS and happen once, before its first draw. Each draw used to
	 * carry them, so every draw of a pass cleared what the draws before it had drawn. */
	_drew = YES;
	_clears = _clearsDepth = _clearsStencil = NO;
	_b2lDontCare = 0;   /* B2L (B1L-0485): the first draw only, as the clears */
}

- (void)drawPrimitives:(NSUInteger)primitive
	   vertexStart:(NSUInteger)start
	   vertexCount:(NSUInteger)count
{
	[self recordDraw:primitive vertexStart:start count:count indexBuffer:nil indexType:0
	     indexOffset:0 baseVertex:0 instanceCount:1 baseInstance:0];
}

- (void)drawPrimitives:(NSUInteger)primitive
	   vertexStart:(NSUInteger)start
	   vertexCount:(NSUInteger)count
	 instanceCount:(NSUInteger)instances
{
	[self recordDraw:primitive vertexStart:start count:count indexBuffer:nil indexType:0
	     indexOffset:0 baseVertex:0 instanceCount:instances baseInstance:0];
}

/*
 * The rest of what MTLRenderCommandEncoder requires. Each is here for the reason the
 * device's own 44 were: a selector that is absent aborts the caller, and an application's
 * encoder sends a good many of these without thinking about it.
 *
 * The division is deliberate. A form that can be served by the single-binding path forwards
 * to it. A form that cannot be served -- the INDIRECT draws, whose whole argument list is
 * read out of a buffer the GPU may be writing -- DECLINES out loud, because drawing the
 * wrong primitives is worse than drawing none. A form that is merely state we do not vary
 * yet (store actions: we always store; residency: everything is resident) is a no-op, and
 * that is said here rather than guessed at by the next reader.
 */
- (void)setVertexBuffers:(const id *)buffers
		 offsets:(const NSUInteger *)offsets
	       withRange:(NSRange)range
{
	for (NSUInteger i = 0; i < range.length; i++) {
		[self setVertexBuffer:buffers[i] offset:offsets[i] atIndex:range.location + i];
	}
}

- (void)setFragmentBuffers:(const id *)buffers
		   offsets:(const NSUInteger *)offsets
		 withRange:(NSRange)range
{
	for (NSUInteger i = 0; i < range.length; i++) {
		[self setFragmentBuffer:buffers[i] offset:offsets[i] atIndex:range.location + i];
	}
}

/* The offset alone, which an application changes between draws out of one buffer. It is
 * the same table entry -setVertexBuffer:offset:atIndex: filled, so it is the same field:
 * for a stream the library honours it, and for a buffer argument the draw says it cannot
 * (it has the pipeline's mask and this method has not). */
- (void)setVertexBufferOffset:(NSUInteger)offset atIndex:(NSUInteger)index
{
	if (index >= RW_MAX_BUFFERS) {
		return;
	}
	_vertexBufferOffsets[index] = offset;
	if (index + 1 > _vertexBufferCount) {
		_vertexBufferCount = (unsigned)index + 1;
	}
}

/* The same for the fragment stage, and now with the same answer as the vertex one: the
 * offset is recorded against the index already bound there, and the draw judges it. An
 * application that moves an argument buffer's offset between draws -- which is the
 * ordinary way to walk a table of encodings -- is doing nothing this driver has to
 * refuse. */
- (void)setFragmentBufferOffset:(NSUInteger)offset atIndex:(NSUInteger)index
{
	if (index >= RW_MAX_BUFFERS) {
		return;
	}
	_fragmentBufferOffsets[index] = offset;
	if (index + 1 > _fragmentBufferCount) {
		_fragmentBufferCount = (unsigned)index + 1;
	}
}

- (void)setVertexTexture:(id)texture atIndex:(NSUInteger)index
{
	(void)texture; (void)index;   /* the contract binds textures to the fragment stage only */
}
- (void)setVertexTextures:(const id *)textures withRange:(NSRange)range
{
	(void)textures; (void)range;
}
- (void)setVertexSamplerState:(id)sampler atIndex:(NSUInteger)index
{
	(void)sampler; (void)index;
}
- (void)setVertexSamplerState:(id)sampler
		  lodMinClamp:(float)lodMin
		  lodMaxClamp:(float)lodMax
		      atIndex:(NSUInteger)index
{
	(void)sampler; (void)lodMin; (void)lodMax; (void)index;
}
- (void)setVertexSamplerStates:(const id *)samplers withRange:(NSRange)range
{
	(void)samplers; (void)range;
}
- (void)setFragmentTextures:(const id *)textures withRange:(NSRange)range
{
	for (NSUInteger i = 0; i < range.length; i++) {
		[self setFragmentTexture:textures[i] atIndex:range.location + i];
	}
}
- (void)setFragmentSamplerState:(id)sampler
		    lodMinClamp:(float)lodMin
		    lodMaxClamp:(float)lodMax
			atIndex:(NSUInteger)index
{
	(void)lodMin; (void)lodMax;
	[self setFragmentSamplerState:sampler atIndex:index];
}
- (void)setFragmentSamplerStates:(const id *)samplers withRange:(NSRange)range
{
	for (NSUInteger i = 0; i < range.length; i++) {
		[self setFragmentSamplerState:samplers[i] atIndex:range.location + i];
	}
}

- (void)drawPrimitives:(NSUInteger)primitive
	   vertexStart:(NSUInteger)start
	   vertexCount:(NSUInteger)count
	 instanceCount:(NSUInteger)instances
	  baseInstance:(NSUInteger)base
{
	[self recordDraw:primitive vertexStart:start count:count indexBuffer:nil indexType:0
	     indexOffset:0 baseVertex:0 instanceCount:instances baseInstance:base];
}

/*
 * Indexed drawing, which is what every drawing call in a real application is. All three
 * direct forms are one call here, because that is what they are in Metal: the shorter two
 * are the longest with instanceCount 1, baseVertex 0 and baseInstance 0, and Metal's own
 * header documents them that way (the parameter lists are identical as far as they go).
 *
 * Nothing is checked here except what the LIBRARY cannot check: that there is an index
 * buffer at all, and that it is one of ours (its Gallium resource is what the draw needs,
 * and a buffer allocated on the kernel path has none -- -mesaBuffer is nil for it, and
 * nil in the draw would read as "not indexed", which is the vertices in the wrong order).
 * The index type, the offset against the index size, the count against the buffer's
 * length and the indices against the quad are all refused BY NAME in air_metal.c, and
 * that refusal reaches the application as the command buffer's NSError, with the numbers
 * in it. Two readers of the same rule is how the two drift apart.
 */
- (void)drawIndexedPrimitives:(NSUInteger)primitive
		   indexCount:(NSUInteger)count
		    indexType:(NSUInteger)type
		  indexBuffer:(id)buffer
	    indexBufferOffset:(NSUInteger)offset
		instanceCount:(NSUInteger)instances
		   baseVertex:(NSInteger)baseVertex
		 baseInstance:(NSUInteger)baseInstance
{
	if (buffer == nil) {
		rw_print("an indexed draw with no index buffer is refused rather "
		         "than drawn as if the indices were 0, 1, 2, ...\n");
		return;
	}
	[self recordDraw:primitive vertexStart:0 count:count indexBuffer:buffer
		indexType:type indexOffset:offset baseVertex:baseVertex
	    instanceCount:instances baseInstance:baseInstance];
}
- (void)drawIndexedPrimitives:(NSUInteger)primitive
		   indexCount:(NSUInteger)count
		    indexType:(NSUInteger)type
		  indexBuffer:(id)buffer
	    indexBufferOffset:(NSUInteger)offset
{
	[self drawIndexedPrimitives:primitive indexCount:count indexType:type
			indexBuffer:buffer indexBufferOffset:offset instanceCount:1
			 baseVertex:0 baseInstance:0];
}
- (void)drawIndexedPrimitives:(NSUInteger)primitive
		   indexCount:(NSUInteger)count
		    indexType:(NSUInteger)type
		  indexBuffer:(id)buffer
	    indexBufferOffset:(NSUInteger)offset
		instanceCount:(NSUInteger)instances
{
	[self drawIndexedPrimitives:primitive indexCount:count indexType:type
			indexBuffer:buffer indexBufferOffset:offset
		      instanceCount:instances baseVertex:0 baseInstance:0];
}

/*
 * The INDIRECT forms, which were absent from this class altogether until now -- and
 * absent is the one answer that aborts the application, with our class's name on the
 * selector (10.1). They are the fourth -drawIndexedPrimitives: overload and the second
 * -drawPrimitives:, and what they ask for is the draw's whole argument list out of a
 * buffer: MTLDrawPrimitivesIndirectArguments and MTLDrawIndexedPrimitivesIndirect-
 * Arguments, five 32-bit words at an offset.
 *
 * They decline, and the reason is not that the words are hard to read -- the processor
 * can read them, this buffer is mapped. It is that the point of an indirect draw is a
 * count the GPU writes, and this library validates an indexed draw ON THE PROCESSOR
 * before it makes it: the index count against the buffer's length, the indices against
 * the quad. A count read here would be the count at encode time and not the one the GPU
 * will have written, so what came out would be a picture of the wrong number of
 * primitives -- and it would read as a result.
 *
 * Nothing in Metal makes this unreachable for an application, so this says so out loud
 * rather than drawing nothing silently.
 */
- (void)drawPrimitives:(NSUInteger)primitive
	indirectBuffer:(id)indirectBuffer
  indirectBufferOffset:(NSUInteger)offset
{
	rw_print("an indirect draw is not implemented (the argument list would "
	         "be read on the processor at encode time, and the GPU may not have written it "
	         "yet), so this draw is refused rather than drawn from the wrong count\n");
}
- (void)drawIndexedPrimitives:(NSUInteger)primitive
		    indexType:(NSUInteger)type
		  indexBuffer:(id)buffer
	    indexBufferOffset:(NSUInteger)offset
	       indirectBuffer:(id)indirectBuffer
	 indirectBufferOffset:(NSUInteger)indirectOffset
{
	[self drawPrimitives:primitive indirectBuffer:indirectBuffer
	       indirectBufferOffset:indirectOffset];
}

/* Raster state the contract does not carry yet. Collected here with one line each so that
 * the next person can see at a glance what the draw ignores. */
- (void)setViewports:(const MTLViewport *)viewports count:(NSUInteger)count
{
	if (count > 1 && !_complained) {
		rw_print("%lu viewports are not implemented; the first one is "
		         "taken\n", (unsigned long)count);
		_complained = YES;
	}
	if (count >= 1 && viewports != NULL) {
		[self setViewport:viewports[0]];
	}
}
- (void)setScissorRects:(const MTLScissorRect *)rects count:(NSUInteger)count
{
	if (count >= 1 && rects != NULL)   /* beyond2lte: the first, as with the viewports */
		[self setScissorRect:rects[0]];
}
- (void)setDepthClipMode:(NSUInteger)mode { _depthClamp = mode == MTLDepthClipModeClamp; }   /* beyond2lte */
- (void)setDepthBias:(float)bias slopeScale:(float)scale clamp:(float)clamp
{
	_depthBias[0] = bias;   /* beyond2lte */
	_depthBias[1] = scale;
	_depthBias[2] = clamp;
}
/* The stencil reference, which Metal keeps on the encoder and not in the state object, so
 * it is recorded with the draw like the clear colour. */
- (void)setStencilReferenceValue:(uint32_t)value
{
	_stencilReference[0] = value;
	_stencilReference[1] = value;
}
- (void)setStencilFrontReferenceValue:(uint32_t)front backReferenceValue:(uint32_t)back
{
	_stencilReference[0] = front;
	_stencilReference[1] = back;
}
- (void)setVisibilityResultMode:(NSUInteger)mode offset:(NSUInteger)offset
{
	_visibilityMode = mode;   /* beyond2lte: an occlusion query, recorded with each draw */
	_visibilityOffset = offset;
}
- (void)setVertexAmplificationCount:(NSUInteger)count viewMappings:(const void *)mappings
{
	(void)count; (void)mappings;
}

/*
 * We always store what was drawn, so these record nothing; saying it here is cheaper than
 * leaving the next reader to wonder whether a discarded attachment would be honoured.
 *
 * That is now also true of the depth attachment, and there it is more than tidiness: the
 * only thing MTLStoreActionDontCare permits that storing does not is leaving the contents
 * undefined, so keeping them is a superset of every store action Metal has. A pass whose
 * depth the next pass reads back therefore works whichever action it asked for -- and the
 * depth test inside one pass never depended on this at all.
 */
- (void)setColorStoreAction:(NSUInteger)action atIndex:(NSUInteger)index
{
	(void)action; (void)index;   /* B2L (B1L-0333): store actions no longer decide a discard, memorylessness does */
}
- (void)setDepthStoreAction:(NSUInteger)action                 { (void)action; }
- (void)setStencilStoreAction:(NSUInteger)action               { (void)action; }
- (void)setColorStoreActionOptions:(NSUInteger)options atIndex:(NSUInteger)index
{
	(void)options; (void)index;
}
- (void)setDepthStoreActionOptions:(NSUInteger)options         { (void)options; }
- (void)setStencilStoreActionOptions:(NSUInteger)options       { (void)options; }

/* Residency: every allocation here is resident for its lifetime, so there is nothing to
 * make resident. */
/*
 * RESIDENCY, which on this driver is nothing to arrange, and that is worth saying rather
 * than implementing in silence.
 *
 * In Metal these calls exist because an argument buffer holds raw handles: the GPU reads
 * them, so the resources they name have to be made resident separately. Here every member
 * of every set is bound explicitly from the encoder's record (air_metal.h), so a resource
 * that is encoded is bound and a resource that is not encoded is a refusal at the draw --
 * there is no third state for residency to be about. What the application still owes is
 * what Metal makes it owe: keeping the resource alive, and this driver turns a resource
 * destroyed after it was encoded into a sentence rather than a read of freed memory.
 */
- (void)useResource:(id)resource usage:(NSUInteger)usage stages:(NSUInteger)stages
{
	(void)resource; (void)usage; (void)stages;
}
- (void)useResource:(id)resource usage:(NSUInteger)usage
{
	(void)resource; (void)usage;
	RW_ONCE("-useResource: is a no-op here: every member of an argument "
		"buffer is bound explicitly from what the encoder recorded, so there is no "
		"residency to arrange and no handle for the GPU to follow\n");
}
- (void)useResources:(const id *)resources count:(NSUInteger)count usage:(NSUInteger)usage
{
	(void)resources; (void)count; (void)usage;
}
- (void)useResources:(const id *)resources
	       count:(NSUInteger)count
	       usage:(NSUInteger)usage
	      stages:(NSUInteger)stages
{
	(void)resources; (void)count; (void)usage; (void)stages;
}
- (void)useHeap:(id)heap
{
	(void)heap;
	RW_ONCE("-useHeap: is a no-op here, for -useResource:'s reason, and "
		"this driver has no heaps to make resident in any case\n");
}
- (void)useHeap:(id)heap stages:(NSUInteger)stages             { (void)heap; (void)stages; }
- (void)useHeaps:(const id *)heaps count:(NSUInteger)count     { (void)heaps; (void)count; }
- (void)useHeaps:(const id *)heaps count:(NSUInteger)count stages:(NSUInteger)stages
{
	(void)heaps; (void)count; (void)stages;
}

/*
 * THE REST OF WHAT <MTLRenderCommandEncoder> AND <MTLRenderCommandEncoderSPI> REQUIRE.
 *
 * 125 + 34 required methods between them, read out of the cache rather than the runtime
 * (MTLRenderCommandEncoderSPI is declared in AGXMetalA11.bundle, so no process on this
 * phone has it; tools/metal/owes.py does the subtraction). 48 of them had no answer
 * anywhere in this chain before this section, and an answer is the difference between a
 * daemon that keeps running and one launchd restarts for ever.
 *
 * Each one either serves, or refuses and says so once. Nothing here claims.
 */

/* Served, by forwarding: Metal's own shorthands for what this encoder already does. */
- (void)setFragmentTexture:(id)texture
	   atTextureIndex:(NSUInteger)textureIndex
	     samplerState:(id)sampler
	   atSamplerIndex:(NSUInteger)samplerIndex
{
	[self setFragmentTexture:texture atIndex:textureIndex];
	[self setFragmentSamplerState:sampler atIndex:samplerIndex];
}
- (void)setFragmentSamplerStates:(const id *)samplers
		    lodMinClamps:(const float *)lodMin
		    lodMaxClamps:(const float *)lodMax
		       withRange:(NSRange)range
{
	for (NSUInteger i = 0; i < range.length; i++) {
		[self setFragmentSamplerState:samplers[i] lodMinClamp:lodMin[i]
				  lodMaxClamp:lodMax[i] atIndex:range.location + i];
	}
}
- (void)setVertexSamplerStates:(const id *)samplers
		  lodMinClamps:(const float *)lodMin
		  lodMaxClamps:(const float *)lodMax
		     withRange:(NSRange)range
{
	for (NSUInteger i = 0; i < range.length; i++) {
		[self setVertexSamplerState:samplers[i] lodMinClamp:lodMin[i]
				lodMaxClamp:lodMax[i] atIndex:range.location + i];
	}
}
/* The SPI spelling of -setDepthClipMode:, which already says what it cannot do. */
- (void)setDepthClipModeSPI:(NSUInteger)mode { [self setDepthClipMode:mode]; }

/*
 * Served by construction, which is a different thing from ignored.
 *
 * A barrier and a fence both say "do not start this until that has finished". Everything
 * this driver submits goes to the kernel's single msm ring in the order it was committed,
 * and a command buffer's recorded work runs inside one -commit; there is no second queue
 * and no reordering, so the ordering a barrier asks for is already the only ordering there
 * is. If that ever stops being true -- a second ring, or work submitted from -endEncoding
 * -- these stop being correct, which is why it is written down here and not assumed.
 */
- (void)memoryBarrierWithScope:(NSUInteger)scope
		   afterStages:(NSUInteger)after
		  beforeStages:(NSUInteger)before
{
	(void)scope; (void)after; (void)before;
}
- (void)memoryBarrierWithResources:(const id *)resources
			     count:(NSUInteger)count
		       afterStages:(NSUInteger)after
		      beforeStages:(NSUInteger)before
{
	(void)resources; (void)count; (void)after; (void)before;
}
- (void)textureBarrier { }
- (void)updateFence:(id)fence afterStages:(NSUInteger)stages
{
	(void)fence; (void)stages;
}
- (void)waitForFence:(id)fence beforeStages:(NSUInteger)stages
{
	(void)fence; (void)stages;
}

/* Answers about this pass, and they are answers rather than placeholders: the attachments
 * are real textures in real memory (nothing memoryless), and there is no tile pipeline at
 * all, so there is no tile size to report. Zero is the only honest number for a feature
 * that does not exist -- a plausible 32x32 would be a claim, and the device already answers
 * no to every tile-shading query, so a caller that asks this has already been told. */
- (BOOL)isMemorylessRender { return NO; }
- (NSUInteger)tileWidth    { return 0; }
- (NSUInteger)tileHeight   { return 0; }

/* Refused, each with its name in the log once.
 *
 * Tessellation: the library has no tessellator, so a patch draw records nothing. Said out
 * loud because a draw that silently does nothing is the one failure this driver has already
 * paid for twice (docs/metal.md 10.21, 10.26). */
- (void)hakiosNoTessellation
{
	RW_ONCE("tessellation is not implemented; this patch draw records "
		"nothing\n");
}
- (void)drawPatches:(NSUInteger)controlPoints
	 patchStart:(NSUInteger)start
	 patchCount:(NSUInteger)count
   patchIndexBuffer:(id)indexBuffer
patchIndexBufferOffset:(NSUInteger)offset
      instanceCount:(NSUInteger)instances
       baseInstance:(NSUInteger)baseInstance
{
	(void)controlPoints; (void)start; (void)count; (void)indexBuffer; (void)offset;
	(void)instances; (void)baseInstance;
	[self hakiosNoTessellation];
}
- (void)drawPatches:(NSUInteger)controlPoints
   patchIndexBuffer:(id)indexBuffer
patchIndexBufferOffset:(NSUInteger)offset
     indirectBuffer:(id)indirectBuffer
indirectBufferOffset:(NSUInteger)indirectOffset
{
	(void)controlPoints; (void)indexBuffer; (void)offset; (void)indirectBuffer;
	(void)indirectOffset;
	[self hakiosNoTessellation];
}
- (void)drawIndexedPatches:(NSUInteger)controlPoints
		patchStart:(NSUInteger)start
		patchCount:(NSUInteger)count
	  patchIndexBuffer:(id)indexBuffer
    patchIndexBufferOffset:(NSUInteger)offset
   controlPointIndexBuffer:(id)controlPointBuffer
controlPointIndexBufferOffset:(NSUInteger)controlPointOffset
	     instanceCount:(NSUInteger)instances
	      baseInstance:(NSUInteger)baseInstance
{
	(void)controlPoints; (void)start; (void)count; (void)indexBuffer; (void)offset;
	(void)controlPointBuffer; (void)controlPointOffset; (void)instances;
	(void)baseInstance;
	[self hakiosNoTessellation];
}
- (void)drawIndexedPatches:(NSUInteger)controlPoints
	  patchIndexBuffer:(id)indexBuffer
    patchIndexBufferOffset:(NSUInteger)offset
   controlPointIndexBuffer:(id)controlPointBuffer
controlPointIndexBufferOffset:(NSUInteger)controlPointOffset
	    indirectBuffer:(id)indirectBuffer
      indirectBufferOffset:(NSUInteger)indirectOffset
{
	(void)controlPoints; (void)indexBuffer; (void)offset; (void)controlPointBuffer;
	(void)controlPointOffset; (void)indirectBuffer; (void)indirectOffset;
	[self hakiosNoTessellation];
}
- (void)setTessellationFactorBuffer:(id)buffer
			     offset:(NSUInteger)offset
		     instanceStride:(NSUInteger)stride
{
	(void)buffer; (void)offset; (void)stride;
	[self hakiosNoTessellation];
}
- (void)setTessellationFactorScale:(float)scale
{
	(void)scale;
	[self hakiosNoTessellation];
}

/* Indirect command buffers: a buffer of commands the GPU reads for itself. The device
 * answers no to every indirect-command-buffer query, so this is a path a correct caller
 * does not take; the draws in it would be lost silently if it did. */
- (void)hakiosNoIndirectCommands
{
	RW_ONCE("indirect command buffers are not implemented; the commands in "
		"this one are not executed\n");
}
- (void)executeCommandsInBuffer:(id)buffer withRange:(NSRange)range
{
	(void)buffer; (void)range;
	[self hakiosNoIndirectCommands];
}
- (void)executeCommandsInBuffer:(id)buffer
		 indirectBuffer:(id)indirectBuffer
	   indirectBufferOffset:(NSUInteger)offset
{
	(void)buffer; (void)indirectBuffer; (void)offset;
	[self hakiosNoIndirectCommands];
}

/* Tile shading and imageblocks: a whole second pipeline kind (a tile function that runs over
 * the pass's imageblock), which this driver does not have. Every binding of it is refused
 * together, because one of them answering and the rest not would be worse than all of them
 * refusing: a tile dispatch would then run with half its bindings. */
- (void)hakiosNoTileShading
{
	RW_ONCE("tile shading and imageblocks are not implemented; this tile "
		"binding or dispatch is dropped\n");
}
- (void)dispatchThreadsPerTile:(MTLSize)size
{
	(void)size;
	[self hakiosNoTileShading];
}
- (void)setThreadgroupMemoryLength:(NSUInteger)length
			    offset:(NSUInteger)offset
			   atIndex:(NSUInteger)index
{
	(void)length; (void)offset; (void)index;
	[self hakiosNoTileShading];
}
- (void)setTileBuffer:(id)buffer offset:(NSUInteger)offset atIndex:(NSUInteger)index
{
	(void)buffer; (void)offset; (void)index;
	[self hakiosNoTileShading];
}
- (void)setTileBufferOffset:(NSUInteger)offset atIndex:(NSUInteger)index
{
	(void)offset; (void)index;
	[self hakiosNoTileShading];
}
- (void)setTileBuffers:(const id *)buffers
	       offsets:(const NSUInteger *)offsets
	     withRange:(NSRange)range
{
	(void)buffers; (void)offsets; (void)range;
	[self hakiosNoTileShading];
}
- (void)setTileBytes:(const void *)bytes length:(NSUInteger)length atIndex:(NSUInteger)index
{
	(void)bytes; (void)length; (void)index;
	[self hakiosNoTileShading];
}
- (void)setTileTexture:(id)texture atIndex:(NSUInteger)index
{
	(void)texture; (void)index;
	[self hakiosNoTileShading];
}
- (void)setTileTextures:(const id *)textures withRange:(NSRange)range
{
	(void)textures; (void)range;
	[self hakiosNoTileShading];
}
- (void)setTileSamplerState:(id)sampler atIndex:(NSUInteger)index
{
	(void)sampler; (void)index;
	[self hakiosNoTileShading];
}
- (void)setTileSamplerState:(id)sampler
		lodMinClamp:(float)lodMin
		lodMaxClamp:(float)lodMax
		    atIndex:(NSUInteger)index
{
	(void)sampler; (void)lodMin; (void)lodMax; (void)index;
	[self hakiosNoTileShading];
}
- (void)setTileSamplerStates:(const id *)samplers withRange:(NSRange)range
{
	(void)samplers; (void)range;
	[self hakiosNoTileShading];
}
- (void)setTileSamplerStates:(const id *)samplers
		lodMinClamps:(const float *)lodMin
		lodMaxClamps:(const float *)lodMax
		   withRange:(NSRange)range
{
	(void)samplers; (void)lodMin; (void)lodMax; (void)range;
	[self hakiosNoTileShading];
}

/* Function tables: pointers to shader functions, which an AIR module of ours never names
 * and the device answers no to (no ray tracing, no function pointers). A table bound here
 * would be a table a shader cannot call. */
- (void)hakiosNoFunctionTables
{
	RW_ONCE("visible and intersection function tables are not implemented; "
		"this binding is dropped\n");
}
- (void)setVertexVisibleFunctionTable:(id)table atBufferIndex:(NSUInteger)index
{
	(void)table; (void)index;
	[self hakiosNoFunctionTables];
}
- (void)setVertexVisibleFunctionTables:(const id *)tables withBufferRange:(NSRange)range
{
	(void)tables; (void)range;
	[self hakiosNoFunctionTables];
}
- (void)setFragmentVisibleFunctionTable:(id)table atBufferIndex:(NSUInteger)index
{
	(void)table; (void)index;
	[self hakiosNoFunctionTables];
}
- (void)setFragmentVisibleFunctionTables:(const id *)tables withBufferRange:(NSRange)range
{
	(void)tables; (void)range;
	[self hakiosNoFunctionTables];
}
- (void)setTileVisibleFunctionTable:(id)table atBufferIndex:(NSUInteger)index
{
	(void)table; (void)index;
	[self hakiosNoFunctionTables];
}
- (void)setTileVisibleFunctionTables:(const id *)tables withBufferRange:(NSRange)range
{
	(void)tables; (void)range;
	[self hakiosNoFunctionTables];
}
- (void)setVertexIntersectionFunctionTable:(id)table atBufferIndex:(NSUInteger)index
{
	(void)table; (void)index;
	[self hakiosNoFunctionTables];
}
- (void)setVertexIntersectionFunctionTables:(const id *)tables withBufferRange:(NSRange)range
{
	(void)tables; (void)range;
	[self hakiosNoFunctionTables];
}
- (void)setFragmentIntersectionFunctionTable:(id)table atBufferIndex:(NSUInteger)index
{
	(void)table; (void)index;
	[self hakiosNoFunctionTables];
}
- (void)setFragmentIntersectionFunctionTables:(const id *)tables
			      withBufferRange:(NSRange)range
{
	(void)tables; (void)range;
	[self hakiosNoFunctionTables];
}
- (void)setTileIntersectionFunctionTable:(id)table atBufferIndex:(NSUInteger)index
{
	(void)table; (void)index;
	[self hakiosNoFunctionTables];
}
- (void)setTileIntersectionFunctionTables:(const id *)tables withBufferRange:(NSRange)range
{
	(void)tables; (void)range;
	[self hakiosNoFunctionTables];
}

/* A line width other than 1 would change the picture, so it is said; the rasterizer this
 * driver drives has one width. */
- (void)setLineWidth:(float)width
{
	if (width != 1.0f) {
		RW_ONCE("a line width of %g is not implemented; lines are one "
			"pixel wide\n", (double)width);
	}
}

/* Vertex amplification: one vertex shader run writing several positions (what stereo
 * rendering uses). The device answers 1 to -supportsVertexAmplificationCount:, so the only
 * mode a correct caller sets is the one that amplifies nothing. */
- (void)setVertexAmplificationMode:(NSUInteger)mode value:(NSUInteger)value
{
	if (value > 1) {
		RW_ONCE("vertex amplification to %lu views is not implemented; "
			"this pass draws one\n", (unsigned long)value);
	}
	(void)mode;
}

/* Counter sampling: the device has no counter sets (every query answers nil or zero), so
 * there is no sample buffer this could write into. */
- (void)sampleCountersInBuffer:(id)buffer
		  atSampleIndex:(NSUInteger)index
		    withBarrier:(BOOL)barrier
{
	(void)buffer; (void)index; (void)barrier;
}

/*
 * MESH AND OBJECT STAGE BINDINGS, AND WHY THEY ARE HERE AT ALL.
 *
 * These 26 are not missing from the chain: _MTLCommandEncoder has an entry for every one of
 * them. Each entry is one of Apple's ABSTRACT methods -- a body that calls
 * doesNotRecognizeSelector: -- and that is the trap docs/metal.md 10.1 was written about:
 * `respondsToSelector:` answers YES, the method list lists it, and the abort when it is
 * called names the RECEIVER, so the log would read "-[HakiosMetalRenderEncoder
 * setMeshTexture:atIndex:]: unrecognized selector" and send the next reader looking for a
 * method that is not the problem. An entry in a method table is not behaviour, and the only
 * way to tell these apart from working methods is to read the bodies out of the cache
 * (tools/metal/protometh.py --verdicts, which found exactly 28 of them under this driver's
 * classes: these, -commitWithDeadline: and -setThreadgroupPackingDisabled:).
 *
 * A mesh pipeline is two stages before the fragment one -- an object stage that decides how
 * much geometry to make and a mesh stage that makes it. This driver compiles a vertex and a
 * fragment function and nothing else, and the device answers no when asked whether mesh
 * shaders are supported, so there is no stage for any of this to bind to. They are refused
 * together for the same reason the tile bindings are: half of a stage's bindings arriving
 * would be worse than none.
 */
- (void)hakiosNoMeshStages
{
	RW_ONCE("mesh and object shader stages are not implemented (the device "
		"answers no to them); this binding is dropped\n");
}
- (void)setObjectBuffer:(id)buffer offset:(NSUInteger)offset atIndex:(NSUInteger)index
{
	(void)buffer; (void)offset; (void)index;
	[self hakiosNoMeshStages];
}
- (void)setObjectBufferOffset:(NSUInteger)offset atIndex:(NSUInteger)index
{
	(void)offset; (void)index;
	[self hakiosNoMeshStages];
}
- (void)setObjectBuffers:(const id *)buffers
		 offsets:(const NSUInteger *)offsets
	       withRange:(NSRange)range
{
	(void)buffers; (void)offsets; (void)range;
	[self hakiosNoMeshStages];
}
- (void)setObjectBytes:(const void *)bytes
		length:(NSUInteger)length
	       atIndex:(NSUInteger)index
{
	(void)bytes; (void)length; (void)index;
	[self hakiosNoMeshStages];
}
- (void)setObjectTexture:(id)texture atIndex:(NSUInteger)index
{
	(void)texture; (void)index;
	[self hakiosNoMeshStages];
}
- (void)setObjectTextures:(const id *)textures withRange:(NSRange)range
{
	(void)textures; (void)range;
	[self hakiosNoMeshStages];
}
- (void)setObjectSamplerState:(id)sampler atIndex:(NSUInteger)index
{
	(void)sampler; (void)index;
	[self hakiosNoMeshStages];
}
- (void)setObjectSamplerState:(id)sampler
		  lodMinClamp:(float)lodMin
		  lodMaxClamp:(float)lodMax
		      atIndex:(NSUInteger)index
{
	(void)sampler; (void)lodMin; (void)lodMax; (void)index;
	[self hakiosNoMeshStages];
}
- (void)setObjectSamplerStates:(const id *)samplers withRange:(NSRange)range
{
	(void)samplers; (void)range;
	[self hakiosNoMeshStages];
}
- (void)setObjectSamplerStates:(const id *)samplers
		  lodMinClamps:(const float *)lodMin
		  lodMaxClamps:(const float *)lodMax
		     withRange:(NSRange)range
{
	(void)samplers; (void)lodMin; (void)lodMax; (void)range;
	[self hakiosNoMeshStages];
}
- (void)setObjectThreadgroupMemoryLength:(NSUInteger)length atIndex:(NSUInteger)index
{
	(void)length; (void)index;
	[self hakiosNoMeshStages];
}
- (void)setObjectVisibleFunctionTable:(id)table atBufferIndex:(NSUInteger)index
{
	(void)table; (void)index;
	[self hakiosNoMeshStages];
}
- (void)setObjectVisibleFunctionTables:(const id *)tables withBufferRange:(NSRange)range
{
	(void)tables; (void)range;
	[self hakiosNoMeshStages];
}
- (void)setObjectIntersectionFunctionTables:(const id *)tables withBufferRange:(NSRange)range
{
	(void)tables; (void)range;
	[self hakiosNoMeshStages];
}
- (void)setMeshBuffer:(id)buffer offset:(NSUInteger)offset atIndex:(NSUInteger)index
{
	(void)buffer; (void)offset; (void)index;
	[self hakiosNoMeshStages];
}
- (void)setMeshBufferOffset:(NSUInteger)offset atIndex:(NSUInteger)index
{
	(void)offset; (void)index;
	[self hakiosNoMeshStages];
}
- (void)setMeshBuffers:(const id *)buffers
	       offsets:(const NSUInteger *)offsets
	     withRange:(NSRange)range
{
	(void)buffers; (void)offsets; (void)range;
	[self hakiosNoMeshStages];
}
- (void)setMeshBytes:(const void *)bytes length:(NSUInteger)length atIndex:(NSUInteger)index
{
	(void)bytes; (void)length; (void)index;
	[self hakiosNoMeshStages];
}
- (void)setMeshTexture:(id)texture atIndex:(NSUInteger)index
{
	(void)texture; (void)index;
	[self hakiosNoMeshStages];
}
- (void)setMeshTextures:(const id *)textures withRange:(NSRange)range
{
	(void)textures; (void)range;
	[self hakiosNoMeshStages];
}
- (void)setMeshSamplerState:(id)sampler atIndex:(NSUInteger)index
{
	(void)sampler; (void)index;
	[self hakiosNoMeshStages];
}
- (void)setMeshSamplerState:(id)sampler
		lodMinClamp:(float)lodMin
		lodMaxClamp:(float)lodMax
		    atIndex:(NSUInteger)index
{
	(void)sampler; (void)lodMin; (void)lodMax; (void)index;
	[self hakiosNoMeshStages];
}
- (void)setMeshSamplerStates:(const id *)samplers withRange:(NSRange)range
{
	(void)samplers; (void)range;
	[self hakiosNoMeshStages];
}
- (void)setMeshSamplerStates:(const id *)samplers
		lodMinClamps:(const float *)lodMin
		lodMaxClamps:(const float *)lodMax
		   withRange:(NSRange)range
{
	(void)samplers; (void)lodMin; (void)lodMax; (void)range;
	[self hakiosNoMeshStages];
}
- (void)setMeshVisibleFunctionTable:(id)table atBufferIndex:(NSUInteger)index
{
	(void)table; (void)index;
	[self hakiosNoMeshStages];
}
- (void)setMeshVisibleFunctionTables:(const id *)tables withBufferRange:(NSRange)range
{
	(void)tables; (void)range;
	[self hakiosNoMeshStages];
}
- (void)setMeshIntersectionFunctionTables:(const id *)tables withBufferRange:(NSRange)range
{
	(void)tables; (void)range;
	[self hakiosNoMeshStages];
}
/*
 * The last four of the mesh group are OPTIONAL members of <MTLRenderCommandEncoderSPI>, and
 * optional is the worse case rather than the lighter one: an optional method is the one
 * Apple asks about with respondsToSelector: before sending it, and an abstract entry in
 * _MTLCommandEncoder makes that question answer YES. So the probe passes, the call goes
 * out, and the abort names our class for a method we were never asked to have. Overriding
 * them turns the yes into a yes that is true.
 */
- (void)setMeshIntersectionFunctionTable:(id)table atBufferIndex:(NSUInteger)index
{
	(void)table; (void)index;
	[self hakiosNoMeshStages];
}
- (void)setObjectIntersectionFunctionTable:(id)table atBufferIndex:(NSUInteger)index
{
	(void)table; (void)index;
	[self hakiosNoMeshStages];
}
- (void)setMeshAccelerationStructure:(id)structure atBufferIndex:(NSUInteger)index
{
	(void)structure; (void)index;
	[self hakiosNoMeshStages];
}
- (void)setObjectAccelerationStructure:(id)structure atBufferIndex:(NSUInteger)index
{
	(void)structure; (void)index;
	[self hakiosNoMeshStages];
}

/* A split handler is called when Metal splits one render pass into several submissions,
 * which this driver never does: a pass is one draw list and one submission. */
- (void)addSplitHandler:(void (^)(id, NSUInteger, NSUInteger))handler
{
	(void)handler;
	RW_ONCE("a render-pass split handler was installed; this driver never "
		"splits a pass, so it will not be called\n");
}

/*
 * Ending a pass is Apple's bookkeeping, and this override used to skip it.
 * `_MTLCommandEncoder` RETAINS the command buffer in -initWithCommandBuffer: -- the
 * designated initialiser this driver sends to super -- and releases it in exactly one place,
 * the tail of its own -endEncoding (0x181a1f4a8: `objc_release(_commandBuffer);
 * _commandBuffer = nil`). An override that does nothing leaves that ivar set, and Apple's
 * -dealloc checks it:
 *
 *   0x181a1e5f4  cbz x8, +124      ; _commandBuffer nil -> nothing to say
 *   0x181a1e610  MTLReportFailure(0, "-[_MTLCommandEncoder dealloc]", 131,
 *                                 @"Command encoder released without endEncoding")
 *
 * and MTLReportFailure here is an abort(). That is the whole of logs/214841-run.log: that
 * line 86 times and 43 aborts of backboardd, one every ten seconds, all from
 * CA::OGL::MetalContext::warmup_shaders -- which for each attachment combination it warms
 * opens a render encoder, ends it immediately, and pops the autorelease pool it made it in
 * (0x188476304, 0x188476308, then the pop whose return address is +1064). So every warmed
 * pass cost one abort. It also leaked a retain on every command buffer any encoder touched,
 * which is the quieter half of the same mistake.
 *
 * So the superclass is called, and what that runs for us is measured rather than hoped --
 * every step is Apple's own code, and the long middle of the function is skipped:
 *
 *   [_commandBuffer executeSynchronizationNotifications:1]   real; our list is empty
 *   [_commandBuffer setCurrentCommandEncoder:nil]            real; an ivar write
 *   _isProgressTrackingEncoder is 0, so no short cut through, and then
 *   [_commandBuffer errorOptions] with bit 0 clear jumps straight to the tail
 *   objc_release(_commandBuffer); _commandBuffer = nil
 *
 * Calling it twice is safe: the second time every message goes to a nil ivar and the release
 * is a release of nil. The one branch not taken is framework-assisted error tracking
 * (`errorOptions` bit 0, MTLCommandBufferErrorOptionEncoderExecutionStatus): it would build
 * an `_MTLCommandBufferEncoderInfo` and ask this encoder -getDriverUniqueID, which is a
 * one-instruction forward to -globalTraceObjectID. Nothing here turns that option on, and if
 * something ever does, that selector is where to look.
 *
 * What this deliberately does NOT do is seal the encoder. Metal calls encoding after
 * -endEncoding undefined, and this driver would still record it; refusing that is separate
 * work and nothing has asked for it.
 */
- (void)endEncoding
{
	if (_drew && _b2lLastDraw != nil) {   /* B2L (B1L-0329): tile memory -- dropped after the pass's last draw */
		_b2lLastDraw->b2lDiscardMask = _b2lDiscardMask;
		_b2lLastDraw->b2lDiscardDepth = _b2lDiscardDepth;
	}
	_b2lLastDraw = nil;
	/* B2L (B1L-0070): a pass that clears and draws nothing still clears (Metal's load action is the pass's) */
	if (!_drew && (_clears || _clearsDepth || _clearsStencil)) {
		HakiosMetalWork *work = [[HakiosMetalWork alloc] init];

		work->clearOnly = YES;
		work->colorCount = _colorCount;
		for (unsigned i = 0; i < _colorCount; i++) {
			work->color[i] = _color[i];
		}
		work->clears = _clears;
		for (unsigned i = 0; i < 4; i++) {
			work->clearColor[i] = _clearColor[i];
		}
		work->clearMask = _clearMask;   /* B2L (B1L-0129) */
		work->b2lDontCare = _b2lDontCare;   /* B2L (B1L-0485) */
		memcpy(work->clearColors, _clearColors, sizeof(_clearColors));
		work->depth = _depth;
		work->clearDepth = _clearDepth;
		work->clearStencil = _clearStencil;
		work->clearsDepth = _clearsDepth;
		work->clearsStencil = _clearsStencil;
		[_commandBuffer recordWork:work];
		[work release];
		_clears = _clearsDepth = _clearsStencil = NO;
		_b2lDontCare = 0;   /* B2L (B1L-0485): the first draw only, as the clears */
	}
	for (unsigned i = 0; i < _colorCount && i < 8; i++) {   /* B2L (B1L-0245): the multisample resolves */
		if (_b2lResolve[i] == nil || _color[i] == nil) {
			continue;
		}
		HakiosMetalWork *work = [[HakiosMetalWork alloc] init];
		work->blitOp = 1;
		work->blitSrc = _color[i];
		work->blitDst = _b2lResolve[i];
		work->blitSize[0] = (unsigned)MIN([_color[i] width], [_b2lResolve[i] width]);
		work->blitSize[1] = (unsigned)MIN([_color[i] height], [_b2lResolve[i] height]);
		work->blitSize[2] = 1;
		[_commandBuffer recordWork:work];
		[work release];
	}
	[self rwDropAll];   /* the recorded work holds its own */
	[super endEncoding];
}

@end

@implementation HakiosMetalComputeEncoder {
	HakiosMetalCommandBuffer *_commandBuffer;   /* not retained: it owns the encoder's life */
	HakiosMetalComputePipeline *_pipeline;
	id _buffers[RW_MAX_BUFFERS];
	NSUInteger _offsets[RW_MAX_BUFFERS];
	id _textures[RW_MAX_BUFFERS];
	id _samplers[RW_MAX_BUFFERS];
	unsigned _highest, _highestTexture, _highestSampler;
	unsigned _threadgroupBytes;   /* B2L (B1L-0092) */
	unsigned _partialThreads[3];  /* B2L: HakiosMetalWork's threads, for the dispatch being encoded */
	BOOL _complained;
}

- (instancetype)initWithHakiosCommandBuffer:(HakiosMetalCommandBuffer *)commandBuffer
{
	/* the initialiser IOGPUMetalCommandEncoder sends to super (0x1ec171d14 -> 0x181a1ee6c) */
	self = [super initWithCommandBuffer:commandBuffer];
	if (self == nil) {
		return nil;
	}
	_commandBuffer = commandBuffer;
	return self;
}

- (void)rwDropAll   /* beyond2lte: what rw_hold keeps */
{
	rw_drop((id *)&_pipeline, 1);
	rw_drop(_buffers, RW_MAX_BUFFERS);
	rw_drop(_textures, RW_MAX_BUFFERS);
	rw_drop(_samplers, RW_MAX_BUFFERS);
}

- (void)dealloc
{
	[self rwDropAll];
	[super dealloc];
}

- (id)device { return [_commandBuffer device]; }

- (void)setComputePipelineState:(id)state
{
	rw_hold((id *)&_pipeline, state);
}

- (void)setBuffer:(id)buffer offset:(NSUInteger)offset atIndex:(NSUInteger)index
{
	if (index >= RW_MAX_BUFFERS) {
		rw_print("buffer index %lu is past this driver's %d\n",
		         (unsigned long)index, RW_MAX_BUFFERS);
		return;
	}
	/* The offset is RECORDED and judged at the dispatch, as the render encoder's is.
	 * An argument buffer is bound through this call with an offset of its own -- which
	 * encoding in that buffer to read -- and a plain buffer argument with one is an
	 * application packing several blocks into an allocation, which is served: the
	 * library takes a `constant` binding at any offset (uploading the block when the
	 * GPU cannot fetch from that offset) and refuses a `device` one the GPU cannot
	 * fetch from, by name, where the shader's own address space is in hand. */
	rw_hold(&_buffers[index], buffer);
	_offsets[index] = offset;
	if (index + 1 > _highest) {
		_highest = (unsigned)index + 1;
	}
}

- (void)setTexture:(id)texture atIndex:(NSUInteger)index
{
	if (index >= RW_MAX_BUFFERS) {
		rw_print("texture index %lu is past this driver's %d\n",
		         (unsigned long)index, RW_MAX_BUFFERS);
		return;
	}
	rw_hold(&_textures[index], texture);
	if (index + 1 > _highestTexture) {
		_highestTexture = (unsigned)index + 1;
	}
}

- (void)setTextures:(const id *)textures withRange:(NSRange)range
{
	for (NSUInteger i = 0; i < range.length; i++) {
		[self setTexture:textures[i] atIndex:range.location + i];
	}
}

- (void)setSamplerState:(id)sampler atIndex:(NSUInteger)index
{
	if (index >= RW_MAX_BUFFERS) {
		rw_print("sampler index %lu is past this driver's %d\n",
		         (unsigned long)index, RW_MAX_BUFFERS);
		return;
	}
	rw_hold(&_samplers[index], sampler);
	if (index + 1 > _highestSampler) {
		_highestSampler = (unsigned)index + 1;
	}
}

/* Metal lets a binding narrow the sampler's lod range. The compiler library takes the range
 * when the sampler is made, so honouring it here would need a second sampler object; until
 * it does, saying nothing would silently sample the wrong level. */
- (void)setSamplerState:(id)sampler
	    lodMinClamp:(float)lodMin
	    lodMaxClamp:(float)lodMax
		atIndex:(NSUInteger)index
{
	if (!_complained && (lodMin != 0.0f || lodMax < 1000.0f)) {
		rw_print("a per-binding lod clamp (%g..%g) is not implemented; the "
		         "sampler's own range is used instead\n", (double)lodMin, (double)lodMax);
		_complained = YES;
	}
	[self setSamplerState:sampler atIndex:index];
}

- (void)setSamplerStates:(const id *)samplers withRange:(NSRange)range
{
	for (NSUInteger i = 0; i < range.length; i++) {
		[self setSamplerState:samplers[i] atIndex:range.location + i];
	}
}

/* Metal's own shorthand for small constant data; it is a buffer here, because that is what
 * the shader's binding is. */
- (void)setBytes:(const void *)bytes length:(NSUInteger)length atIndex:(NSUInteger)index
{
	id buffer = [[self device] newBufferWithBytes:bytes length:length options:0];

	if (buffer != nil) {
		[self setBuffer:[buffer autorelease] offset:0 atIndex:index];
	}
}

- (void)dispatchThreadgroups:(MTLSize)groups threadsPerThreadgroup:(MTLSize)size
{
	HakiosMetalWork *work = [[HakiosMetalWork alloc] init];

	if (_pipeline == nil || _complained) {
		rw_print("this dispatch has %s and is dropped\n",
		         _pipeline == nil ? "no pipeline state" : "a binding this driver refused");
		[work release];
		return;
	}
	if (_pipeline == b2l_sumluma_pipe && b2l_sumluma_pipe != nil) {   /* B2L (B1L-0328, diagnostic) */
		static id prev;
		static NSUInteger prev_off;
		static int said;
		if (prev != nil && said < 30 && [prev respondsToSelector:@selector(contents)] && [prev contents] != NULL) {
			const float *v = (const float *)((const uint8_t *)[prev contents] + prev_off);
			said++;
			b2l_say("B2L LUMA: %s #%d average luma (last dispatch) %.4f %.4f %.4f %.4f", getprogname(), said,
			        (double)v[0], (double)v[1], (double)v[2], (double)v[3]);
		}
		[prev release];
		prev = [_buffers[2] retain];
		prev_off = _offsets[2];
	}
	work->pipeline = _pipeline;
	work->count = _highest;
	work->textureCount = _highestTexture;
	work->samplerCount = _highestSampler;
	work->threadgroupBytes = _threadgroupBytes;
	for (unsigned i = 0; i < _highest; i++) {
		work->buffers[i] = _buffers[i];
		work->bufferOffsets[i] = (size_t)_offsets[i];
	}
	for (unsigned i = 0; i < _highestTexture; i++) {
		work->textures[i] = _textures[i];
	}
	for (unsigned i = 0; i < _highestSampler; i++) {
		work->samplers[i] = _samplers[i];
	}
	work->groups[0] = (unsigned)groups.width;
	work->groups[1] = (unsigned)groups.height;
	work->groups[2] = (unsigned)groups.depth;
	work->size[0] = (unsigned)size.width;
	work->size[1] = (unsigned)size.height;
	work->size[2] = (unsigned)size.depth;
	memcpy(work->threads, _partialThreads, sizeof(work->threads));
	[_commandBuffer recordWork:work];
	[work release];
}

/* Metal counts threads here and threadgroups above; the division is Metal's own. A grid
 * that does not divide evenly goes to the library in threads (B2L: rwa_dispatch_threads
 * leaves out the ones past its end; until 2026-12-23 the whole dispatch was dropped here,
 * which cost the Space wallpaper its mesh and its blur). */
- (void)dispatchThreads:(MTLSize)threads threadsPerThreadgroup:(MTLSize)size
{
	MTLSize groups;

	if (size.width == 0 || size.height == 0 || size.depth == 0) {
		rw_print("a dispatch of %lux%lux%lu threads in groups of no size is dropped\n",
		         (unsigned long)threads.width, (unsigned long)threads.height, (unsigned long)threads.depth);
		return;
	}
	bool partial = threads.width % size.width != 0 || threads.height % size.height != 0 ||
	    threads.depth % size.depth != 0;
	if (partial && mesa.dispatch_threads == NULL) {
		rw_print("%lux%lux%lu threads do not divide into groups of "
		         "%lux%lux%lu, and this driver does not have the partial-group support "
		         "that would need\n", (unsigned long)threads.width,
		         (unsigned long)threads.height, (unsigned long)threads.depth,
		         (unsigned long)size.width, (unsigned long)size.height,
		         (unsigned long)size.depth);
		return;
	}
	groups.width = (threads.width + size.width - 1) / size.width;
	groups.height = (threads.height + size.height - 1) / size.height;
	groups.depth = (threads.depth + size.depth - 1) / size.depth;
	if (partial) {
		_partialThreads[0] = (unsigned)threads.width;
		_partialThreads[1] = (unsigned)threads.height;
		_partialThreads[2] = (unsigned)threads.depth;
	}
	[self dispatchThreadgroups:groups threadsPerThreadgroup:size];
	memset(_partialThreads, 0, sizeof(_partialThreads));
}

- (void)useResource:(id)resource usage:(NSUInteger)usage { (void)resource; (void)usage; }
- (void)useResources:(const id *)resources count:(NSUInteger)count usage:(NSUInteger)usage
{
	(void)resources; (void)count; (void)usage;
}
- (void)memoryBarrierWithScope:(NSUInteger)scope { (void)scope; }
- (void)setThreadgroupMemoryLength:(NSUInteger)length atIndex:(NSUInteger)index
{
	/* B2L (B1L-0092): the size of the kernel's threadgroup buffer, given to the library at the dispatch
	 * (rwa_set_threadgroup_memory); the translator takes one such buffer, at index 0 */
	if (index == 0)
		_threadgroupBytes = (unsigned)length;
}

/*
 * THE REST OF WHAT <MTLComputeCommandEncoder> AND <MTLComputeCommandEncoderSPI> REQUIRE:
 * 20 methods that had no answer in this chain, each of which was an abort waiting for the
 * first daemon to encode a kernel. Counted by tools/metal/owes.py off the cache, because
 * MTLComputeCommandEncoderSPI is declared in AGXMetalA11.bundle and is in no process here.
 */

/* Served, by forwarding to the singular form -- which is where this driver's refusal of a
 * non-zero buffer offset already lives, so a plural bind inherits it instead of slipping
 * past it. */
- (void)setBufferOffset:(NSUInteger)offset atIndex:(NSUInteger)index
{
	if (index >= RW_MAX_BUFFERS) {
		rw_print("buffer index %lu is past this driver's %d\n",
		         (unsigned long)index, RW_MAX_BUFFERS);
		return;
	}
	/* Metal's rule is that this moves a buffer that is already bound at that index, so
	 * with nothing bound there is nothing to move -- and binding nil here would add an
	 * empty slot to the dispatch's count and make it complain about a buffer nobody
	 * asked for. */
	if (_buffers[index] != nil) {
		[self setBuffer:_buffers[index] offset:offset atIndex:index];
	}
}
- (void)setBuffers:(const id *)buffers
	   offsets:(const NSUInteger *)offsets
	 withRange:(NSRange)range
{
	for (NSUInteger i = 0; i < range.length; i++) {
		[self setBuffer:buffers[i] offset:offsets[i] atIndex:range.location + i];
	}
}
- (void)setSamplerStates:(const id *)samplers
	    lodMinClamps:(const float *)lodMin
	    lodMaxClamps:(const float *)lodMax
	       withRange:(NSRange)range
{
	for (NSUInteger i = 0; i < range.length; i++) {
		[self setSamplerState:samplers[i] lodMinClamp:lodMin[i]
			  lodMaxClamp:lodMax[i] atIndex:range.location + i];
	}
}

/* Served by construction: one ring, one submission per command buffer, in commit order, so
 * the ordering a barrier or a fence asks for is the only ordering there is. Residency is
 * the same answer as on the render encoder: every allocation is resident for its lifetime. */
- (void)memoryBarrierWithResources:(const id *)resources count:(NSUInteger)count
{
	(void)resources; (void)count;
}
- (void)updateFence:(id)fence  { (void)fence; }
- (void)waitForFence:(id)fence { (void)fence; }
- (void)useHeap:(id)heap       { (void)heap; }
- (void)useHeaps:(const id *)heaps count:(NSUInteger)count { (void)heaps; (void)count; }
- (void)sampleCountersInBuffer:(id)buffer
		  atSampleIndex:(NSUInteger)index
		    withBarrier:(BOOL)barrier
{
	(void)buffer; (void)index; (void)barrier;   /* the device has no counter sets */
}

/* Declined: there is no debug information for a kernel of ours. nil is what Metal's own
 * driver returns when a pipeline was not built with it, so the caller has this path. */
- (id)newKernelDebugInfo { return nil; }

/* Declined, and each says its name once. An indirect dispatch reads its grid out of GPU
 * memory, which means the size is not known when the command is recorded -- this driver
 * records sizes, so there is nothing to record. A dispatch that vanishes without a word is
 * the worst outcome available, hence the line. */
- (void)dispatchThreadgroupsWithIndirectBuffer:(id)buffer
			  indirectBufferOffset:(NSUInteger)offset
			 threadsPerThreadgroup:(MTLSize)size
{
	(void)buffer; (void)offset; (void)size;
	RW_ONCE("an indirect dispatch is not implemented (the grid lives in GPU "
		"memory and this driver records the grid); this dispatch is dropped\n");
}
- (void)executeCommandsInBuffer:(id)buffer withRange:(NSRange)range
{
	(void)buffer; (void)range;
	RW_ONCE("indirect command buffers are not implemented; the commands in "
		"this one are not executed\n");
}
- (void)executeCommandsInBuffer:(id)buffer
		 indirectBuffer:(id)indirectBuffer
	   indirectBufferOffset:(NSUInteger)offset
{
	(void)buffer; (void)indirectBuffer; (void)offset;
	RW_ONCE("indirect command buffers are not implemented; the commands in "
		"this one are not executed\n");
}
/* The stage-in region is for a kernel whose arguments arrive as [[stage_in]] -- the
 * non-uniform-grid feature. Nothing in the AIR this driver compiles declares one. */
- (void)hakiosNoStageIn
{
	RW_ONCE("a kernel stage-in region is not implemented; the dispatch "
		"covers the whole grid it was given\n");
}
- (void)setStageInRegion:(MTLRegion)region
{
	(void)region;
	[self hakiosNoStageIn];
}
- (void)setStageInRegionWithIndirectBuffer:(id)buffer
		      indirectBufferOffset:(NSUInteger)offset
{
	(void)buffer; (void)offset;
	[self hakiosNoStageIn];
}
- (void)setImageblockWidth:(NSUInteger)width height:(NSUInteger)height
{
	(void)width; (void)height;
	RW_ONCE("imageblocks are not implemented; this kernel's imageblock "
		"size is ignored\n");
}
/* An entry for this exists in _MTLCommandEncoder and it is one of Apple's abstract ones
 * (tools/metal/protometh.py --verdicts), so inheriting it is an abort rather than a
 * default. It is a hint about how the hardware packs threadgroups together; the compiler
 * library decides that for itself and there is nothing here to turn off. */
- (void)setThreadgroupPackingDisabled:(BOOL)disabled { (void)disabled; }

- (void)hakiosNoFunctionTables
{
	RW_ONCE("visible and intersection function tables are not implemented; "
		"this binding is dropped\n");
}
- (void)setVisibleFunctionTable:(id)table atBufferIndex:(NSUInteger)index
{
	(void)table; (void)index;
	[self hakiosNoFunctionTables];
}
- (void)setVisibleFunctionTables:(const id *)tables withBufferRange:(NSRange)range
{
	(void)tables; (void)range;
	[self hakiosNoFunctionTables];
}
- (void)setIntersectionFunctionTable:(id)table atBufferIndex:(NSUInteger)index
{
	(void)table; (void)index;
	[self hakiosNoFunctionTables];
}
- (void)setIntersectionFunctionTables:(const id *)tables withBufferRange:(NSRange)range
{
	(void)tables; (void)range;
	[self hakiosNoFunctionTables];
}

/* The same as the render encoder's, for the same measured reason: the superclass retains the
 * command buffer in the initialiser and releases it only here, and its -dealloc aborts on an
 * encoder released without this. Nothing has deallocated a compute encoder of ours on the
 * phone yet -- the one that aborted 43 times was the render one, out of warmup_shaders -- so
 * this half is the same fix made before it is measured, not after. */
- (void)endEncoding
{
	[self rwDropAll];
	[super endEncoding];
}

@end

/*
 * ---------------------------------------------------------------------------------------
 * MTLArgumentEncoder, which on this driver is a RECORDER and not a writer.
 *
 * Metal's encoder writes one 8-byte handle per member into a plain buffer, and those
 * handles are an Apple GPU's descriptors: a Gallium driver, which binds by index, cannot
 * read them. It also does not need to -- the AIR frontend resolves every member of every
 * set to a binding while translating (docs/air.md 8.2) -- so each -setBuffer:atIndex:
 * here RECORDS (resource, Metal id) against (the destination buffer, the destination
 * offset) in the compiler library, and the draw binds every member the pipeline's shaders
 * declare from those records. The buffer's contents are never read, and an argument
 * buffer the application filled by any other means is REFUSED BY NAME at the draw.
 *
 * Two things are deliberate about this object:
 *
 *   - IT HOLDS NO RECORDS ITSELF. Its state is (buffer, offset), and the records live
 *     with the destination buffer in the library, because that is what Metal's own object
 *     model allows: one buffer holds several encodings at several offsets, each reused
 *     across many draws, and an application may release the encoder and go on drawing
 *     with what it encoded.
 *   - -setArgumentBuffer:offset: DOES NOT CLEAR the encoding at that offset, which is
 *     Metal's behaviour: the bytes an earlier encoding wrote there are still there, so a
 *     second encoding that sets three of five members leaves the other two as they were.
 *
 * The layout comes from the module (`air.indirect_buffer`), so `encodedLength` and
 * `alignment` are Apple's own numbers -- 8 bytes per member the set declares and 8 --
 * which matters because the application allocates its buffer from them and then encodes
 * at multiples of them.
 */
/* B2L (B1L-0122) */
@implementation HakiosMetalBlitEncoder {
	HakiosMetalCommandBuffer *_commandBuffer;   /* not retained: it owns the encoder's life */
}

- (instancetype)initWithCommandBuffer:(id)commandBuffer
{
	self = [super initWithCommandBuffer:commandBuffer];
	if (self != nil) {
		_commandBuffer = commandBuffer;
	}
	return self;
}

- (id)device { return [_commandBuffer device]; }

- (HakiosMetalWork *)b2lBlit:(unsigned)op
{
	HakiosMetalWork *work = [[HakiosMetalWork alloc] init];
	work->blitOp = op;
	return work;
}

- (void)b2lRecord:(HakiosMetalWork *)work
{
	[_commandBuffer recordWork:work];
	[work release];
}

- (void)copyFromTexture:(id)src sourceSlice:(NSUInteger)ss sourceLevel:(NSUInteger)sl sourceOrigin:(MTLOrigin)so
	     sourceSize:(MTLSize)size toTexture:(id)dst destinationSlice:(NSUInteger)ds destinationLevel:(NSUInteger)dl
      destinationOrigin:(MTLOrigin)dorig
{
	if (src == nil || dst == nil || size.width == 0 || size.height == 0 || size.depth == 0) {
		return;
	}
	(void)b2l_texture_take_stale(dst);   /* B2L (B1L-0315): written by a copy from here on */
	HakiosMetalWork *work = [self b2lBlit:1];
	work->blitSrc = src;
	work->blitDst = dst;
	work->blitSrcSlice = (unsigned)ss;
	work->blitSrcLevel = (unsigned)sl;
	work->blitSrcOrigin[0] = (unsigned)so.x;
	work->blitSrcOrigin[1] = (unsigned)so.y;
	work->blitSrcOrigin[2] = (unsigned)so.z;
	work->blitSize[0] = (unsigned)size.width;
	work->blitSize[1] = (unsigned)size.height;
	work->blitSize[2] = (unsigned)size.depth;
	work->blitDstSlice = (unsigned)ds;
	work->blitDstLevel = (unsigned)dl;
	work->blitDstOrigin[0] = (unsigned)dorig.x;
	work->blitDstOrigin[1] = (unsigned)dorig.y;
	work->blitDstOrigin[2] = (unsigned)dorig.z;
	{
		static unsigned said;
		if (said < 8) {
			said++;
			rw_print("B2L BLIT: texture copy %lux%lu from level %lu of a %lux%lu to level %lu of a %lux%lu\n",
				 (unsigned long)size.width, (unsigned long)size.height, (unsigned long)sl,
				 (unsigned long)[src width], (unsigned long)[src height], (unsigned long)dl,
				 (unsigned long)[dst width], (unsigned long)[dst height]);
		}
	}
	[self b2lRecord:work];
}

- (void)copyFromTexture:(id)src sourceSlice:(NSUInteger)ss sourceLevel:(NSUInteger)sl sourceOrigin:(MTLOrigin)so
	     sourceSize:(MTLSize)size toTexture:(id)dst destinationSlice:(NSUInteger)ds destinationLevel:(NSUInteger)dl
      destinationOrigin:(MTLOrigin)dorig options:(NSUInteger)options
{
	(void)options;   /* the PVRTC row options: no such format here */
	[self copyFromTexture:src sourceSlice:ss sourceLevel:sl sourceOrigin:so sourceSize:size toTexture:dst
	     destinationSlice:ds destinationLevel:dl destinationOrigin:dorig];
}

- (void)copyFromTexture:(id)src sourceSlice:(NSUInteger)ss sourceLevel:(NSUInteger)sl toTexture:(id)dst
       destinationSlice:(NSUInteger)ds destinationLevel:(NSUInteger)dl sliceCount:(NSUInteger)slices
	     levelCount:(NSUInteger)levels
{
	for (NSUInteger l = 0; l < levels; l++) {
		NSUInteger w = MAX([src width] >> (sl + l), 1ul), h = MAX([src height] >> (sl + l), 1ul);
		NSUInteger d = [src textureType] == MTLTextureType3D ? MAX([src depth] >> (sl + l), 1ul) : 1;
		for (NSUInteger i = 0; i < slices; i++) {
			[self copyFromTexture:src sourceSlice:ss + i sourceLevel:sl + l sourceOrigin:MTLOriginMake(0, 0, 0)
				   sourceSize:MTLSizeMake(w, h, d) toTexture:dst destinationSlice:ds + i
			     destinationLevel:dl + l destinationOrigin:MTLOriginMake(0, 0, 0)];
		}
	}
}

- (void)copyFromTexture:(id)src toTexture:(id)dst
{
	NSUInteger levels = MIN([src mipmapLevelCount], [dst mipmapLevelCount]);
	NSUInteger slices = MIN([src arrayLength], [dst arrayLength]);
	if ([src textureType] == MTLTextureTypeCube || [src textureType] == MTLTextureTypeCubeArray) {
		slices *= 6;
	}
	[self copyFromTexture:src sourceSlice:0 sourceLevel:0 toTexture:dst destinationSlice:0 destinationLevel:0
		   sliceCount:MAX(slices, 1ul) levelCount:MAX(levels, 1ul)];
}

- (void)generateMipmapsForTexture:(id)texture
{
	if (texture == nil) {
		return;
	}
	HakiosMetalWork *work = [self b2lBlit:2];
	work->blitDst = texture;
	[self b2lRecord:work];
}

- (void)copyFromBuffer:(id)src sourceOffset:(NSUInteger)so toBuffer:(id)dst destinationOffset:(NSUInteger)doff
		  size:(NSUInteger)size
{
	if (src == nil || dst == nil || size == 0) {
		return;
	}
	HakiosMetalWork *work = [self b2lBlit:3];
	work->blitSrc = src;
	work->blitDst = dst;
	work->blitSrcOffset = so;
	work->blitDstOffset = doff;
	work->blitLength = size;
	[self b2lRecord:work];
}

- (void)fillBuffer:(id)buffer range:(NSRange)range value:(uint8_t)value
{
	if (buffer == nil || range.length == 0) {
		return;
	}
	HakiosMetalWork *work = [self b2lBlit:4];
	work->blitDst = buffer;
	work->blitDstOffset = range.location;
	work->blitLength = range.length;
	work->blitValue = value;
	[self b2lRecord:work];
}

/* copies between a buffer and a texture: not implemented yet, said once each rather than dropped silently */
- (void)copyFromBuffer:(id)b sourceOffset:(NSUInteger)o sourceBytesPerRow:(NSUInteger)r sourceBytesPerImage:(NSUInteger)i
	    sourceSize:(MTLSize)s toTexture:(id)t destinationSlice:(NSUInteger)ds destinationLevel:(NSUInteger)dl
     destinationOrigin:(MTLOrigin)dorig
{
	/* B2L (B1L-0243): recorded and run in order like the other copies (it was dropped since B1L-0122) */
	(void)i;
	if (b == nil || t == nil || s.width == 0 || s.height == 0) {
		return;
	}
	(void)b2l_texture_take_stale(t);   /* B2L (B1L-0315) */
	HakiosMetalWork *work = [self b2lBlit:5];
	work->blitSrc = b;
	work->blitDst = t;
	work->blitSrcOffset = o;
	work->blitRowBytes = r;
	work->blitSize[0] = (unsigned)s.width;
	work->blitSize[1] = (unsigned)s.height;
	work->blitSize[2] = (unsigned)MAX(s.depth, 1ul);
	work->blitDstSlice = (unsigned)ds;
	work->blitDstLevel = (unsigned)dl;
	work->blitDstOrigin[0] = (unsigned)dorig.x;
	work->blitDstOrigin[1] = (unsigned)dorig.y;
	work->blitDstOrigin[2] = (unsigned)dorig.z;
	[self b2lRecord:work];
}
- (void)copyFromBuffer:(id)b sourceOffset:(NSUInteger)o sourceBytesPerRow:(NSUInteger)r sourceBytesPerImage:(NSUInteger)i
	    sourceSize:(MTLSize)s toTexture:(id)t destinationSlice:(NSUInteger)ds destinationLevel:(NSUInteger)dl
     destinationOrigin:(MTLOrigin)dorig options:(NSUInteger)options
{
	(void)options;
	[self copyFromBuffer:b sourceOffset:o sourceBytesPerRow:r sourceBytesPerImage:i sourceSize:s toTexture:t
	    destinationSlice:ds destinationLevel:dl destinationOrigin:dorig];
}
- (void)copyFromTexture:(id)t sourceSlice:(NSUInteger)ss sourceLevel:(NSUInteger)sl sourceOrigin:(MTLOrigin)so
	     sourceSize:(MTLSize)s toBuffer:(id)b destinationOffset:(NSUInteger)o destinationBytesPerRow:(NSUInteger)r
   destinationBytesPerImage:(NSUInteger)i
{
	(void)i;   /* B2L (B1L-0243): recorded, as the buffer-to-texture copy above */
	if (b == nil || t == nil || s.width == 0 || s.height == 0) {
		return;
	}
	b2l_rd_copy++;   /* B1L-0325 */
	b2l_rd_cw = (unsigned)s.width; b2l_rd_ch = (unsigned)s.height; b2l_rd_cfmt = (unsigned)[t pixelFormat];
	HakiosMetalWork *work = [self b2lBlit:6];
	work->blitSrc = t;
	work->blitDst = b;
	work->blitDstOffset = o;
	work->blitRowBytes = r;
	work->blitSize[0] = (unsigned)s.width;
	work->blitSize[1] = (unsigned)s.height;
	work->blitSize[2] = (unsigned)MAX(s.depth, 1ul);
	work->blitSrcSlice = (unsigned)ss;
	work->blitSrcLevel = (unsigned)sl;
	work->blitSrcOrigin[0] = (unsigned)so.x;
	work->blitSrcOrigin[1] = (unsigned)so.y;
	work->blitSrcOrigin[2] = (unsigned)so.z;
	[self b2lRecord:work];
}
- (void)copyFromTexture:(id)t sourceSlice:(NSUInteger)ss sourceLevel:(NSUInteger)sl sourceOrigin:(MTLOrigin)so
	     sourceSize:(MTLSize)s toBuffer:(id)b destinationOffset:(NSUInteger)o destinationBytesPerRow:(NSUInteger)r
   destinationBytesPerImage:(NSUInteger)i options:(NSUInteger)options
{
	(void)options;
	[self copyFromTexture:t sourceSlice:ss sourceLevel:sl sourceOrigin:so sourceSize:s toBuffer:b destinationOffset:o
       destinationBytesPerRow:r destinationBytesPerImage:i];
}

/* nothing to do on this device: one memory, coherent through the write-combined mappings, no fences between encoders */
- (void)synchronizeResource:(id)resource { (void)resource; }
- (void)synchronizeTexture:(id)texture slice:(NSUInteger)slice level:(NSUInteger)level
{
	(void)texture; (void)slice; (void)level;
}
- (void)optimizeContentsForGPUAccess:(id)texture { (void)texture; }
- (void)optimizeContentsForCPUAccess:(id)texture { (void)texture; }
- (void)optimizeContentsForGPUAccess:(id)texture slice:(NSUInteger)slice level:(NSUInteger)level
{
	(void)texture; (void)slice; (void)level;
}
- (void)optimizeContentsForCPUAccess:(id)texture slice:(NSUInteger)slice level:(NSUInteger)level
{
	(void)texture; (void)slice; (void)level;
}
- (void)updateFence:(id)fence { (void)fence; }
- (void)waitForFence:(id)fence { (void)fence; }
@end

@implementation HakiosMetalArgumentEncoder {
	HakiosMetalDevice *_owner;         /* not retained: the device owns everything here */
	NSString *_label;
	struct rwa_argbuf_layout _layout;
	BOOL _fromModule;                   /* the layout came from a shader, not descriptors */
	HakiosMetalBuffer *_destination;   /* what -setArgumentBuffer:offset: named */
	NSUInteger _offset;
	BOOL _complained;
}

/* Conformance declared at runtime, as the device's MTLDeviceSPI is and for the same
 * reason: an application (or Metal's own validation) may ask conformsToProtocol: before
 * it sends anything, and the protocol is only in the process once Metal is. Every method
 * it requires is answered below -- some of them by declining out loud, which is an answer
 * and not an absence. */
+ (void)load
{
	Protocol *p = objc_getProtocol("MTLArgumentEncoder");

	if (p != NULL && !class_conformsToProtocol(self, p) && !class_addProtocol(self, p)) {
		rw_print("class_addProtocol(MTLArgumentEncoder) refused\n");
	}
}

- (instancetype)initWithHakiosDevice:(HakiosMetalDevice *)device
			       layout:(const struct rwa_argbuf_layout *)layout
			   fromModule:(BOOL)fromModule
{
	self = [super init];
	if (self == nil) {
		return nil;
	}
	_owner = device;
	_layout = *layout;
	_fromModule = fromModule;
	return self;
}

- (void)dealloc
{
	[_label release];
	[_destination release];
	[super dealloc];
}

- (id)device       { return _owner; }
- (NSString *)label { return _label; }
- (void)setLabel:(NSString *)label
{
	[_label release];
	_label = [label copy];
}

/* The two numbers an application allocates from, and they are the module's own: 8 bytes
 * per member the set declares, used by this shader or not (air_metal.h). A length of ours
 * that was too small would have the application overlapping its own encodings. */
- (NSUInteger)encodedLength { return _layout.encoded_length; }
- (NSUInteger)alignment     { return _layout.alignment; }

/* Not part of MTLArgumentEncoder: what this encoder is for, so a test can read back the
 * mapping between Metal's [[id(n)]] and the index the GPU is programmed with instead of
 * trusting it. Metal's own pipeline reflection would report the same thing. */
- (NSUInteger)hakiosMemberCount { return _layout.member_count; }
- (NSUInteger)hakiosMetalIndex  { return _layout.metal_index; }
- (BOOL)hakiosMember:(NSUInteger)i id:(NSUInteger *)mid kind:(NSUInteger *)kind
		index:(NSUInteger *)index
{
	if (i >= _layout.member_count) {
		return NO;
	}
	if (mid != NULL) {
		*mid = _layout.members[i].id;
	}
	if (kind != NULL) {
		*kind = _layout.members[i].kind;
	}
	if (index != NULL) {
		*index = _layout.members[i].index;
	}
	return YES;
}

/*
 * The destination. Metal checks the offset against the buffer's length and the encoder's
 * alignment, and so does this -- an application that encodes at an unaligned offset has
 * allocated its buffer from something other than -encodedLength, and every record made
 * afterwards would be keyed by an offset the draw will never look up.
 */
- (void)setArgumentBuffer:(id)buffer offset:(NSUInteger)offset
{
	if (buffer != nil && ![buffer isKindOfClass:[HakiosMetalBuffer class]]) {
		rw_print("the argument buffer is a %s and not one of ours, so "
		         "nothing can be encoded into it\n",
		         class_getName(object_getClass(buffer)));
		[_destination release];
		_destination = nil;
		return;
	}
	if (buffer != nil && [buffer mesaBuffer] == NULL) {
		rw_print("the argument buffer did not come from the compiler "
		         "library, so nothing can be encoded into it\n");
		[_destination release];
		_destination = nil;
		return;
	}
	if (buffer != nil && _layout.alignment != 0 && offset % _layout.alignment != 0) {
		rw_print("an argument buffer offset of %lu is not a multiple of "
		         "this encoder's alignment (%u), so the draw would look for the "
		         "encoding somewhere else\n", (unsigned long)offset, _layout.alignment);
		[_destination release];
		_destination = nil;
		return;
	}
	/* Retained, unlike the other back-pointers in this file, and for a measured
	 * reason: the records live in the compiler library WITH that buffer, so an
	 * application that released it while this encoder still pointed at it would have
	 * rwa_buffer_destroy free the records (and scrub them out of everyone else's) and
	 * leave this object holding a freed MTLBuffer to send -mesaBuffer to. Metal's own
	 * encoder outliving its argument buffer is an application's mistake; a crash in
	 * the driver is ours. */
	[buffer retain];
	[_destination release];
	_destination = buffer;
	_offset = offset;
}

/* Metal's array form: the same destination with an element's worth of offset added. The
 * arithmetic is Metal's own -- encodedLength per element -- and it is here rather than
 * declined because an application that encodes an ARRAY of sets is doing nothing this
 * driver cannot record. */
- (void)setArgumentBuffer:(id)buffer startOffset:(NSUInteger)offset
	     arrayElement:(NSUInteger)element
{
	[self setArgumentBuffer:buffer offset:offset + element * _layout.encoded_length];
}

/* Whether this encoder is in a state to record, said once per site: an id past the set's
 * own members is the mistake worth naming, because Metal would write a handle into the
 * buffer and the shader would read a descriptor that is not there. */
/* B2L: the member with this [[id(n)]]: ids may have gaps, and a set may hold values between its descriptors */
- (const struct rwa_argbuf_member *)b2lMember:(NSUInteger)index
{
	if (index < _layout.member_count && _layout.members[index].id == index) {
		return &_layout.members[index];
	}
	for (unsigned i = 0; i < _layout.member_count; i++) {
		if (_layout.members[i].id == index) {
			return &_layout.members[i];
		}
	}
	return NULL;
}

/* B2L: the place the library's records are kept by */
- (unsigned)b2lPlace:(NSUInteger)index { return [self b2lMember:index]->offset / 8; }

- (BOOL)hakiosReady:(NSUInteger)index for:(const char *)what
{
	if (_destination == nil) {
		if (!_complained) {
			rw_print("%s was encoded at id %lu with no argument buffer "
			         "set (Metal's -setArgumentBuffer:offset: has to name one "
			         "first)\n", what, (unsigned long)index);
			_complained = YES;
		}
		return NO;
	}
	if ([self b2lMember:index] == NULL) {
		/* Which of the two layouts this is matters to whoever reads the line: a
		 * shader's set is the shader's business and an application cannot change
		 * it, while a set described with MTLArgumentDescriptors is the
		 * application's own and the id it just used is one it did not describe. */
		rw_print("%s was encoded at id %lu of %s that declares %u member%s\n", what,
		         (unsigned long)index,
		         _fromModule ? "a set a shader declares" : "an encoder this "
		                       "application described",
		         _layout.member_count, _layout.member_count == 1 ? "" : "s");
		return NO;
	}
	return YES;
}

/*
 * The three that record. The KIND is the call, as it is in Metal; a member encoded with
 * the wrong one is refused at the draw, by name, where the shader's own declaration is in
 * hand -- not here, because one buffer may be encoded for a set this driver has never
 * seen a shader for.
 *
 * The library's sentence is passed through rather than replaced: it names the id and what
 * went wrong with it.
 */
- (void)setBuffer:(id)buffer offset:(NSUInteger)offset atIndex:(NSUInteger)index
{
	B2L_MESA_SCOPE();   /* B2L (B1L-0259) */
	char why[512] = { 0 };

	if (![self hakiosReady:index for:"a buffer"]) {
		return;
	}
	if (buffer != nil && ![buffer isKindOfClass:[HakiosMetalBuffer class]]) {
		rw_print("the buffer encoded at id %lu is a %s and not one of "
		         "ours\n", (unsigned long)index,
		         class_getName(object_getClass(buffer)));
		return;
	}
	if (mesa.argbuf_encode_buffer([_destination mesaBuffer], _offset, [self b2lPlace:index],
				      [buffer mesaBuffer], offset, why, sizeof(why)) != 0) {
		rw_print("%s\n", why);
	}
}

- (void)setBuffers:(const id *)buffers
	   offsets:(const NSUInteger *)offsets
	 withRange:(NSRange)range
{
	for (NSUInteger i = 0; i < range.length; i++) {
		[self setBuffer:buffers[i] offset:offsets ? offsets[i] : 0
			atIndex:range.location + i];
	}
}

- (void)setTexture:(id)texture atIndex:(NSUInteger)index
{
	B2L_MESA_SCOPE();   /* B2L (B1L-0259) */
	char why[512] = { 0 };

	if (![self hakiosReady:index for:"a texture"]) {
		return;
	}
	if (texture != nil && ![texture isKindOfClass:[HakiosMetalTexture class]]) {
		rw_print("the texture encoded at id %lu is a %s and not one of "
		         "ours\n", (unsigned long)index,
		         class_getName(object_getClass(texture)));
		return;
	}
	if (mesa.argbuf_encode_texture([_destination mesaBuffer], _offset, [self b2lPlace:index],
				       [texture mesaTexture], why, sizeof(why)) != 0) {
		rw_print("%s\n", why);
	}
}

- (void)setTextures:(const id *)textures withRange:(NSRange)range
{
	for (NSUInteger i = 0; i < range.length; i++) {
		[self setTexture:textures[i] atIndex:range.location + i];
	}
}

- (void)setSamplerState:(id)sampler atIndex:(NSUInteger)index
{
	B2L_MESA_SCOPE();   /* B2L (B1L-0259) */
	char why[512] = { 0 };

	if (![self hakiosReady:index for:"a sampler"]) {
		return;
	}
	if (sampler != nil && ![sampler isKindOfClass:[HakiosMetalSampler class]]) {
		rw_print("the sampler encoded at id %lu is a %s and not one of "
		         "ours\n", (unsigned long)index,
		         class_getName(object_getClass(sampler)));
		return;
	}
	if (mesa.argbuf_encode_sampler([_destination mesaBuffer], _offset, [self b2lPlace:index],
				       [sampler mesaSampler], why, sizeof(why)) != 0) {
		rw_print("%s\n", why);
	}
}

- (void)setSamplerStates:(const id *)samplers withRange:(NSRange)range
{
	for (NSUInteger i = 0; i < range.length; i++) {
		[self setSamplerState:samplers[i] atIndex:range.location + i];
	}
}

/*
 * -constantDataAtIndex: is where an application writes a VALUE member -- an `int` or a
 * `float4` inside the set rather than a descriptor -- and it is answered with the real
 * bytes of the argument buffer at that member's place, which is what Metal answers.
 *
 * B2L: and the shader reads them there: a load of a value is a load of the set itself as a
 * constant buffer (air_to_nir.c, argbuf_value_ptr). Until 2026-12-24 such a shader was
 * refused when it was translated.
 */
- (void *)constantDataAtIndex:(NSUInteger)index
{
	if (![self hakiosReady:index for:"constant data"]) {
		return NULL;
	}
	void *bytes = [_destination contents];

	if (bytes == NULL) {
		return NULL;
	}
	return (char *)bytes + _offset + [self b2lMember:index]->offset;
}

/*
 * A SET INSIDE A SET, declined by name. The frontend refuses a nested `air.indirect_buffer`
 * when it translates the shader -- one module of Resident Evil 4's 7 620 has one, the
 * kernel that encodes draws on the GPU -- so an encoder for one would be an object whose
 * records no pipeline could ever ask for.
 */
- (id)newArgumentEncoderForBufferAtIndex:(NSUInteger)index
{
	rw_print("-newArgumentEncoderForBufferAtIndex:%lu asks for an encoder for "
	         "a set INSIDE a set, and this port's frontend refuses a nested argument buffer "
	         "when it translates the shader, so there is nothing to encode for\n",
	         (unsigned long)index);
	return nil;
}

/*
 * The members that are not a buffer, a texture or a sampler. Every one of them is declined
 * BY NAME and for the same reason: the frontend refuses such a member when it translates
 * the shader ("a member that is not a buffer, a texture or a sampler"), so a record here
 * would be a record no draw could use -- and a silent no-op would leave the application
 * believing its set was encoded.
 */
- (void)hakiosNoSuchMember:(const char *)what atIndex:(NSUInteger)index
{
	rw_print("%s was encoded at id %lu of an argument buffer, and this port "
	         "binds a buffer, a texture or a sampler member and refuses the rest when the "
	         "shader is translated; this encoding is dropped\n", what, (unsigned long)index);
}

- (void)setRenderPipelineState:(id)state atIndex:(NSUInteger)index
{
	(void)state;
	[self hakiosNoSuchMember:"a render pipeline state" atIndex:index];
}
- (void)setRenderPipelineStates:(const id *)states withRange:(NSRange)range
{
	(void)states;
	[self hakiosNoSuchMember:"render pipeline states" atIndex:range.location];
}
- (void)setComputePipelineState:(id)state atIndex:(NSUInteger)index
{
	(void)state;
	[self hakiosNoSuchMember:"a compute pipeline state" atIndex:index];
}
- (void)setComputePipelineStates:(const id *)states withRange:(NSRange)range
{
	(void)states;
	[self hakiosNoSuchMember:"compute pipeline states" atIndex:range.location];
}
- (void)setIndirectCommandBuffer:(id)buffer atIndex:(NSUInteger)index
{
	(void)buffer;
	[self hakiosNoSuchMember:"an indirect command buffer" atIndex:index];
}
- (void)setIndirectCommandBuffers:(const id *)buffers withRange:(NSRange)range
{
	(void)buffers;
	[self hakiosNoSuchMember:"indirect command buffers" atIndex:range.location];
}
- (void)setAccelerationStructure:(id)structure atIndex:(NSUInteger)index
{
	(void)structure;
	[self hakiosNoSuchMember:"an acceleration structure" atIndex:index];
}
- (void)setVisibleFunctionTable:(id)table atIndex:(NSUInteger)index
{
	(void)table;
	[self hakiosNoSuchMember:"a visible function table" atIndex:index];
}
- (void)setVisibleFunctionTables:(const id *)tables withRange:(NSRange)range
{
	(void)tables;
	[self hakiosNoSuchMember:"visible function tables" atIndex:range.location];
}
- (void)setIntersectionFunctionTable:(id)table atIndex:(NSUInteger)index
{
	(void)table;
	[self hakiosNoSuchMember:"an intersection function table" atIndex:index];
}
- (void)setIntersectionFunctionTables:(const id *)tables withRange:(NSRange)range
{
	(void)tables;
	[self hakiosNoSuchMember:"intersection function tables" atIndex:range.location];
}

@end

/*
 * ---------------------------------------------------------------------------------------
 * -[MTLFunction newArgumentEncoderWithBufferIndex:], which is a method of METAL'S OWN
 * class and is therefore installed at RUNTIME here rather than written as a category.
 *
 * Two decisions, and the first one is measured. Metal's own implementation cannot work on
 * this port:
 *
 *   -[_MTLFunction newArgumentEncoderWithBufferIndex:] (0x181aef7f4) forwards to
 *   ...reflection:binaryArchives: (0x181aef85c), which asks
 *   -[_MTLFunction reflectionWithOptions:binaryArchives:] (0x181aef458) for the
 *   function's reflection -- and that one calls -compiler, which on this port is
 *   -[_MTLDevice compiler] (0x181aac128), a two-instruction stub answering nil
 *   (docs/metal.md 10.7: everything behind Metal's own compiler is nil here). The
 *   builder then walks `[reflection arguments]`, finds a count of zero, and takes its
 *   failure path (0x181aef924):
 *
 *     MTLReportFailure(0, "-[_MTLFunction newArgumentEncoderWithBufferIndex:reflection:"
 *                      "functionReflection:]", 0x22fc,
 *                      @"bufferIndex %lu does not identify an argument buffer")
 *
 *   and returns nil.
 *
 * So the choice is not between Apple's implementation and ours; it is between nil and an
 * encoder. And what Metal was missing is what this port HAS: -[_MTLFunction bitcodeData]
 * works (docs/metal.md 10.12, checked over all eleven functions of AV1SW.metallib), and
 * the frontend reads the set's layout straight out of those bytes. Resident Evil 4 sends
 * this selector; so does any application that writes `[[id(n)]]` structs in MSL instead
 * of building MTLArgumentDescriptors.
 *
 * The second decision is HOW, and a category is the obvious way and the wrong one: a
 * category on `_MTLFunction` makes this dylib import `_OBJC_CLASS_$__MTLFunction`, and a
 * private class symbol that does not bind is a dylib that does not LOAD -- which would
 * take the whole driver down for every Metal client in the process, not just this
 * selector. The one private class symbol this driver does import,
 * `_OBJC_CLASS_$__MTLDevice`, is imported by IOGPU.framework too and has been measured
 * loading on the phone; `ipsw dyld symaddr -b` finds nothing in the cache that imports
 * _MTLFunction's, so nothing says it would bind. class_replaceMethod needs no symbol at
 * all, and it is the same move ensure_spi already makes for MTLDeviceSPI.
 *
 * What it costs, said plainly: the method is replaced for every MTLFunction in the
 * process, Apple's daemons included. Nothing is lost by that -- the implementation it
 * replaces returns nil for all of them, for the reason above -- and nothing else of
 * _MTLFunction is touched.
 */
static id
rw_function_argument_encoder(id self, SEL cmd, NSUInteger index)
{
	id device = ((id (*)(id, SEL))objc_msgSend)(self, sel_getUid("device"));

	(void)cmd;
	if (![device isKindOfClass:[HakiosMetalDevice class]]) {
		rw_print("-newArgumentEncoderWithBufferIndex: on a function whose device is "
		         "a %s and not ours\n", class_getName(object_getClass(device)));
		return nil;
	}
	return [(HakiosMetalDevice *)device hakiosArgumentEncoderForFunction:self
								  bufferIndex:index];
}

/* The same with Metal's out-parameter, which is answered nil: a reflection object needs
 * Metal's own compiler, and every pipeline path of this driver already says so. */
static id
rw_function_argument_encoder_reflection(id self, SEL cmd, NSUInteger index, id *reflection)
{
	if (reflection != NULL) {
		*reflection = nil;
	}
	return rw_function_argument_encoder(self, cmd, index);
}

/*
 * B2L: -[MTLFunction arguments] and -returnType of a STITCHABLE function.
 *
 * -[_MTLFunctionInternal arguments] (iOS 26.6.2) asks the device's compiler for them when the
 * function's type is 5 (visible), and -compiler is nil here, so both were nil. Core Image reads
 * them for every kernel it is given as source (CIKernelReflection::reflect), took nil for "no
 * arguments", and CIKernelReflection::consolidate then wrote through a null pointer: that is
 * how SBRendererService died when it looked at the colours of a photo wallpaper.
 *
 * The answers are in the function's own metadata and rwa_module_signature reads them. The
 * objects are classes of ours under Metal's public ones: Metal's own are private and made
 * with initialisers that change between releases. The four public classes and the numbers
 * are API; index, active and access are what Metal's own objects say for such a function.
 */
@interface B2LSignatureType : MTLStructType {
	NSUInteger _dataType;
	NSString *_typeName;
	NSArray *_members;
}
- (id)initWithSignature:(const struct rwa_signature_type *)t;
@end
@interface B2LSignatureMember : MTLStructMember {
	B2LSignatureType *_type;
	NSString *_name;
	NSUInteger _offset;
}
- (id)initWithSignature:(const struct rwa_signature_member *)m;
@end
@interface B2LSignatureArgument : MTLArgument {
	B2LSignatureType *_type;
	NSString *_name;
}
- (id)initWithSignature:(const struct rwa_signature_argument *)a;
@end

@implementation B2LSignatureMember
- (id)initWithSignature:(const struct rwa_signature_member *)m
{
	if ((self = [super init]) != nil) {
		struct rwa_signature_type t = { .data_type = m->data_type };

		_type = [[B2LSignatureType alloc] initWithSignature:&t];
		_name = [[NSString alloc] initWithUTF8String:m->name];
		_offset = m->offset;
	}
	return self;
}
- (void)dealloc
{
	[_type release];
	[_name release];
	[super dealloc];
}
- (NSString *)name               { return _name; }
- (NSUInteger)offset             { return _offset; }
- (MTLDataType)dataType          { return [_type dataType]; }
- (id)dataTypeDescription        { return _type; }
- (NSUInteger)argumentIndex      { return 0; }
- (MTLStructType *)structType    { return nil; }   /* a struct inside a struct is not described */
- (MTLArrayType *)arrayType      { return nil; }
- (NSString *)description
{
	return [NSString stringWithFormat:@"%@ dataType %lu offset %lu", _name,
	    (unsigned long)[self dataType], (unsigned long)_offset];
}
@end

@implementation B2LSignatureType
- (id)initWithSignature:(const struct rwa_signature_type *)t
{
	if ((self = [super init]) != nil) {
		_dataType = t->data_type;
		if (_dataType == MTLDataTypeStruct) {
			NSMutableArray *members = [[NSMutableArray alloc] init];

			for (unsigned i = 0; i < t->member_count; i++) {
				id m = [[B2LSignatureMember alloc] initWithSignature:&t->members[i]];

				[members addObject:m];
				[m release];
			}
			_members = members;
			_typeName = [[NSString alloc] initWithUTF8String:t->name];
		}
	}
	return self;
}
- (void)dealloc
{
	[_typeName release];
	[_members release];
	[super dealloc];
}
- (MTLDataType)dataType   { return (MTLDataType)_dataType; }
- (NSString *)typeName    { return _typeName; }
- (NSArray *)members      { return _members; }
- (MTLStructMember *)memberByName:(NSString *)name
{
	for (B2LSignatureMember *m in _members) {
		if ([[m name] isEqualToString:name]) {
			return m;
		}
	}
	return nil;
}
- (NSString *)description
{
	return [NSString stringWithFormat:@"dataType %lu %@ %@", (unsigned long)_dataType,
	    _typeName ?: @"", _members ?: @""];
}
@end

@implementation B2LSignatureArgument
- (id)initWithSignature:(const struct rwa_signature_argument *)a
{
	if ((self = [super init]) != nil) {
		_type = [[B2LSignatureType alloc] initWithSignature:&a->type];
		_name = [[NSString alloc] initWithUTF8String:a->name];
	}
	return self;
}
- (void)dealloc
{
	[_type release];
	[_name release];
	[super dealloc];
}
- (NSString *)name                  { return _name; }
- (NSUInteger)index                 { return 0; }
- (BOOL)isActive                    { return NO; }
- (BOOL)isUsed                      { return NO; }
- (BOOL)isArgument                  { return YES; }
- (NSUInteger)arrayLength           { return 1; }
- (MTLBindingAccess)access          { return MTLBindingAccessReadOnly; }
/* the five Metal tells apart here; 18, 28 and 29 are its private "visible" kinds */
- (MTLArgumentType)type
{
	switch ([_type dataType]) {
	case MTLDataTypeTexture:  return MTLArgumentTypeTexture;
	case MTLDataTypeSampler:  return MTLArgumentTypeSampler;
	case MTLDataTypePointer:  return (MTLArgumentType)28;
	case MTLDataTypeStruct:   return (MTLArgumentType)29;
	default:                  return (MTLArgumentType)18;
	}
}
/* Metal describes no sampler */
- (id)dataTypeDescription
{
	return [_type dataType] == MTLDataTypeSampler ? nil : _type;
}
- (MTLStructType *)bufferStructType
{
	return [_type dataType] == MTLDataTypeStruct ? _type : nil;
}
- (NSString *)description
{
	return [NSString stringWithFormat:@"%@ type %lu %@", _name, (unsigned long)[self type], _type];
}
@end

static id (*metal_function_arguments)(id, SEL);
static id (*metal_function_return_type)(id, SEL);

/* { return type or NSNull, arguments }, made once and kept with the function; nil when the
 * function is not a stitchable one on our device */
static NSArray *
rw_function_signature(id self)
{
	static const char key;

	if (((NSUInteger (*)(id, SEL))objc_msgSend)(self, sel_getUid("functionType")) != 5 ||
	    ![((id (*)(id, SEL))objc_msgSend)(self, sel_getUid("device"))
		isKindOfClass:[HakiosMetalDevice class]]) {
		return nil;
	}
	NSArray *known = objc_getAssociatedObject(self, &key);

	if (known != nil) {
		return [known count] ? known : nil;
	}
	NSData *air = mesa.module_signature != NULL ?
	    ((NSData *(*)(id, SEL))objc_msgSend)(self, sel_getUid("bitcodeData")) : nil;
	struct rwa_signature *sig = air != nil ? malloc(sizeof(*sig)) : NULL;
	char why[256] = "no compiler library, or no bitcode";
	NSArray *answer = [NSArray array];   /* empty: asked once, and there is none */

	if (sig != NULL && mesa.module_signature([air bytes], [air length],
						 [[self name] UTF8String], sig, why,
						 sizeof(why)) == 0) {
		NSMutableArray *arguments = [NSMutableArray array];
		id returns = [[[B2LSignatureType alloc] initWithSignature:&sig->returns] autorelease];

		for (unsigned i = 0; i < sig->argument_count; i++) {
			id a = [[B2LSignatureArgument alloc] initWithSignature:&sig->arguments[i]];

			[arguments addObject:a];
			[a release];
		}
		answer = [NSArray arrayWithObjects:returns, arguments, nil];
	} else {
		static unsigned said;

		if (said++ < 8) {
			rw_print("B2L: no arguments for the visible function %s: %s\n",
				 [[self name] UTF8String], why);
		}
	}
	free(sig);
	objc_setAssociatedObject(self, &key, answer, OBJC_ASSOCIATION_RETAIN);
	return [answer count] ? answer : nil;
}

static id
rw_function_arguments(id self, SEL cmd)
{
	NSArray *signature = rw_function_signature(self);

	return signature != nil ? [signature objectAtIndex:1] : metal_function_arguments(self, cmd);
}

static id
rw_function_return_type(id self, SEL cmd)
{
	NSArray *signature = rw_function_signature(self);

	return signature != nil ? [signature objectAtIndex:0] : metal_function_return_type(self, cmd);
}

static void
ensure_function_signature(void)
{
	Class fn = objc_lookUpClass("_MTLFunctionInternal");
	Method arguments = class_getInstanceMethod(fn, sel_getUid("arguments"));
	Method returns = class_getInstanceMethod(fn, sel_getUid("returnType"));

	if (metal_function_arguments != NULL || arguments == NULL || returns == NULL) {
		return;
	}
	metal_function_arguments = (id (*)(id, SEL))method_getImplementation(arguments);
	metal_function_return_type = (id (*)(id, SEL))method_getImplementation(returns);
	class_replaceMethod(fn, sel_getUid("arguments"), (IMP)rw_function_arguments, "@@:");
	class_replaceMethod(fn, sel_getUid("returnType"), (IMP)rw_function_return_type, "@@:");
}

/* Installed once per process, from ensure_spi -- which runs at +load (Metal loaded us, so
 * Metal is there) and again before the first device is made (a library can also be
 * brought in by hand, before Metal). A process without Metal's class simply has no
 * MTLFunction to answer for. */
static void
ensure_function_encoder(void)
{
	static BOOL installed;
	Class fn = objc_lookUpClass("_MTLFunction");

	if (installed || fn == NULL) {
		return;
	}
	installed = YES;
	ensure_function_signature();
	class_replaceMethod(fn, sel_getUid("newArgumentEncoderWithBufferIndex:"),
			    (IMP)rw_function_argument_encoder, "@@:Q");
	class_replaceMethod(fn, sel_getUid("newArgumentEncoderWithBufferIndex:reflection:"),
			    (IMP)rw_function_argument_encoder_reflection, "@@:Q^@");
}

/*
 * B2L (B1L-0081, M6b): answers for the entries the driver test's sweep found still on Apple's abstract stubs (which
 * abort when called) and that the window server may reach. This driver has one queue that runs its work in order and
 * keeps every resource resident, so residency sets, barriers between queue stages and splits have nothing to do;
 * responsible-task bookkeeping is accounting only. Each one says once, in the log, that it was used.
 */
#define B2L_ONCE_NOTE(what) do { static int said; if (!said) { said = 1; rw_print("B2L: %s (answered by B2L, B1L-0081)\n", what); } } while (0)

static void b2l_nop1(id self, SEL _cmd, id a) { (void)self; (void)a; B2L_ONCE_NOTE(sel_getName(_cmd)); }
static void b2l_nop_n(id self, SEL _cmd, const void *a, NSUInteger n) { (void)self; (void)a; (void)n; B2L_ONCE_NOTE(sel_getName(_cmd)); }
static void b2l_nop0(id self, SEL _cmd) { (void)self; B2L_ONCE_NOTE(sel_getName(_cmd)); }
static void b2l_nop_qq(id self, SEL _cmd, NSUInteger a, NSUInteger b) { (void)self; (void)a; (void)b; B2L_ONCE_NOTE(sel_getName(_cmd)); }
static BOOL b2l_no(id self, SEL _cmd) { (void)self; B2L_ONCE_NOTE(sel_getName(_cmd)); return NO; }
static NSUInteger b2l_zero(id self, SEL _cmd) { (void)self; B2L_ONCE_NOTE(sel_getName(_cmd)); return 0; }
static uint64_t b2l_self_id(id self, SEL _cmd) { B2L_ONCE_NOTE(sel_getName(_cmd)); return (uint64_t)(uintptr_t)self; }
static void b2l_nop_qpq(id self, SEL _cmd, uint64_t a, const void *b, NSUInteger c) { (void)self; (void)a; (void)b; (void)c; B2L_ONCE_NOTE(sel_getName(_cmd)); }
static id
b2l_texture_iosurface_slice(id self, SEL _cmd, id d, void *s, NSUInteger plane, NSUInteger slice)
{
	(void)_cmd;
	if (slice != 0) {
		rw_print("B2L: newTextureWithDescriptor:iosurface:plane:slice: with slice %lu refused (one slice only)\n",
		    (unsigned long)slice);
		return nil;
	}
	B2L_ONCE_NOTE("newTextureWithDescriptor:iosurface:plane:slice: (slice 0, as plane:)");
	return ((id (*)(id, SEL, id, void *, NSUInteger))objc_msgSend)(self,
	    sel_getUid("newTextureWithDescriptor:iosurface:plane:"), d, s, plane);
}
static void
b2l_vertex_buffer_stride(id self, SEL _cmd, id buffer, NSUInteger offset, NSUInteger stride, NSUInteger index)
{
	(void)stride;
	B2L_ONCE_NOTE(sel_getName(_cmd));
	((void (*)(id, SEL, id, NSUInteger, NSUInteger))objc_msgSend)(self, sel_getUid("setVertexBuffer:offset:atIndex:"),
	    buffer, offset, index);
}

static void
b2l_answer(const char *class_name, const char *selector, IMP imp)
{
	Class cls = objc_getClass(class_name);
	SEL sel = sel_getUid(selector);
	Method m = cls ? class_getInstanceMethod(cls, sel) : NULL;
	if (cls == Nil || m == NULL) {
		return;         /* not part of this Metal: nothing can call it */
	}
	class_replaceMethod(cls, sel, imp, method_getTypeEncoding(m));
}

/*
 * B2L (B1L-0345): no rotated render target for the window server. With the display's orientation at 90 or 270 degrees
 * CA::OGL::MetalContext::get_surface() (QuartzCore 23G90, 0x183efdad8 on) asks for a 3040x1440 texture with rotation 3 over
 * the 1440x3040 display surface, which Apple's GPU rotates and this driver refuses: the panel then alternated two stale
 * frames. The branch at 0x183efdf1c (tbnz w8,#2 to the rotation test at 0x183efe10c) becomes a nop: w26 stays 0, the path
 * QuartzCore takes with framebuffer compression, and update_projection_matrix() then composes in portrait coordinates.
 * The word is compared first; the mechanism is gpu/gles/b2l_accel_gles.c's.
 * shortcut: 23G90 and backboardd only, implement the descriptor's rotation when a CAMetalLayer app needs it.
 */
extern const void *_dyld_get_shared_cache_range(size_t *length);

__attribute__((constructor)) static void
b2l_portrait_display_target(void)
{
	size_t length = 0;
	const char *name = getprogname();

	if (name == NULL || strcmp(name, "backboardd") != 0) {
		return;
	}
	const char *cache = _dyld_get_shared_cache_range(&length);
	const size_t off = 0x183efdf1cUL - 0x180000000UL;

	if (cache == NULL || off + sizeof(uint32_t) > length) {
		rw_print("B2L ROTATION: no shared cache, nothing patched\n");
		return;
	}
	uint32_t *at = (uint32_t *)(cache + off);

	if (*at != 0x37100f88u) {       /* also pages the kernel's translated text in before it is copied */
		rw_print("B2L ROTATION: word %08x is not 23G90's, nothing patched\n", *at);
		return;
	}
	vm_address_t page = (vm_address_t)at & ~(vm_address_t)PAGE_MASK;
	kern_return_t kr = vm_protect(mach_task_self(), page, PAGE_SIZE, FALSE,
	    VM_PROT_READ | VM_PROT_WRITE | VM_PROT_COPY);

	if (kr != KERN_SUCCESS) {
		rw_print("B2L ROTATION: page not writable (%d), nothing patched\n", kr);
		return;
	}
	*at = 0xd503201fu;              /* nop */
	kr = vm_protect(mach_task_self(), page, PAGE_SIZE, FALSE, VM_PROT_READ | VM_PROT_EXECUTE);
	sys_icache_invalidate(at, sizeof(*at));
	rw_print("B2L ROTATION: display targets stay portrait (word %08x, protect %d)\n", *at, kr);
}

__attribute__((constructor)) static void
b2l_answer_abstract_stubs(void)
{
	static const char *const residency[] = { "useResidencySet:", "addResidencySet:", "removeResidencySet:" };
	static const char *const residency_n[] = { "useResidencySets:count:", "addResidencySets:count:",
	    "removeResidencySets:count:" };
	static const char *const holders[] = { "HakiosMetalCommandBuffer", "HakiosMetalCommandQueue",
	    "HakiosMetalRenderEncoder", "HakiosMetalComputeEncoder" };

	for (unsigned h = 0; h < sizeof(holders) / sizeof(holders[0]); h++) {
		for (unsigned i = 0; i < 3; i++) {
			b2l_answer(holders[h], residency[i], (IMP)b2l_nop1);
			b2l_answer(holders[h], residency_n[i], (IMP)b2l_nop_n);
		}
	}
	b2l_answer("HakiosMetalCommandBuffer", "setResponsibleTaskIDs:count:", (IMP)b2l_nop_n);
	b2l_answer("HakiosMetalCommandBuffer", "encodeConditionalAbortEvent:", (IMP)b2l_nop1);
	b2l_answer("HakiosMetalRenderEncoder", "insertSplit", (IMP)b2l_nop0);
	b2l_answer("HakiosMetalComputeEncoder", "insertSplit", (IMP)b2l_nop0);
	b2l_answer("HakiosMetalRenderEncoder", "barrierAfterQueueStages:beforeStages:", (IMP)b2l_nop_qq);
	b2l_answer("HakiosMetalComputeEncoder", "barrierAfterQueueStages:beforeStages:", (IMP)b2l_nop_qq);
	b2l_answer("HakiosMetalRenderEncoder", "setVertexBuffer:offset:attributeStride:atIndex:",
	    (IMP)b2l_vertex_buffer_stride);
	b2l_answer("HakiosMetalDevice", "supportsPlacementSparse", (IMP)b2l_no);
	b2l_answer("HakiosMetalDevice", "newTextureWithDescriptor:iosurface:plane:slice:",
	    (IMP)b2l_texture_iosurface_slice);
	b2l_answer("HakiosMetalBuffer", "sparseBufferTier", (IMP)b2l_zero);
	b2l_answer("HakiosMetalDepthStencilState", "gpuResourceID", (IMP)b2l_self_id);
	b2l_answer("HakiosMetalDepthStencilState", "uniqueIdentifier", (IMP)b2l_self_id);
	b2l_answer("HakiosMetalDepthStencilState", "resourceIndex", (IMP)b2l_zero);
	/* B2L (B1L-0466): from a comparison with Guacamole's NativeBridgeMetalFrontend.mm */
	static const char *const traced[] = { "HakiosMetalBuffer", "HakiosMetalTexture", "HakiosMetalRenderPipeline",
	    "HakiosMetalComputePipeline", "HakiosMetalSampler", "HakiosMetalDepthStencilState", "HakiosMetalSharedEvent" };
	for (unsigned i = 0; i < sizeof(traced) / sizeof(traced[0]); i++) {
		b2l_answer(traced[i], "globalTraceObjectID", (IMP)b2l_self_id);
	}
	b2l_answer("HakiosMetalCommandBuffer", "encodeCacheHintTag:resourceGroups:count:", (IMP)b2l_nop_qpq);
	b2l_answer("HakiosMetalCommandBuffer", "encodeCacheHintFinalize:resourceGroups:count:", (IMP)b2l_nop_qpq);
}

/* B2L (B1L-0105): which message one of this driver's objects did not answer, said before the abort that follows (a
 * backboardd abort opening the Calculator went through -[NSObject doesNotRecognizeSelector:] without a name) */
#define B2L_SAY_UNANSWERED(cls) \
@implementation cls (B2LUnanswered) \
- (void)doesNotRecognizeSelector:(SEL)sel \
{ \
	rw_print("B2L: %s does not answer -%s; the abort follows\n", object_getClassName(self), sel_getName(sel)); \
	[super doesNotRecognizeSelector:sel]; \
} \
@end
B2L_SAY_UNANSWERED(HakiosMetalDevice)
B2L_SAY_UNANSWERED(HakiosMetalBuffer)
B2L_SAY_UNANSWERED(HakiosMetalTexture)
B2L_SAY_UNANSWERED(HakiosMetalCommandQueue)
B2L_SAY_UNANSWERED(HakiosMetalCommandBuffer)
B2L_SAY_UNANSWERED(HakiosMetalRenderEncoder)
B2L_SAY_UNANSWERED(HakiosMetalComputeEncoder)
B2L_SAY_UNANSWERED(HakiosMetalBlitEncoder)   /* B2L (B1L-0122) */
B2L_SAY_UNANSWERED(HakiosMetalRenderPipeline)
B2L_SAY_UNANSWERED(HakiosMetalComputePipeline)
B2L_SAY_UNANSWERED(HakiosMetalSampler)
B2L_SAY_UNANSWERED(HakiosMetalHeap)              /* B2L (B1L-0466) */
B2L_SAY_UNANSWERED(HakiosMetalSharedEvent)
B2L_SAY_UNANSWERED(HakiosMetalDepthStencilState)
B2L_SAY_UNANSWERED(HakiosMetalArgumentEncoder)
