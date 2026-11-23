#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause
"""The GLES compositor library on the build machine, up to the kernel boundary.

Uses the host build of libb2l-gles (scripts/build-gles.py --target host): the
real EAGL layer, the real Mesa GL state tracker, GLSL compiler and Panfrost
driver for the Mali-G76, and the real libdrm layer, on a stand-in for the
kernel's buffer-object client that checks and records jobs instead of running
them. There is no GPU here, so nothing below looks at pixels; it checks that
the calls Core Animation makes are accepted, and what reaches the kernel:

  - the layer's own self-test (Core Animation-style shaders, client vertex
    arrays, a texture as render target) raises no GL error;
  - a display buffer set up as GLESContext::make_buffer_current does it: the
    surface is imported, not copied, the fragment job names it, its
    framebuffer descriptor points at the surface's GPU address, and the
    kernel is told it is a render target;
  - surfaces the Mali cannot use in place are uploaded when they are only
    sampled and refused as render targets;
  - shaders with the two quirks seen from Core Animation's generator compile;
  - unimplemented table entries are harmless;
  - with PAN_MESA_DEBUG=trace, Mesa's own decoder walks every job chain.

Without the host library it says so and is skipped.
"""
from pathlib import Path
import os, subprocess, sys, tempfile
ROOT = Path(__file__).resolve().parents[1]
OUT = Path(os.environ.get('B2L_GLES_OUT', ROOT / 'out/gles'))
LIBRARY = OUT / 'host/libb2l-gles.dylib'
if not LIBRARY.exists():
    print(f'gles host tests SKIPPED: {LIBRARY} not built (run scripts/build-gles.py --target host)')
    sys.exit(0)
TEST = r'''
#include <assert.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "b2l_eagl.h"
#include "b2l_drm.h"
#include "b2l_drm_fake.h"
#include "b2l_mali_bo.h"

#define GL_TEXTURE_2D 0x0DE1
#define GL_FRAMEBUFFER 0x8D40
#define GL_COLOR_ATTACHMENT0 0x8CE0
#define GL_FRAMEBUFFER_COMPLETE 0x8CD5
#define GL_FRAGMENT_SHADER 0x8B30
#define GL_VERTEX_SHADER 0x8B31
#define GL_LINK_STATUS 0x8B82
#define GL_COMPILE_STATUS 0x8B81
#define GL_EXTENSIONS 0x1F03
#define GL_TRIANGLES 4
#define GL_UNSIGNED_SHORT 0x1403
#define GL_FLOAT 0x1406
#define GL_RGBA 0x1908
#define GL_BGRA 0x80E1
#define GL_UNSIGNED_BYTE 0x1401

struct surface { struct b2l_eagl_surface info; void *memory; int locks; };
static int describe(void *s, struct b2l_eagl_surface *out) { *out = ((struct surface *)s)->info; return 0; }
static int lock(void *s, void **base) { ((struct surface *)s)->locks++; *base = ((struct surface *)s)->memory; return 0; }
static void unlock(void *s) { ((struct surface *)s)->locks--; }
static const struct b2l_eagl_surface_ops ops = { describe, lock, unlock };
static struct surface make(uint32_t id, uint32_t format, uint32_t w, uint32_t h, uint32_t stride) {
 struct surface s; memset(&s, 0, sizeof s);
 s.info.id = id; s.info.pixel_format = format; s.info.plane_count = 1;
 s.info.plane[0].width = w; s.info.plane[0].height = h; s.info.plane[0].stride = stride;
 assert(b2l_drm_fake_add_surface(id, (uint64_t)stride * h) == 0);
 s.memory = b2l_drm_fake_surface_memory(id);
 return s;
}

static void **table;
#define E(name) (table[1 + b2l_eagl_entry_index(name)])
#define C(name, type) ((type)E(name))
typedef void (*fn_gen)(void *, int, unsigned *);
typedef void (*fn_uu)(void *, unsigned, unsigned);
typedef void (*fn_uui)(void *, unsigned, unsigned, int);
typedef void (*fn_fb)(void *, unsigned, unsigned, unsigned, unsigned, int);
typedef unsigned (*fn_ret_u)(void *, unsigned);
typedef unsigned (*fn_err)(void *);
typedef void (*fn_4i)(void *, int, int, int, int);
typedef void (*fn_4f)(void *, float, float, float, float);
typedef void (*fn_u)(void *, unsigned);
typedef void (*fn_0)(void *);
typedef void *(*fn_shader)(void *, unsigned);
typedef void *(*fn_program)(void *);
typedef void (*fn_source)(void *, void *, int, const char *const *, const int *);
typedef void (*fn_h)(void *, void *);
typedef void (*fn_hh)(void *, void *, void *);
typedef void (*fn_param)(void *, void *, unsigned, int *);
typedef void (*fn_bind)(void *, void *, unsigned, const char *);
typedef int (*fn_loc)(void *, void *, const char *);
typedef void (*fn_1i)(void *, int, int);
typedef void (*fn_matrix)(void *, int, int, unsigned char, const float *);
typedef void (*fn_attrib)(void *, unsigned, int, unsigned, unsigned char, int, const void *);
typedef void (*fn_draw)(void *, unsigned, int, unsigned, const void *);
typedef void (*fn_teximage)(void *, unsigned, int, unsigned, int, int, int, unsigned, unsigned, const void *);
typedef const unsigned char *(*fn_string)(void *, unsigned);
typedef void (*fn_del)(void *, int, const unsigned *);

static unsigned gl_error(void) { return C("get_error", fn_err)(table[0]); }

static const char VS[] =
 "uniform highp mat4 vertex_matrix;\nattribute highp vec4 vertex_position;\nattribute highp vec2 vertex_texcoord0;\n"
 "varying highp vec2 texcoord0_0;\nvoid main() {\n  gl_Position = vertex_matrix * vertex_position;\n  texcoord0_0 = vertex_texcoord0;\n}\n";

static void *program(const char *vs, const char *fs, int *linked) {
 void *v = C("create_shader_object_ARB", fn_shader)(table[0], GL_VERTEX_SHADER);
 void *f = C("create_shader_object_ARB", fn_shader)(table[0], GL_FRAGMENT_SHADER);
 void *p = C("create_program_object_ARB", fn_program)(table[0]);
 C("shader_source_ARB", fn_source)(table[0], v, 1, &vs, NULL); C("compile_shader_ARB", fn_h)(table[0], v);
 /* In pieces with lengths, as a generator hands them over. */
 size_t half = strlen(fs) / 2; const char *parts[2] = { fs, fs + half }; int lengths[2] = { (int)half, -1 };
 C("shader_source_ARB", fn_source)(table[0], f, 2, parts, lengths); C("compile_shader_ARB", fn_h)(table[0], f);
 C("attach_object_ARB", fn_hh)(table[0], p, v); C("attach_object_ARB", fn_hh)(table[0], p, f);
 C("bind_attrib_location_ARB", fn_bind)(table[0], p, 0, "vertex_position");
 C("bind_attrib_location_ARB", fn_bind)(table[0], p, 1, "vertex_texcoord0");
 C("link_program_ARB", fn_h)(table[0], p);
 C("get_object_parameteriv_ARB", fn_param)(table[0], p, GL_LINK_STATUS, linked);
 C("delete_object_ARB", fn_h)(table[0], v); C("delete_object_ARB", fn_h)(table[0], f);
 return p;
}

static void quad(void *p) {
 static const float identity[16] = { 1,0,0,0, 0,1,0,0, 0,0,1,0, 0,0,0,1 };
 static const float vertices[4][6] = { {-1,-1,0,1, 0,0}, {1,-1,0,1, 1,0}, {1,1,0,1, 1,1}, {-1,1,0,1, 0,1} };
 static const unsigned short indices[6] = { 0, 1, 2, 2, 3, 0 };
 C("use_program_object_ARB", fn_h)(table[0], p);
 C("uniform_matrix4fv_ARB", fn_matrix)(table[0], C("get_uniform_location_ARB", fn_loc)(table[0], p, "vertex_matrix"), 1, 0, identity);
 int sampler = C("get_uniform_location_ARB", fn_loc)(table[0], p, "texture0");
 if (sampler >= 0) C("uniform1i_ARB", fn_1i)(table[0], sampler, 0);
 C("enable_vertex_attrib_array_ARB", fn_u)(table[0], 0); C("enable_vertex_attrib_array_ARB", fn_u)(table[0], 1);
 C("vertex_attrib_pointer_ARB", fn_attrib)(table[0], 0, 4, GL_FLOAT, 0, 24, vertices[0]);
 C("vertex_attrib_pointer_ARB", fn_attrib)(table[0], 1, 2, GL_FLOAT, 0, 24, vertices[0] + 4);
 C("draw_elements", fn_draw)(table[0], GL_TRIANGLES, 6, GL_UNSIGNED_SHORT, indices);
}

/* What the kernel saw of the last fragment job. */
static struct { uint64_t job; uint32_t import_handles, target_handles, handles; } last;
static uint32_t on_job(const struct b2l_drm_fake_job *job, const uint32_t *handles) {
 if (job->flags & B2L_MALI_BO_FRAGMENT) {
  last.job = job->job; last.handles = job->handle_count; last.import_handles = last.target_handles = 0;
  for (uint32_t i = 0; i < job->handle_count; i++) {
   uint32_t flags = b2l_drm_fake_flags(handles[i]);
   assert(flags != ~0u);
   last.import_handles += (flags & B2L_BO_IMPORT) != 0;
   last.target_handles += (flags & B2L_BO_TARGET) != 0;
  }
 }
 return 1;
}
static uint64_t read64(uint64_t va) { uint64_t v; void *p = b2l_drm_fake_address(va); assert(p); memcpy(&v, p, 8); return v; }

int main(int argc, char **argv) {
 uint32_t options = argc > 1 ? (uint32_t)strtoul(argv[1], NULL, 0) : 0;
 struct b2l_eagl *e = b2l_eagl_create(options, &ops);
 struct b2l_eagl_stats st; struct b2l_drm_fake_counts fk;
 assert(e);
 table = b2l_eagl_macro_context(e);
 b2l_drm_fake_on_job(on_job);

 /* The table: its first word is what every entry is handed, every slot is
  * callable, and the entries Core Animation's shader path needs are ours. */
 assert(table[0] != NULL && b2l_eagl_entry_count() >= 900);
 for (unsigned i = 0; i < b2l_eagl_entry_count() + 305; i++) assert(table[1 + i] != NULL);
 static const char *const needed[] = { "bind_texture", "draw_elements", "get_string", "tex_image2D", "viewport",
  "create_shader_object_ARB", "shader_source_ARB", "link_program_ARB", "use_program_object_ARB", "uniform_matrix4fv_ARB",
  "vertex_attrib_pointer_ARB", "bind_framebuffer_EXT", "framebuffer_texture2D_EXT", "fence_sync", "finish", "flush" };
 for (unsigned i = 0; i < sizeof needed / sizeof needed[0]; i++) {
  int index = b2l_eagl_entry_index(needed[i]);
  assert(index >= 0 && b2l_eagl_entry_implemented((unsigned)index));
 }
 assert(b2l_eagl_entry_index("no_such_entry") == -1);
 /* An entry with no implementation returns zero and is counted. */
 int accum = b2l_eagl_entry_index("accum");
 assert(accum >= 0 && !b2l_eagl_entry_implemented((unsigned)accum));
 assert(((unsigned long (*)(void *, unsigned, float))table[1 + accum])(table[0], 0x100, 1.0f) == 0);
 assert(((unsigned long (*)(void *))table[1 + b2l_eagl_entry_count() + 49])(table[0]) == 0);
 b2l_eagl_get_stats(e, &st); assert(st.stub_calls == 2);

 const char *extensions = (const char *)C("get_string", fn_string)(table[0], GL_EXTENSIONS);
 assert(extensions && strstr(extensions, "GL_EXT_texture_format_BGRA8888") && strstr(extensions, "GL_OES_EGL_image"));
 const int fetch = strstr(extensions, "GL_EXT_shader_framebuffer_fetch ") != NULL ||
  (strstr(extensions, "GL_EXT_shader_framebuffer_fetch") && !strstr(extensions, "GL_EXT_shader_framebuffer_fetch_"));
 assert(!(options & B2L_EAGL_OPTION_NO_FETCH) || !strstr(extensions, "GL_EXT_shader_framebuffer_fetch"));
 /* Apple-only strings are empty, never NULL. */
 assert(C("get_string", fn_string)(table[0], 0x8A1E)[0] == 0);
 assert(gl_error() == 0);

 /* The layer's own self-test. */
 assert(b2l_eagl_selftest(e) == 0);
 b2l_eagl_get_stats(e, &st);
 assert(st.gl_errors == 0 && st.shaders == 2 && st.shaders_failed == 0 && st.draws == 2);
 b2l_drm_fake_get_counts(&fk);
 assert(fk.jobs >= 4 && fk.fragment_jobs >= 2 && fk.refused == 0);

 /* A display buffer, as GLESContext::make_buffer_current sets one up: a
  * texture with nearest filtering given the surface, on a framebuffer. */
 struct surface display = make(100, 0x42475241, 1440, 2904, 5760);
 unsigned texture = 0, framebuffer = 0; int linked = 0;
 C("gen_textures", fn_gen)(table[0], 1, &texture);
 C("bind_texture", fn_uu)(table[0], GL_TEXTURE_2D, texture);
 C("tex_parameteri", fn_uui)(table[0], GL_TEXTURE_2D, 0x2801, 0x2600);
 C("tex_parameteri", fn_uui)(table[0], GL_TEXTURE_2D, 0x2800, 0x2600);
 C("tex_parameteri", fn_uui)(table[0], GL_TEXTURE_2D, 0x2802, 0x812F);
 C("tex_parameteri", fn_uui)(table[0], GL_TEXTURE_2D, 0x2803, 0x812F);
 /* An Apple storage hint is dropped, not an error. */
 C("tex_parameteri", fn_uui)(table[0], GL_TEXTURE_2D, 0x85BC, 0x85BE);
 assert(gl_error() == 0);
 assert(b2l_eagl_attach_image(e, GL_TEXTURE_2D, &display, 0) == 0);
 C("gen_framebuffers_EXT", fn_gen)(table[0], 1, &framebuffer);
 C("bind_framebuffer_EXT", fn_uu)(table[0], GL_FRAMEBUFFER, framebuffer);
 C("framebuffer_texture2D_EXT", fn_fb)(table[0], GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, texture, 0);
 assert(C("check_framebuffer_status_EXT", fn_ret_u)(table[0], GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE);
 b2l_eagl_get_stats(e, &st);
 assert(st.surfaces_attached == 1 && st.surfaces_uploaded == 0 && st.surface_textures == 1 && display.locks == 0);
 b2l_drm_fake_get_counts(&fk);
 assert(fk.import_bytes == 5760ull * 2904 + (4096 - 5760ull * 2904 % 4096) % 4096);

 /* A layer's contents from another surface, drawn over a clear. */
 struct surface layer = make(101, 0x42475241, 256, 256, 1024);
 unsigned content = 0;
 C("gen_textures", fn_gen)(table[0], 1, &content);
 C("active_texture", fn_u)(table[0], 0x84C0);
 C("bind_texture", fn_uu)(table[0], GL_TEXTURE_2D, content);
 C("tex_parameteri", fn_uui)(table[0], GL_TEXTURE_2D, 0x2801, 0x2601);        /* linear, no mipmaps */
 C("tex_parameteri", fn_uui)(table[0], GL_TEXTURE_2D, 0x2800, 0x2601);
 assert(b2l_eagl_tex_image_surface(e, &layer, GL_TEXTURE_2D, GL_RGBA, 256, 256, GL_BGRA, GL_UNSIGNED_BYTE, 0, 0) == 0);
 void *textured = program(VS, "uniform lowp sampler2D texture0;\nvarying highp vec2 texcoord0_0;\n"
  "void main() {\n  lowp vec4 s0 = texture2D(texture0, texcoord0_0);\n  gl_FragData[0] = s0;\n}\n", &linked);
 assert(linked);
 C("viewport", fn_4i)(table[0], 0, 0, 1440, 2904);
 C("clear_color", fn_4f)(table[0], 0, 0, 0, 1);
 C("clear", fn_u)(table[0], 0x4000);
 quad(textured);
 uint64_t jobs_before; b2l_drm_fake_get_counts(&fk); jobs_before = fk.fragment_jobs;
 C("finish", fn_0)(table[0]);
 assert(gl_error() == 0);
 b2l_drm_fake_get_counts(&fk);
 assert(fk.fragment_jobs == jobs_before + 1 && fk.refused == 0);
 /* The job names both surfaces; only the one rendered into is a target. */
 assert(last.import_handles == 2 && last.target_handles == 1);
 /* Fragment job: header, then tile bounds, then the framebuffer descriptor
  * pointer with its tag bits. A render target descriptor follows the
  * descriptor (and its optional extension); one of them writes to the
  * display surface, at the surface's own GPU address. */
 uint64_t fbd = read64(last.job + 40) & ~63ull, found = 0;
 for (unsigned at = 128; at <= 192 && !found; at += 64) {
  uint64_t writeback = read64(fbd + at + 32);
  void *cpu = writeback >= 0x44000000ull && writeback < 0xc0000000ull ? b2l_drm_fake_address(writeback) : NULL;
  if (cpu == display.memory) found = writeback;
 }
 assert(found);

 /* The same surface on a second texture: no second import. */
 unsigned again = 0; uint32_t live;
 b2l_drm_fake_get_counts(&fk); live = fk.live;
 C("gen_textures", fn_gen)(table[0], 1, &again);
 C("bind_texture", fn_uu)(table[0], GL_TEXTURE_2D, again);
 assert(b2l_eagl_tex_image_surface(e, &layer, GL_TEXTURE_2D, GL_RGBA, 256, 256, GL_BGRA, GL_UNSIGNED_BYTE, 0, 0) == 0);
 b2l_drm_fake_get_counts(&fk); assert(fk.live == live);
 /* Both textures deleted: the layer stops tracking them at once. (Mesa
  * lets go of the surface itself when the last draw's state is replaced;
  * that every import is gone in the end is checked at the bottom.) */
 C("bind_texture", fn_uu)(table[0], GL_TEXTURE_2D, 0);
 C("delete_textures", fn_del)(table[0], 1, &again);
 C("delete_textures", fn_del)(table[0], 1, &content);
 b2l_eagl_get_stats(e, &st); assert(st.surface_textures == 1);

 /* Rows the Mali cannot read in place (not a multiple of 64 bytes): copied
  * when only sampled, refused as a render target. */
 struct surface narrow = make(102, 0x42475241, 8, 8, 32);
 memset(narrow.memory, 0x7f, 32 * 8);
 unsigned small = 0;
 C("gen_textures", fn_gen)(table[0], 1, &small);
 C("bind_texture", fn_uu)(table[0], GL_TEXTURE_2D, small);
 uint64_t uploaded = st.surfaces_uploaded, refused = st.surfaces_refused;
 assert(b2l_eagl_tex_image_surface(e, &narrow, GL_TEXTURE_2D, GL_RGBA, 8, 8, GL_BGRA, GL_UNSIGNED_BYTE, 0, 0) == 0);
 b2l_eagl_get_stats(e, &st);
 if (!(options & B2L_EAGL_OPTION_NO_IMPORT)) assert(st.surfaces_uploaded == uploaded + 1 && st.surface_textures == 1);
 assert(narrow.locks == 0 && gl_error() == 0);
 assert(b2l_eagl_attach_image(e, GL_TEXTURE_2D, &narrow, 0) != 0);
 b2l_eagl_get_stats(e, &st); assert(st.surfaces_refused == refused + 1);
 /* A format with no mapping, a plane that is not there, no texture bound. */
 struct surface odd = make(103, 0x58585858, 64, 64, 256);
 assert(b2l_eagl_tex_image_surface(e, &odd, GL_TEXTURE_2D, GL_RGBA, 64, 64, GL_BGRA, GL_UNSIGNED_BYTE, 0, 0) == ENOTSUP);
 assert(b2l_eagl_tex_image_surface(e, &layer, GL_TEXTURE_2D, GL_RGBA, 256, 256, GL_BGRA, GL_UNSIGNED_BYTE, 1, 0) == EINVAL);
 assert(b2l_eagl_tex_image_surface(e, NULL, GL_TEXTURE_2D, GL_RGBA, 1, 1, GL_BGRA, GL_UNSIGNED_BYTE, 0, 0) == EINVAL);
 C("bind_texture", fn_uu)(table[0], GL_TEXTURE_2D, 0);
 assert(b2l_eagl_attach_image(e, GL_TEXTURE_2D, &layer, 0) == EINVAL);
 while (gl_error()) { }

 /* Uploads the way Core Animation makes them: BGRA data, RGBA texture. */
 static unsigned char texels[16 * 16 * 4];
 C("bind_texture", fn_uu)(table[0], GL_TEXTURE_2D, small);
 C("tex_image2D", fn_teximage)(table[0], GL_TEXTURE_2D, 0, GL_RGBA, 16, 16, 0, GL_BGRA, GL_UNSIGNED_BYTE, texels);
 assert(gl_error() == 0);

 /* Shaders. A sample variable used without its line, as reported from the
  * phone: repaired, and the program links and draws. */
 b2l_eagl_get_stats(e, &st);
 uint64_t repaired = st.shaders_repaired, failed = st.shaders_failed;
 void *missing = program(VS, "void main() {\n  gl_FragData[0] = vec4(s0.rgb, 1.);\n}\n", &linked);
 b2l_eagl_get_stats(e, &st);
 assert(linked && st.shaders_repaired == repaired + 1 && st.shaders_failed == failed);
 quad(missing);
 /* The float literal Mesa does not take. */
 void *literal = program(VS, "uniform lowp sampler2D texture0;\nvarying highp vec2 texcoord0_0;\nvoid main() {\n"
  "  lowp vec4 t0 = texture2D(texture0, texcoord0_0);\n  lowp vec4 s0 = vec4(t0.rrr, 1.h);\n  gl_FragData[0] = s0;\n}\n", &linked);
 b2l_eagl_get_stats(e, &st);
 assert(linked && st.shaders_failed == failed);
 quad(literal);
 /* Reading the destination, which Core Animation's blend modes do. */
 if (fetch) {
  void *blend = program(VS, "#extension GL_EXT_shader_framebuffer_fetch : require\n\nuniform lowp sampler2D texture0;\n"
   "varying highp vec2 texcoord0_0;\nvoid main() {\n  lowp vec4 s0 = texture2D(texture0, texcoord0_0);\n"
   "  lowp vec4 d0 = gl_LastFragData[0];\n  lowp vec4 S = s0, D = d0;\n"
   "  gl_FragData[0] = vec4 (D.rgb + S.rgb - (2. * D.rgb * S.rgb), S.a + D.a * (1. - S.a));\n}\n", &linked);
  assert(linked);
  quad(blend);
 }
 /* One that cannot be repaired stays failed, and using it is only a GL error. */
 void *broken = program(VS, "void main() {\n  gl_FragData[0] = nothing_like_this;\n}\n", &linked);
 b2l_eagl_get_stats(e, &st);
 assert(!linked && st.shaders_failed >= failed + 1);
 uint64_t errors = st.gl_errors;
 C("use_program_object_ARB", fn_h)(table[0], broken);
 if (options & B2L_EAGL_OPTION_CHECK_ERRORS) {
  /* The layer asked first, counted it and logged it. */
  b2l_eagl_get_stats(e, &st); assert(st.gl_errors == errors + 1 && gl_error() == 0);
 } else {
  assert(gl_error() != 0);
 }
 C("finish", fn_0)(table[0]);
 assert(gl_error() == 0);
 b2l_drm_fake_get_counts(&fk);
 assert(fk.refused == 0);

 /* A fence, as GLESContext::set_fence / test_fence use them. */
 void *sync = ((void *(*)(void *, unsigned, unsigned))E("fence_sync"))(table[0], 0x9117, 0);
 assert(sync != NULL);
 unsigned waited = ((unsigned (*)(void *, void *, unsigned, unsigned long long))E("client_wait_sync"))(table[0], sync, 1, 1000000000ull);
 assert(waited == 0x911A || waited == 0x911C);                  /* already signaled, or condition satisfied */
 ((void (*)(void *, void *))E("delete_sync"))(table[0], sync);
 b2l_eagl_finish(e);

 b2l_eagl_get_stats(e, &st);
 b2l_drm_fake_get_counts(&fk);
 printf("%llu calls, %llu draws, %llu shaders (%llu repaired, %llu failed), %llu jobs (%llu fragment), "
  "%llu MiB cleaned, fetch %d\n", (unsigned long long)st.calls, (unsigned long long)st.draws,
  (unsigned long long)st.shaders, (unsigned long long)st.shaders_repaired, (unsigned long long)st.shaders_failed,
  (unsigned long long)fk.jobs, (unsigned long long)fk.fragment_jobs, (unsigned long long)(fk.flush_bytes >> 20), fetch);
 b2l_eagl_destroy(e);
 /* With the context gone nothing holds a surface any more. */
 b2l_drm_fake_get_counts(&fk);
 assert(fk.import_bytes == 0);
 puts("PASS");
 return 0;
}
'''
GLES = ROOT / 'userspace/gles'
with tempfile.TemporaryDirectory() as tmp:
    src = Path(tmp) / 'host_test.c'
    src.write_text(TEST)
    exe = Path(tmp) / 'host_test'
    subprocess.run(['clang', '-std=gnu11', '-g', '-Wall', '-Wextra', '-Werror',
                    '-I', str(GLES), '-I', str(ROOT / 'xnu-overlay/iokit/Kernel/arm'),
                    str(src), str(LIBRARY), '-o', str(exe)], check=True)
    env = dict(os.environ, DYLD_LIBRARY_PATH=str(LIBRARY.parent))
    env.pop('PAN_MESA_DEBUG', None)

    def run(arguments=(), **extra):
        result = subprocess.run([str(exe), *arguments], capture_output=True, text=True, timeout=600,
                                env=dict(env, **extra), cwd=tmp)
        assert result.returncode == 0 and result.stdout.strip().endswith('PASS'), \
            f'{arguments} {extra}\n' + result.stdout[-2000:] + result.stderr[-4000:]
        return result

    print(run().stdout.splitlines()[0])
    # Options that change what is offered or how surfaces are used.
    run(['0x10'])                       # no framebuffer fetch on offer
    run(['0x4'])                        # GL error asked for after every entry
    # The driver switches reach Panfrost: every vertex shader on its own job
    # when IDVS is off, and the job chains still check out.
    run(B2L_DRM_FAKE_OPTIONS='0xe0')
    # Mesa's decoder over every job chain the test submits. It reads each
    # descriptor through the mappings, so a chain that points anywhere it
    # should not shows here.
    traced = run(PAN_MESA_DEBUG='trace', PANDECODE_DUMP_FILE=str(Path(tmp) / 'decode'))
    dumps = sorted(Path(tmp).glob('decode*'))
    text = ''.join(p.read_text(errors='replace') for p in dumps)
    assert len(dumps) >= 3, dumps
    for expected in ('Type: Fragment', 'Type: Indexed Vertex', 'Tiler Job Payload', 'Render Target Count: 1',
                     'Width: 1440', 'Height: 2904'):
        assert expected in text, expected
    assert 'Access to unknown memory' not in text and 'Out-of-bounds access' not in text
    noidvs = run(PAN_MESA_DEBUG='trace', PANDECODE_DUMP_FILE=str(Path(tmp) / 'split'), B2L_DRM_FAKE_OPTIONS='0x80')
    split = ''.join(p.read_text(errors='replace') for p in sorted(Path(tmp).glob('split*')))
    assert 'Type: Vertex' in split and 'Type: Tiler' in split and 'Type: Indexed Vertex' not in split
print('gles host tests passed')
