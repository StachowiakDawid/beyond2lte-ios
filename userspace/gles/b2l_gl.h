/* SPDX-License-Identifier: BSD-2-Clause
 * A small Gallium frontend: OpenGL ES contexts on Panfrost with no window
 * system, and IOSurfaces as texture storage. It is what the EAGL layer
 * (b2l_eagl.c) stands on, in the manner of Mesa's own OSMesa frontend but
 * for a hardware driver and for rendering into buffers somebody else owns.
 * See docs/gpu-compositor.md.
 */
#ifndef B2L_GL_H
#define B2L_GL_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define B2L_EXPORT __attribute__((visibility("default")))

struct b2l_gl_context;
struct _glapi_table;

/* b2l_gles_flags the driver acts on, applied by b2l_gl_init() before
 * Panfrost starts. (Bits 0 to 4 are the EAGL layer's: b2l_eagl.h.) */
#define B2L_GL_OPTION_NO_AFBC           (1u << 5)       /* no compressed render targets or textures */
#define B2L_GL_OPTION_NO_CRC            (1u << 6)       /* no transaction elimination */
#define B2L_GL_OPTION_NO_IDVS           (1u << 7)       /* separate vertex and tiler jobs */

/* Open the GPU and make the screen; once per process. 0 or an errno value. */
B2L_EXPORT int b2l_gl_init(void);
/* The DRM descriptor of the device behind it, or -1. */
B2L_EXPORT int b2l_gl_device(void);

/* An OpenGL ES 3.0 context (2.0 if the driver offers no more), sharing
 * objects with `share` if given. It has no framebuffer of its own: draw
 * into framebuffer objects. */
B2L_EXPORT struct b2l_gl_context *b2l_gl_create(struct b2l_gl_context *share);
B2L_EXPORT void b2l_gl_destroy(struct b2l_gl_context *context);

/* Make the context current on this thread (NULL: none) and return the
 * dispatch table to call GL through, with main/dispatch.h's CALL_ macros. */
B2L_EXPORT struct _glapi_table *b2l_gl_make_current(struct b2l_gl_context *context);

/* A plane of a surface (an IOSurface on the phone), by id. `format` is a
 * pipe_format. */
struct b2l_gl_plane {
	uint32_t surface;
	uint32_t width, height;
	uint32_t stride;        /* bytes per row */
	uint32_t offset;        /* of the plane's first byte in the surface's memory */
	uint32_t format;
};

/* Whether a plane with this row length can be used in place. */
B2L_EXPORT int b2l_gl_plane_usable(const struct b2l_gl_plane *plane);

/*
 * Make the plane the storage of the texture bound to `target` in the current
 * context: sampling reads the surface, and a framebuffer the texture is
 * attached to renders into it. Nothing is copied. 0, or an errno value:
 * ENOTSUP for a layout the GPU cannot use in place (the caller may upload
 * instead), ENOMEM/ENOSPC when the import was refused.
 */
B2L_EXPORT int b2l_gl_tex_plane(struct b2l_gl_context *context, unsigned target, const struct b2l_gl_plane *plane);

/* Everything drawn so far has reached the GPU and finished. */
B2L_EXPORT void b2l_gl_finish(struct b2l_gl_context *context);

/* Shown by the library so others can tell it is loaded (b2l-gpu.c does). */
B2L_EXPORT int b2l_gles_loaded(void);

#ifdef __cplusplus
}
#endif

#endif /* B2L_GL_H */
