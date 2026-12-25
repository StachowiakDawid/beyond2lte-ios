/* SPDX-License-Identifier: BSD-2-Clause */
/*
 * WebGL as Safari does it: the ANGLE that belongs to the system's WebKit, over Scion's device. The library is only
 * loaded, nothing of it is in the tree. The same file built with -DHOOK is the inserted library that answers
 * MTLCreateSystemDefaultDevice with Scion's device.
 *   webgl_test ANGLE [features]     (B2L_DRIVER: the driver; WEBGL_PIXELS: look at the picture)
 */
#import <Foundation/Foundation.h>
#import <IOSurface/IOSurfaceObjC.h>
#import <Metal/Metal.h>
#include <dlfcn.h>
#include <mach/mach.h>
#include <objc/runtime.h>

#ifdef HOOK
@interface NSObject (webgl_test)
- (instancetype)initWithAcceleratorPort:(mach_port_t)port;
@end
static id<MTLDevice>
scion(void)
{
	static id device;
	static dispatch_once_t once;
	dispatch_once(&once, ^{
		void *driver = dlopen(getenv("B2L_DRIVER"), RTLD_NOW);
		if (driver == NULL)
			fprintf(stderr, "%s\n", dlerror());
		Class c = NSClassFromString(@"HakiosMetalDevice");
		/* the Mac's ANGLE wants a Mac family; the phone's asks for Apple's, which the driver answers itself */
		Method m = class_getInstanceMethod(c, @selector(supportsFamily:));
		BOOL (*own)(id, SEL, NSInteger) = (void *)method_getImplementation(m);
		method_setImplementation(m, imp_implementationWithBlock(^BOOL(id self, NSInteger family) {
			return family == MTLGPUFamilyMac2 || own(self, @selector(supportsFamily:), family);
		}));
		if (getenv("B2L_METAL_FAKE"))   /* and it reads no sample count out of the phone's profile */
			class_replaceMethod(c, @selector(supportsTextureSampleCount:), imp_implementationWithBlock(^BOOL(id self, NSUInteger n) {
				return n == 1 || n == 4;
			}), "B@:Q");
		device = [[c alloc] initWithAcceleratorPort:0];
	});
	return device;
}
static id<MTLDevice> NS_RETURNS_RETAINED default_device(void) { return scion(); }
static NSArray *NS_RETURNS_RETAINED all_devices(void) { return [[NSArray alloc] initWithObjects:scion(), nil]; }
__attribute__((used, section("__DATA,__interpose"))) static const void *const hooks[][2] = {
	{ default_device, MTLCreateSystemDefaultDevice }, { all_devices, MTLCopyAllDevices },
};
#else
static void *angle;
#define CALL(type, name, ...) (((type (*)())0, (__typeof__(type (*)(__VA_ARGS__)))dlsym(angle, #name)))
#define CHECK(x) do { if (!(x)) { printf("FAIL line %d: %s (EGL %x, GL %x)\n", __LINE__, #x, eglError(), glError()); return 1; } } while (0)
typedef unsigned U;
typedef int I;
typedef const void *P;
static U (*eglError)(void), (*glError)(void);
enum { W = 256, H = 192 };

static U
shader(U type, const char *text)
{
	U s = CALL(U, GL_CreateShader, U)(type);
	I ok = 0;
	char log[2000] = "";
	CALL(void, GL_ShaderSource, U, I, const char *const *, P)(s, 1, &text, NULL);
	CALL(void, GL_CompileShader, U)(s);
	CALL(void, GL_GetShaderiv, U, U, I *)(s, 0x8B81, &ok);
	CALL(void, GL_GetShaderInfoLog, U, I, I *, char *)(s, sizeof(log), NULL, log);
	if (!ok)
		printf("shader: %s\n", log);
	return ok ? s : 0;
}

/* ---- one small picture per feature, printed; the caller compares Apple's Metal with ours */
#define G(name, ...) CALL(void, GL_##name, __VA_ARGS__)
enum { N = 32 };
static U target, target_fbo;

static U
program_of(const char *vs, const char *fs, const char *captured)
{
	U p = CALL(U, GL_CreateProgram, void)(), v = shader(0x8B31, vs), f = shader(0x8B30, fs);
	I ok = 0;
	char log[1000] = "";
	if (!v || !f)
		return 0;
	G(AttachShader, U, U)(p, v);
	G(AttachShader, U, U)(p, f);
	G(BindAttribLocation, U, U, const char *)(p, 0, "p");
	if (captured)
		G(TransformFeedbackVaryings, U, I, const char *const *, U)(p, 1, &captured, 0x8C8C);
	G(LinkProgram, U)(p);
	G(GetProgramiv, U, U, I *)(p, 0x8B82, &ok);
	G(GetProgramInfoLog, U, I, I *, char *)(p, sizeof(log), NULL, log);
	if (!ok)
		printf("link: %s\n", log);
	G(UseProgram, U)(p);
	return ok ? p : 0;
}

static void
show(const char *name)
{
	static const I at[][2] = { { 3, 3 }, { 16, 16 }, { 28, 5 }, { 9, 26 }, { 21, 13 } };
	U px[5] = { 0 }, all[N * N], sum = 0;
	for (U i = 0; i < 5; i++)
		G(ReadPixels, I, I, I, I, U, U, void *)(at[i][0], at[i][1], 1, 1, 0x1908, 0x1401, &px[i]);
	memset(all, 0, sizeof(all));
	G(ReadPixels, I, I, I, I, U, U, void *)(0, 0, N, N, 0x1908, 0x1401, all);
	for (U i = 0; i < N * N; i++)
		sum += (all[i] & 0xffffff) != 0;
	printf("PIC %s %08x %08x %08x %08x %08x lit %u error %x\n", name, px[0], px[1], px[2], px[3], px[4], sum, glError());
}

static void
fresh(void)
{
	G(BindFramebuffer, U, U)(0x8D40, target_fbo);
	G(Viewport, I, I, I, I)(0, 0, N, N);
	G(ClearColor, float, float, float, float)(0, 0, 0, 0);
	G(Clear, U)(0x4500);
}

static I
where(U p, const char *name)
{
	return CALL(I, GL_GetUniformLocation, U, const char *)(p, name);
}

#define VS3 "#version 300 es\nin vec4 p; out vec2 u; void main() { gl_Position = p; u = p.xy * .5 + .5; }"
#define FS3 "#version 300 es\nprecision highp float; precision highp int; precision highp sampler3D; precision highp sampler2DArray; in vec2 u; out vec4 o;\n"

static int
features(void)
{
	U rb, vao, vbo[5], p, t, q;
	const float full[] = { -1, -1, 0, 1, 3, -1, 0, 1, -1, 3, 0, 1 };
	G(GenTextures, I, U *)(1, &target);
	G(BindTexture, U, U)(0x0DE1, target);
	G(TexStorage2D, U, I, U, I, I)(0x0DE1, 1, 0x8058, N, N);
	G(GenFramebuffers, I, U *)(1, &target_fbo);
	G(BindFramebuffer, U, U)(0x8D40, target_fbo);
	G(FramebufferTexture2D, U, U, U, U, I)(0x8D40, 0x8CE0, 0x0DE1, target, 0);
	G(GenRenderbuffers, I, U *)(1, &rb);
	G(BindRenderbuffer, U, U)(0x8D41, rb);
	G(RenderbufferStorage, U, U, I, I)(0x8D41, 0x88F0, N, N);
	G(FramebufferRenderbuffer, U, U, U, U)(0x8D40, 0x821A, 0x8D41, rb);
	G(GenVertexArrays, I, U *)(1, &vao);
	G(BindVertexArray, U)(vao);
	G(GenBuffers, I, U *)(5, vbo);
	G(BindBuffer, U, U)(0x8892, vbo[0]);
	G(BufferData, U, long, P, U)(0x8892, sizeof(full), full, 0x88E4);
	G(EnableVertexAttribArray, U)(0);
	G(VertexAttribPointer, U, I, U, unsigned char, I, P)(0, 4, 0x1406, 0, 0, NULL);
	printf("PIC setup %x %x\n", CALL(U, GL_CheckFramebufferStatus, U)(0x8D40), glError());

	static const struct { const char *name, *fs; } plain[] = {
		{ "coord", FS3 "void main() { o = vec4(gl_FragCoord.xy / 32., gl_FragCoord.z, 1); }" },
		{ "derivative", FS3 "void main() { o = vec4(dFdx(u.x) * 16., dFdy(u.y) * 16., fwidth(u.x + u.y) * 8., 1); }" },
		{ "discard", FS3 "void main() { if (uint(gl_FragCoord.x) % 3u == 1u) discard; o = vec4(u, 0, 1); }" },
		{ "facing", FS3 "void main() { o = gl_FrontFacing ? vec4(0, 1, 0, 1) : vec4(1, 0, 0, 1); }" },
		{ "loop", FS3 "void main() { float s = 0.; for (int i = 0; i < 40; i++) { if (float(i) > u.x * 30.) break; s += .02; } o = vec4(s, u.y, 0, 1); }" },
		{ "integers", FS3 "void main() { ivec2 c = ivec2(gl_FragCoord.xy); uint h = uint(c.x * 73856093) ^ uint(c.y * 19349663); o = vec4(float(h & 255u) / 255., float((h >> 8) & 255u) / 255., float(uint(c.x / 5 * 5) % 7u) / 7., 1); }" },
		{ "bits", FS3 "void main() { uint b = floatBitsToUint(u.x); o = vec4(unpackUnorm2x16(b), unpackSnorm2x16(b).x, 1) + vec4(unpackHalf2x16(packHalf2x16(u)), 0, 0) * .25; }" },
		{ "maths", FS3 "void main() { o = vec4(sin(u.x * 6.) * .5 + .5, pow(u.y, 2.2), atan(u.y, u.x) / 3.2, 1) * smoothstep(0., .4, length(u)); }" },
		{ "matrix", FS3 "void main() { mat3 m = mat3(1, 2, 3, 0, 1, 4, 5, 6, 0); o = vec4(inverse(m) * vec3(u, 1) / 30. + .5, determinant(m)); }" },
		{ "array", FS3 "const float w[5] = float[5](.1, .3, .5, .7, .9); struct S { vec2 a; float b[3]; }; void main() { S s; s.a = u; for (int i = 0; i < 3; i++) s.b[i] = w[i + int(u.x * 2.)]; o = vec4(s.b[int(u.y * 2.9)], s.a, 1); }" },
	};
	for (U i = 0; i < sizeof(plain) / sizeof(plain[0]); i++) {
		fresh();
		if (program_of(VS3, plain[i].fs, NULL))
			G(DrawArrays, U, I, I)(4, 0, 3);
		show(plain[i].name);
	}

	/* textures of each kind, 4 texels a side */
	U px[4 * 4 * 6];
	for (U i = 0; i < 4 * 4 * 6; i++)
		px[i] = 0xff000000 | i * 2 | (i % 4 * 80) << 8 | (i / 16 * 50) << 16;
	static const struct { const char *name, *fs; U kind; } sampled[] = {
		{ "texture2d", FS3 "uniform sampler2D s; void main() { o = texture(s, u * 2.) * .5 + texelFetch(s, ivec2(u * 4.), 0) * .5; }", 0x0DE1 },
		{ "lod", FS3 "uniform sampler2D s; void main() { o = u.x < .5 ? textureLod(s, u, 1.) : textureGrad(s, u, vec2(.7, 0), vec2(0, .7)); o.a = float(textureSize(s, 1).x) / 4.; }", 0x0DE1 },
		{ "cube", FS3 "uniform samplerCube s; void main() { o = texture(s, vec3(u * 2. - 1., .3)); }", 0x8513 },
		{ "texture3d", FS3 "uniform sampler3D s; void main() { o = texture(s, vec3(u, u.x)); }", 0x806F },
		{ "layers", FS3 "uniform sampler2DArray s; void main() { o = texture(s, vec3(u, floor(u.y * 3.9))); }", 0x8C1A },
		{ "integer texture", FS3 "uniform highp usampler2D s; void main() { o = vec4(texelFetch(s, ivec2(u * 4.), 0)) / 255.; }", 1 },
		{ "float texture", FS3 "uniform sampler2D s; void main() { o = texelFetch(s, ivec2(u * 4.), 0) / 16.; }", 2 },
		{ "shadow", FS3 "uniform highp sampler2DShadow s; void main() { o = vec4(texture(s, vec3(u, .5)), textureProj(s, vec4(u, .2, 1)), 0, 1); }", 3 },
		{ "depth texture", FS3 "uniform highp sampler2D s; void main() { o = texture(s, u); }", 4 },
		{ "swizzle", FS3 "uniform sampler2D s; void main() { o = texture(s, u); }", 5 },
		{ "luminance", FS3 "uniform sampler2D s; void main() { o = texture(s, u); }", 6 },
		{ "alpha", FS3 "uniform sampler2D s; void main() { vec4 v = texture(s, u); o = vec4(v.a, v.r, 1. - v.a, 1); }", 7 },
		{ "luminance alpha", FS3 "uniform sampler2D s; void main() { o = texture(s, u); }", 8 },
	};
	for (U i = 0; i < sizeof(sampled) / sizeof(sampled[0]); i++) {
		U k = sampled[i].kind, to = k < 16 ? 0x0DE1 : k;
		G(GenTextures, I, U *)(1, &t);
		G(BindTexture, U, U)(to, t);
		G(TexParameteri, U, U, I)(to, 0x2801, k == 0x0DE1 ? 0x2703 : 0x2600);
		G(TexParameteri, U, U, I)(to, 0x2800, k == 0x0DE1 ? 0x2601 : 0x2600);
		if (k == 0x8513)
			for (U f = 0; f < 6; f++)
				G(TexImage2D, U, I, I, I, I, I, U, U, P)(0x8515 + f, 0, 0x8058, 4, 4, 0, 0x1908, 0x1401, px + 16 * f);
		else if (k == 0x806F || k == 0x8C1A)
			G(TexImage3D, U, I, I, I, I, I, I, U, U, P)(k, 0, 0x8058, 4, 4, 4, 0, 0x1908, 0x1401, px);
		else if (k == 1)
			G(TexImage2D, U, I, I, I, I, I, U, U, P)(to, 0, 0x8D7C, 4, 4, 0, 0x8D99, 0x1401, px);
		else if (k == 2) {
			float f[64];
			for (U j = 0; j < 64; j++)
				f[j] = j % 17;
			G(TexImage2D, U, I, I, I, I, I, U, U, P)(to, 0, 0x8814, 4, 4, 0, 0x1908, 0x1406, f);
		} else if (k >= 5 && k < 16) {
			static const I order[4] = { 0x1905, 1, 0x1903, 0x1904 };   /* blue, one, red, green */
			U format = k == 5 ? 0x1908 : k == 6 ? 0x1909 : k == 7 ? 0x1906 : 0x190A;
			for (U j = 0; j < 4 && k == 5; j++)
				G(TexParameteri, U, U, I)(to, 0x8E42 + j, order[j]);
			G(TexImage2D, U, I, I, I, I, I, U, U, P)(to, 0, format, 4, 4, 0, format, 0x1401, px);
		} else if (k == 3 || k == 4) {
			unsigned short d[16];
			for (U j = 0; j < 16; j++)
				d[j] = j * 4369;
			if (k == 3)
				G(TexParameteri, U, U, I)(to, 0x884C, 0x884E);
			G(TexImage2D, U, I, I, I, I, I, U, U, P)(to, 0, 0x81A5, 4, 4, 0, 0x1902, 0x1403, d);
		} else {
			G(TexImage2D, U, I, I, I, I, I, U, U, P)(to, 0, 0x8058, 4, 4, 0, 0x1908, 0x1401, px);
			G(GenerateMipmap, U)(to);
		}
		fresh();
		if (program_of(VS3, sampled[i].fs, NULL))
			G(DrawArrays, U, I, I)(4, 0, 3);
		show(sampled[i].name);
	}

	/* a slope drawn into a multisampled depth buffer, taken over into a texture, and that one read */
	U deep[2], many, ms[2];
	G(GenTextures, I, U *)(1, &many);
	G(BindTexture, U, U)(0x0DE1, many);
	G(TexStorage2D, U, I, U, I, I)(0x0DE1, 1, 0x88F0, N, N);
	G(TexParameteri, U, U, I)(0x0DE1, 0x2801, 0x2600);
	G(TexParameteri, U, U, I)(0x0DE1, 0x2800, 0x2600);
	G(GenFramebuffers, I, U *)(2, deep);
	G(GenRenderbuffers, I, U *)(2, ms);
	G(BindFramebuffer, U, U)(0x8D40, deep[0]);
	for (U i = 0; i < 2; i++) {
		G(BindRenderbuffer, U, U)(0x8D41, ms[i]);
		G(RenderbufferStorageMultisample, U, I, U, I, I)(0x8D41, getenv("WEBGL_PLAIN") ? 0 : 4, i ? 0x88F0 : 0x8058, N, N);
		G(FramebufferRenderbuffer, U, U, U, U)(0x8D40, i ? 0x821A : 0x8CE0, 0x8D41, ms[i]);
	}
	G(Viewport, I, I, I, I)(0, 0, N, N);
	G(Clear, U)(0x4500);
	G(Enable, U)(0x0B71);
	program_of("#version 300 es\nin vec4 p; out vec2 u; void main() { gl_Position = vec4(p.xy, p.x * .5, 1); u = p.xy; }",
	    FS3 "void main() { o = vec4(u, 1, 1); }", NULL);
	G(DrawArrays, U, I, I)(4, 0, 3);
	G(Disable, U)(0x0B71);
	G(BindFramebuffer, U, U)(0x8D40, deep[1]);
	G(FramebufferTexture2D, U, U, U, U, I)(0x8D40, 0x821A, 0x0DE1, many, 0);
	G(BindFramebuffer, U, U)(0x8CA8, deep[0]);
	G(BlitFramebuffer, I, I, I, I, I, I, I, I, U, U)(0, 0, N, N, 0, 0, N, N, 0x0100, 0x2600);
	fresh();
	program_of(VS3, FS3 "uniform highp sampler2D s; void main() { o = texture(s, u); }", NULL);
	G(DrawArrays, U, I, I)(4, 0, 3);
	show("multisampled depth");

	/* shapes: points, lines, a fan, a loop, a strip with a restart in it, no attributes at all */
	const char *flat = FS3 "void main() { o = vec4(1, u, 1); }";
	const float ring[] = { 0, 0, 0, 1, .8, 0, 0, 1, 0, .8, 0, 1, -.8, 0, 0, 1, 0, -.8, 0, 1, .8, 0, 0, 1 };
	const unsigned short strip[] = { 1, 2, 0, 3, 0xffff, 4, 0, 1 };
	G(BindBuffer, U, U)(0x8892, vbo[1]);
	G(BufferData, U, long, P, U)(0x8892, sizeof(ring), ring, 0x88E4);
	G(VertexAttribPointer, U, I, U, unsigned char, I, P)(0, 4, 0x1406, 0, 0, NULL);
	G(BindBuffer, U, U)(0x8893, vbo[2]);
	G(BufferData, U, long, P, U)(0x8893, sizeof(strip), strip, 0x88E4);
	fresh();
	program_of(VS3, flat, NULL);
	G(DrawArrays, U, I, I)(6, 0, 6);
	show("fan");
	fresh();
	G(DrawArrays, U, I, I)(2, 1, 4);
	show("line loop");
	fresh();
	G(Enable, U)(0x8D69);
	G(DrawElements, U, I, U, P)(5, 8, 0x1403, NULL);
	show("strip restart");
	fresh();
	program_of("#version 300 es\nin vec4 p; out vec2 u; void main() { gl_Position = p; gl_PointSize = 9.; u = p.xy; }",
	    FS3 "void main() { o = vec4(gl_PointCoord, 1, 1); }", NULL);
	G(DrawArrays, U, I, I)(0, 0, 5);
	show("points");
	fresh();
	G(DisableVertexAttribArray, U)(0);
	program_of("#version 300 es\nout vec2 u; flat out int k; void main() { int v = gl_VertexID; k = gl_InstanceID; u = vec2(v & 1, v >> 1); gl_Position = vec4(u * .4 + vec2(gl_InstanceID) * .4 - .9, 0, 1); }",
	    FS3 "flat in int k; void main() { o = vec4(u, float(k + 1) / 5., 1); }", NULL);
	G(DrawArraysInstanced, U, I, I, I)(5, 0, 4, 4);
	show("instances");
	G(EnableVertexAttribArray, U)(0);

	/* a divisor, a uniform block, an array of matrices */
	const float quad[] = { -1, -1, 1, -1, -1, 1, 1, 1 }, shift[] = { -.5f, -.5f, .5f, .5f, .5f, -.5f };
	G(BindBuffer, U, U)(0x8892, vbo[1]);
	G(BufferData, U, long, P, U)(0x8892, sizeof(quad), quad, 0x88E4);
	G(VertexAttribPointer, U, I, U, unsigned char, I, P)(0, 2, 0x1406, 0, 0, NULL);
	G(BindBuffer, U, U)(0x8892, vbo[3]);
	G(BufferData, U, long, P, U)(0x8892, sizeof(shift), shift, 0x88E4);
	p = program_of("#version 300 es\nin vec4 p; layout(location = 3) in vec2 d; layout(std140) uniform B { vec4 tint[3]; float scale; }; uniform mat4 m[3]; out vec2 u; out vec4 c;\n"
	    "void main() { gl_Position = m[gl_InstanceID] * vec4(p.xy * scale + d, 0, 1); u = p.xy; c = tint[gl_InstanceID]; }",
	    FS3 "in vec4 c; void main() { o = c; }", NULL);
	float block[16] = { 1, 0, 0, 1, 0, 1, 0, 1, 0, 0, 1, 1, .4f }, m[48] = { 0 };
	for (U i = 0; i < 3; i++)
		m[i * 16] = m[i * 16 + 5] = m[i * 16 + 10] = m[i * 16 + 15] = 1 - i * .1f;
	G(BindBuffer, U, U)(0x8A11, vbo[4]);
	G(BufferData, U, long, P, U)(0x8A11, sizeof(block), block, 0x88E8);
	G(BindBufferBase, U, U, U)(0x8A11, 0, vbo[4]);
	G(UniformMatrix4fv, I, I, unsigned char, const float *)(where(p, "m"), 3, 0, m);
	G(EnableVertexAttribArray, U)(3);
	G(VertexAttribPointer, U, I, U, unsigned char, I, P)(3, 2, 0x1406, 0, 0, NULL);
	G(VertexAttribDivisor, U, U)(3, 1);
	fresh();
	G(DrawArraysInstanced, U, I, I, I)(5, 0, 4, 3);
	show("divisor");
	G(DisableVertexAttribArray, U)(3);

	/* blending, stencil, scissor, colour mask, depth bias and what an occlusion query counts */
	const char *uni = "#version 300 es\nprecision highp float; uniform vec4 c; in vec2 u; out vec4 o; void main() { o = c; }";
	const char *half = "#version 300 es\nin vec4 p; uniform vec4 r; out vec2 u; void main() { gl_Position = vec4(p.xy * r.xy + r.zw, 0, 1); u = p.xy; }";
	p = program_of(half, uni, NULL);
	I c = where(p, "c"), r = where(p, "r");
	fresh();
	G(Enable, U)(0x0BE2);
	G(BlendFuncSeparate, U, U, U, U)(0x0302, 0x0303, 1, 0x0303);
	for (U i = 0; i < 3; i++) {
		G(Uniform4f, I, float, float, float, float)(c, i == 0, i == 1, i == 2, .5f);
		G(Uniform4f, I, float, float, float, float)(r, .6f, .6f, i * .3f - .3f, i * .3f - .3f);
		G(DrawArrays, U, I, I)(5, 0, 4);
	}
	G(Disable, U)(0x0BE2);
	show("blend");
	fresh();
	G(Enable, U)(0x0B90);
	G(StencilFunc, U, I, U)(0x0207, 1, 255);
	G(StencilOp, U, U, U)(0x1E00, 0x1E00, 0x1E01);
	G(ColorMask, unsigned char, unsigned char, unsigned char, unsigned char)(0, 0, 0, 0);
	G(Uniform4f, I, float, float, float, float)(r, .5f, .5f, 0, 0);
	G(DrawArrays, U, I, I)(5, 0, 4);
	G(ColorMask, unsigned char, unsigned char, unsigned char, unsigned char)(1, 1, 0, 1);
	G(StencilFunc, U, I, U)(0x0205, 1, 255);
	G(Uniform4f, I, float, float, float, float)(c, 1, 1, 1, 1);
	G(Uniform4f, I, float, float, float, float)(r, 1, 1, 0, 0);
	G(DrawArrays, U, I, I)(5, 0, 4);
	G(ColorMask, unsigned char, unsigned char, unsigned char, unsigned char)(1, 1, 1, 1);
	G(Disable, U)(0x0B90);
	show("stencil");
	fresh();
	G(Enable, U)(0x0C11);
	G(Scissor, I, I, I, I)(4, 8, 20, 12);
	G(DrawArrays, U, I, I)(5, 0, 4);
	G(ClearColor, float, float, float, float)(0, 0, 1, 1);
	G(Scissor, I, I, I, I)(20, 2, 9, 9);
	G(Clear, U)(0x4000);
	G(Disable, U)(0x0C11);
	show("scissor");
	/* four squares: wound this way and that, culled by back and by front; then a polygon offset deciding a tie */
	fresh();
	G(Enable, U)(0x0B44);
	for (U i = 0; i < 8; i++) {
		G(FrontFace, U)(i & 1 ? 0x0900 : 0x0901);
		G(CullFace, U)(i & 2 ? 0x0404 : 0x0405);
		G(Uniform4f, I, float, float, float, float)(c, i / 8.f + .1f, 1 - i / 8.f, 1, 1);
		G(Uniform4f, I, float, float, float, float)(r, i & 4 ? -.2f : .2f, .4f, (i & 3) * .5f - .75f, i & 4 ? .5f : -.5f);
		G(DrawArrays, U, I, I)(5, 0, 4);
	}
	G(FrontFace, U)(0x0901);
	G(Disable, U)(0x0B44);
	show("culling");
	fresh();
	G(Enable, U)(0x0B71);
	G(Enable, U)(0x8037);
	for (U i = 0; i < 3; i++) {
		G(PolygonOffset, float, float)(0, i == 1 ? -4 : i == 2 ? 4 : 0);
		G(Uniform4f, I, float, float, float, float)(c, i == 0, i == 1, i == 2, 1);
		G(Uniform4f, I, float, float, float, float)(r, i == 1 ? .5f : 1, 1, 0, 0);
		G(DrawArrays, U, I, I)(5, 0, 4);
	}
	G(Disable, U)(0x8037);
	G(Disable, U)(0x0B71);
	show("polygon offset");
	U any = 0;
	G(GenQueries, I, U *)(1, &q);
	for (U i = 0; i < 2; i++) {
		fresh();
		G(BeginQuery, U, U)(0x8C2F, q);
		G(Uniform4f, I, float, float, float, float)(r, .5f, .5f, i * 9, 0);
		G(DrawArrays, U, I, I)(5, 0, 4);
		G(EndQuery, U)(0x8C2F);
		G(GetQueryObjectuiv, U, U, U *)(q, 0x8866, &any);
		printf("PIC query %u: %u, error %x\n", i, any, glError());
	}

	/* two targets at once, one of them half float, read back through a second pass; then a copy */
	U two[2], pair;
	G(GenTextures, I, U *)(2, two);
	G(GenFramebuffers, I, U *)(1, &pair);
	G(BindFramebuffer, U, U)(0x8D40, pair);
	for (U i = 0; i < 2; i++) {
		G(BindTexture, U, U)(0x0DE1, two[i]);
		G(TexStorage2D, U, I, U, I, I)(0x0DE1, 1, i ? 0x8058 : 0x8C43, N, N);
		G(FramebufferTexture2D, U, U, U, U, I)(0x8D40, 0x8CE0 + i, 0x0DE1, two[i], 0);
	}
	G(DrawBuffers, I, const U *)(2, (U[]){ 0x8CE0, 0x8CE1 });
	program_of(VS3, "#version 300 es\nprecision highp float; in vec2 u; layout(location = 0) out vec4 a; layout(location = 1) out vec4 b; void main() { a = vec4(u, .25, 1); b = vec4(1. - u, .5, 1); }", NULL);
	G(DrawArrays, U, I, I)(5, 0, 4);
	fresh();
	p = program_of(VS3, FS3 "uniform sampler2D s, t; void main() { o = u.x < .5 ? texture(s, u) : texture(t, u); }", NULL);
	G(Uniform1i, I, I)(where(p, "t"), 1);
	for (U i = 0; i < 2; i++) {
		G(ActiveTexture, U)(0x84C0 + i);
		G(BindTexture, U, U)(0x0DE1, two[i]);
		G(TexParameteri, U, U, I)(0x0DE1, 0x2801, 0x2600);
	}
	G(DrawArrays, U, I, I)(5, 0, 4);
	show("two targets");
	G(CopyTexSubImage2D, U, I, I, I, I, I, I, I)(0x0DE1, 0, 0, 0, 0, 0, N / 2, N);
	fresh();
	G(DrawArrays, U, I, I)(5, 0, 4);
	show("copy");

	/* transform feedback */
	U out;
	float got[8] = { 0 };
	G(GenBuffers, I, U *)(1, &out);
	G(BindBuffer, U, U)(0x8C8E, out);
	G(BufferData, U, long, P, U)(0x8C8E, sizeof(got), NULL, 0x88E9);
	p = program_of("#version 300 es\nin vec4 p; out vec2 u; void main() { u = p.xy * 3. + float(gl_VertexID); gl_Position = p; }",
	    FS3 "void main() { o = vec4(u, 0, 1); }", "u");
	G(BindBufferBase, U, U, U)(0x8C8E, 0, out);
	G(Enable, U)(0x8C89);
	G(BeginTransformFeedback, U)(0);
	G(DrawArrays, U, I, I)(0, 0, 4);
	G(EndTransformFeedback, void)();
	G(Disable, U)(0x8C89);
	float *mapped = CALL(void *, GL_MapBufferRange, U, long, long, U)(0x8C8E, 0, sizeof(got), 1);
	if (mapped)
		memcpy(got, mapped, sizeof(got));
	printf("PIC feedback %g %g %g %g %g %g %g %g error %x\n", got[0], got[1], got[2], got[3], got[4], got[5], got[6], got[7], glError());
	return 0;
}

int
main(int argc, char **argv)
{
	setvbuf(stdout, NULL, _IOLBF, 0);
	angle = argc > 1 ? dlopen(argv[1], RTLD_NOW) : NULL;
	if (angle == NULL) {
		puts("SKIPPED: no ANGLE in this system's WebKit");
		return 77;
	}
	eglError = dlsym(angle, "EGL_GetError");
	glError = dlsym(angle, "GL_GetError");
	/* what WebKit's GraphicsContextGLCocoa asks for */
	const I display_a[] = { 0x3203, 0x3489, 0x3038 };
	void *dpy = CALL(void *, EGL_GetPlatformDisplayEXT, U, void *, const I *)(0x3202, NULL, display_a);
	CHECK(dpy);
	CHECK(CALL(U, EGL_Initialize, void *, I *, I *)(dpy, NULL, NULL));
	const char *has = CALL(const char *, EGL_QueryString, void *, I)(dpy, 0x3055);
	if (getenv("WEBGL_SAY"))
		printf("%s\n", has);
	const I config_a[] = { 0x3040, 0x40, 0x3024, 8, 0x3023, 8, 0x3022, 8, 0x3021, 8, 0x3025, 0, 0x3026, 0, 0x3038 };
	void *config = NULL;
	I n = 0;
	CHECK(CALL(U, EGL_ChooseConfig, void *, const I *, void **, I, I *)(dpy, config_a, &config, 1, &n) && n == 1);
	CHECK(CALL(U, EGL_BindAPI, U)(0x30A0));
	I context_a[] = { 0x3098, 3, 0x33AC, 1, 0x3453, 1, 0x3452, 0, 0x3038, 0, 0x3038 };
	if (strstr(has, "EGL_ANGLE_metal_create_context_ownership_identity")) {   /* the page's process owns its memory */
		context_a[8] = 0x34D2;
		context_a[9] = (I)mach_task_self();
	}
	void *context = CALL(void *, EGL_CreateContext, void *, void *, void *, const I *)(dpy, config, NULL, context_a);
	CHECK(context);
	CHECK(CALL(U, EGL_MakeCurrent, void *, void *, void *, void *)(dpy, NULL, NULL, context));
	printf("%s, %s\n", CALL(const char *, GL_GetString, U)(0x1F01), CALL(const char *, GL_GetString, U)(0x1F02));

	if (argc > 2) {
		features();
		puts("PASS");
		fflush(stdout);
		_exit(0);
	}

	/* the drawing buffer: an IOSurface as the pbuffer behind a texture (softpipe has no surfaces: a plain texture) */
	const bool pixels = getenv("WEBGL_PIXELS") != NULL, plain = getenv("WEBGL_PLAIN") != NULL;
	IOSurface *surface = [[IOSurface alloc] initWithProperties:@{ IOSurfacePropertyKeyWidth: @(W), IOSurfacePropertyKeyHeight: @(H),
	    IOSurfacePropertyKeyBytesPerElement: @4, IOSurfacePropertyKeyBytesPerRow: @(W * 4), IOSurfacePropertyKeyPixelFormat: @((U)'BGRA') }];
	int (*add)(uint32_t, uint64_t) = dlsym(RTLD_DEFAULT, "b2l_drm_fake_add_surface");
	if (add)
		add(IOSurfaceGetID((__bridge IOSurfaceRef)surface), surface.allocationSize);
	const I surface_a[] = { 0x3057, W, 0x3056, H, 0x345A, 0, 0x3081, 0x305F, 0x345D, 0x80E1, 0x3080, 0x305E, 0x345C, 0x1401, 0x3038 };
	void *pbuffer = NULL;
	if (!plain) {
		pbuffer = CALL(void *, EGL_CreatePbufferFromClientBuffer, void *, U, P, void *, const I *)(dpy, 0x3454, (__bridge P)surface, config, surface_a);
		CHECK(pbuffer);
	}
	U color, fbo[2], rb[2], tex, vbo[2], vao;
	CALL(void, GL_GenTextures, I, U *)(1, &color);
	CALL(void, GL_BindTexture, U, U)(0x0DE1, color);
	if (plain)
		CALL(void, GL_TexImage2D, U, I, I, I, I, I, U, U, P)(0x0DE1, 0, 0x8058, W, H, 0, 0x1908, 0x1401, NULL);
	else
		CHECK(CALL(U, EGL_BindTexImage, void *, void *, I)(dpy, pbuffer, 0x3084));
	CALL(void, GL_GenFramebuffers, I, U *)(2, fbo);
	CALL(void, GL_BindFramebuffer, U, U)(0x8D40, fbo[0]);
	CALL(void, GL_FramebufferTexture2D, U, U, U, U, I)(0x8D40, 0x8CE0, 0x0DE1, color, 0);
	CHECK(CALL(U, GL_CheckFramebufferStatus, U)(0x8D40) == 0x8CD5);

	/* antialiasing: a multisampled colour and depth buffer beside it, where the device has them */
	I samples = 0;
	CALL(void, GL_GetIntegerv, U, I *)(0x8D57, &samples);
	samples = samples < 4 ? 0 : 4;
	CALL(void, GL_BindFramebuffer, U, U)(0x8D40, fbo[1]);
	CALL(void, GL_GenRenderbuffers, I, U *)(2, rb);
	for (U i = 0; i < 2; i++) {
		CALL(void, GL_BindRenderbuffer, U, U)(0x8D41, rb[i]);
		CALL(void, GL_RenderbufferStorageMultisample, U, I, U, I, I)(0x8D41, samples, i ? 0x88F0 : 0x8058, W, H);
		CALL(void, GL_FramebufferRenderbuffer, U, U, U, U)(0x8D40, i ? 0x821A : 0x8CE0, 0x8D41, rb[i]);
	}
	CHECK(glError() == 0);
	CHECK(CALL(U, GL_CheckFramebufferStatus, U)(0x8D40) == 0x8CD5);

	const char *vs = "attribute vec3 p; attribute vec2 t; uniform mat4 m; varying vec2 u;\n"
	    "void main() { gl_Position = m * vec4(p, 1.0); u = t; }";
	const char *fs = "precision mediump float; uniform sampler2D s; uniform vec4 c; varying vec2 u;\n"
	    "void main() { gl_FragColor = texture2D(s, u) * c; }";
	U program = CALL(U, GL_CreateProgram, void)(), v = shader(0x8B31, vs), f = shader(0x8B30, fs);
	CHECK(v && f);
	CALL(void, GL_AttachShader, U, U)(program, v);
	CALL(void, GL_AttachShader, U, U)(program, f);
	CALL(void, GL_BindAttribLocation, U, U, const char *)(program, 0, "p");
	CALL(void, GL_BindAttribLocation, U, U, const char *)(program, 1, "t");
	CALL(void, GL_LinkProgram, U)(program);
	I linked = 0;
	char log[2000] = "";
	CALL(void, GL_GetProgramiv, U, U, I *)(program, 0x8B82, &linked);
	CALL(void, GL_GetProgramInfoLog, U, I, I *, char *)(program, sizeof(log), NULL, log);
	if (!linked)
		printf("program: %s\n", log);
	CHECK(linked);
	CALL(void, GL_UseProgram, U)(program);

	/* a 2x2 picture with mipmaps: white, so the colour below is what comes out */
	uint32_t white[16];
	memset(white, 0xff, sizeof(white));
	CALL(void, GL_GenTextures, I, U *)(1, &tex);
	CALL(void, GL_BindTexture, U, U)(0x0DE1, tex);
	CALL(void, GL_TexImage2D, U, I, I, I, I, I, U, U, P)(0x0DE1, 0, 0x1908, 4, 4, 0, 0x1908, 0x1401, white);
	CALL(void, GL_GenerateMipmap, U)(0x0DE1);
	CHECK(glError() == 0);

	const float quad[] = { -.5f, -.5f, 0, 0, 0, .5f, -.5f, 0, 1, 0, .5f, .5f, 0, 1, 1, -.5f, .5f, 0, 0, 1 };
	const uint8_t index[] = { 0, 1, 2, 0, 2, 3 };       /* bytes, which Metal does not take: ANGLE converts them */
	CALL(void, GL_GenVertexArrays, I, U *)(1, &vao);
	CALL(void, GL_BindVertexArray, U)(vao);
	CALL(void, GL_GenBuffers, I, U *)(2, vbo);
	CALL(void, GL_BindBuffer, U, U)(0x8892, vbo[0]);
	CALL(void, GL_BufferData, U, long, P, U)(0x8892, sizeof(quad), quad, 0x88E4);
	CALL(void, GL_BindBuffer, U, U)(0x8893, vbo[1]);
	CALL(void, GL_BufferData, U, long, P, U)(0x8893, sizeof(index), index, 0x88E4);
	for (U i = 0; i < 2; i++) {
		CALL(void, GL_EnableVertexAttribArray, U)(i);
		CALL(void, GL_VertexAttribPointer, U, I, U, unsigned char, I, P)(i, i ? 2 : 3, 0x1406, 0, 20, (P)(uintptr_t)(i ? 12 : 0));
	}
	CALL(void, GL_Viewport, I, I, I, I)(0, 0, W, H);
	CALL(void, GL_Enable, U)(0x0B71);
	I where_m = CALL(I, GL_GetUniformLocation, U, const char *)(program, "m");
	I where_c = CALL(I, GL_GetUniformLocation, U, const char *)(program, "c");

	for (U frame = 0; frame < 3; frame++) {
		CALL(void, GL_BindFramebuffer, U, U)(0x8D40, fbo[1]);
		CALL(void, GL_ClearColor, float, float, float, float)(0, 0, 1, 1);
		CALL(void, GL_Clear, U)(0x4100);
		for (U i = 0; i < 2; i++) {     /* a near green square, then a far red one that covers more */
			float z = i ? .5f : -.5f, k = i ? 1.5f : 1, m[16] = { k, 0, 0, 0, 0, k, 0, 0, 0, 0, 1, 0, 0, 0, z, 1 };
			CALL(void, GL_UniformMatrix4fv, I, I, unsigned char, const float *)(where_m, 1, 0, m);
			CALL(void, GL_Uniform4f, I, float, float, float, float)(where_c, i, !i, 0, 1);
			CALL(void, GL_DrawElements, U, I, U, P)(4, 6, 0x1401, NULL);
		}
		CALL(void, GL_BindFramebuffer, U, U)(0x8CA8, fbo[1]);
		CALL(void, GL_BindFramebuffer, U, U)(0x8CA9, fbo[0]);
		CALL(void, GL_BlitFramebuffer, I, I, I, I, I, I, I, I, U, U)(0, 0, W, H, 0, 0, W, H, 0x4000, 0x2600);
		CHECK(glError() == 0);
		void *sync = CALL(void *, GL_FenceSync, U, U)(0x9117, 0);
		CHECK(sync);
		U done = CALL(U, GL_ClientWaitSync, void *, U, uint64_t)(sync, 1, 5000000000ull);
		CHECK(done == 0x911A || done == 0x911C);
		CALL(void, GL_Finish, void)();
	}
	uint32_t read[3] = { 0 };
	const I at[3][2] = { { W / 2, H / 2 }, { W / 2, H * 5 / 32 }, { 4, 4 } };
	CALL(void, GL_BindFramebuffer, U, U)(0x8D40, fbo[0]);
	for (U i = 0; i < 3; i++)
		CALL(void, GL_ReadPixels, I, I, I, I, U, U, void *)(at[i][0], at[i][1], 1, 1, 0x1908, 0x1401, &read[i]);
	CHECK(glError() == 0);
	[surface lockWithOptions:kIOSurfaceLockReadOnly seed:NULL];
	uint32_t shown = ((uint32_t *)surface.baseAddress)[H / 2 * W + W / 2];
	[surface unlockWithOptions:kIOSurfaceLockReadOnly seed:NULL];
	printf("%d samples; near %08x, far %08x, clear %08x; in the surface %08x\n", samples, read[0], read[1], read[2], shown);
	if (pixels)
		CHECK(read[0] == 0xff00ff00 && read[1] == 0xff0000ff && read[2] == 0xffff0000 && (plain || shown == 0xff00ff00));
	puts("PASS");
	fflush(stdout);
	_exit(0);       /* ANGLE's own teardown is not looked at */
}
#endif
