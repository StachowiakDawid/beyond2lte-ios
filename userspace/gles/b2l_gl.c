/* SPDX-License-Identifier: BSD-2-Clause
 * See b2l_gl.h. Written against Mesa 25.0's frontend interface
 * (frontend/api.h, state_tracker/st_context.h).
 */
#include <errno.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "frontend/api.h"
#include "frontend/winsys_handle.h"
#include "state_tracker/st_context.h"
#include "pipe/p_context.h"
#include "pipe/p_screen.h"
#include "pipe/p_state.h"
#include "util/format/u_format.h"
#include "util/u_inlines.h"
#include "util/u_memory.h"
#include "util/xmlconfig.h"
#include "util/driconf.h"
#include "panfrost/pan_public.h"
#include "drm-uapi/drm_fourcc.h"
#include "glapi/glapi.h"
#include "util/glheader.h"
#include "main/dispatch.h"

#include "b2l_gl.h"
#include "b2l_drm.h"
#if defined(B2L_BACKEND_FAKE)
#include "b2l_drm_fake.h"
#endif

/* The Mali reads texture and render-target rows at this alignment
 * (b2l_mali_core.h, B2L_MALI_ROW_ALIGN). */
#define B2L_GL_ROW_ALIGN        64u

struct b2l_gl_context {
	struct st_context *st;
};

/* What glEGLImageTargetTexture2DOES is handed: the frontend's "EGL image". */
struct b2l_gl_image {
	struct pipe_resource *texture;
	enum pipe_format format;
};

static const driOptionDescription b2l_driconf[] = {
#include "panfrost/driinfo_panfrost.h"
};

static struct {
	pthread_mutex_t lock;
	int fd, error;
	bool tried;
	driOptionCache options_info, options;
	struct pipe_frontend_screen frontend;
} gl = { .lock = PTHREAD_MUTEX_INITIALIZER, .fd = -1 };

int
b2l_gles_loaded(void)
{
	return 1;
}

static int
b2l_gl_get_param(struct pipe_frontend_screen *frontend, enum st_manager_param param)
{
	(void)frontend; (void)param;
	return 0;
}

/* The state tracker asks what an image handle is; it takes over the
 * reference returned here. */
static bool
b2l_gl_get_image(struct pipe_frontend_screen *frontend, void *handle, struct st_egl_image *out)
{
	const struct b2l_gl_image *image = handle;

	(void)frontend;
	if (image == NULL || image->texture == NULL) {
		return false;
	}
	memset(out, 0, sizeof(*out));
	pipe_resource_reference(&out->texture, image->texture);
	out->format = image->format;
	return true;
}

/* b2l_gles_flags that are Mesa's to act on, as the environment variables it
 * reads when the screen is made. What the user set already is kept. */
static void
apply_driver_options(uint32_t options)
{
	char value[160];
	const char *existing = getenv("PAN_MESA_DEBUG");

	snprintf(value, sizeof(value), "%s%s%s", existing != NULL ? existing : "",
	    (options & B2L_GL_OPTION_NO_AFBC) ? ",noafbc" : "", (options & B2L_GL_OPTION_NO_CRC) ? ",nocrc" : "");
	if (options & (B2L_GL_OPTION_NO_AFBC | B2L_GL_OPTION_NO_CRC)) {
		setenv("PAN_MESA_DEBUG", value[0] == ',' ? value + 1 : value, 1);
	}
	if (options & B2L_GL_OPTION_NO_IDVS) {
		existing = getenv("BIFROST_MESA_DEBUG");
		snprintf(value, sizeof(value), "%s%snoidvs", existing != NULL ? existing : "", existing != NULL ? "," : "");
		setenv("BIFROST_MESA_DEBUG", value, 1);
	}
}

static bool
b2l_gl_validate_image(struct pipe_frontend_screen *frontend, void *handle)
{
	const struct b2l_gl_image *image = handle;

	(void)frontend;
	return image != NULL && image->texture != NULL;
}

int
b2l_gl_init(void)
{
	pthread_mutex_lock(&gl.lock);
	if (!gl.tried) {
		gl.tried = true;
#if defined(B2L_BACKEND_FAKE)
		gl.fd = b2l_drm_fake_open();
#else
		gl.fd = b2l_drm_open_iokit();
#endif
		if (gl.fd < 0) {
			gl.error = errno ? errno : ENODEV;
		} else {
			struct pipe_screen_config config = { .options = &gl.options, .options_info = &gl.options_info };

			apply_driver_options(b2l_drm_info(gl.fd)->options);
			driParseOptionInfo(&gl.options_info, b2l_driconf, ARRAY_SIZE(b2l_driconf));
			gl.frontend.screen = panfrost_create_screen(gl.fd, &config, NULL);
			gl.frontend.get_param = b2l_gl_get_param;
			gl.frontend.get_egl_image = b2l_gl_get_image;
			gl.frontend.validate_egl_image = b2l_gl_validate_image;
			if (gl.frontend.screen == NULL) {
				b2l_drm_logf("gl: Panfrost did not accept the device");
				b2l_drm_close(gl.fd);
				gl.fd = -1;
				gl.error = ENODEV;
			}
		}
	}
	int error = gl.error;
	pthread_mutex_unlock(&gl.lock);
	return error;
}

int
b2l_gl_device(void)
{
	return gl.fd;
}

struct b2l_gl_context *
b2l_gl_create(struct b2l_gl_context *share)
{
	static const int versions[][2] = { { 3, 0 }, { 2, 0 } };
	struct b2l_gl_context *context;

	if (b2l_gl_init() != 0 || (context = calloc(1, sizeof(*context))) == NULL) {
		return NULL;
	}
	for (unsigned i = 0; i < ARRAY_SIZE(versions) && context->st == NULL; i++) {
		struct st_context_attribs attribs;
		enum st_context_error error = ST_CONTEXT_SUCCESS;

		memset(&attribs, 0, sizeof(attribs));
		attribs.profile = API_OPENGLES2;
		attribs.major = versions[i][0];
		attribs.minor = versions[i][1];
		/* No window framebuffer: everything is drawn into framebuffer objects. */
		attribs.visual.color_format = PIPE_FORMAT_NONE;
		/* Shaders written for another vendor's compiler: accept what the
		 * specification leaves room to accept. */
		attribs.options.allow_glsl_relaxed_es = true;
		attribs.options.allow_glsl_extension_directive_midshader = true;
		attribs.options.allow_extra_pp_tokens = true;
		attribs.options.allow_glsl_builtin_variable_redeclaration = true;
		context->st = st_api_create_context(&gl.frontend, &attribs, &error, share != NULL ? share->st : NULL);
	}
	if (context->st == NULL) {
		b2l_drm_logf("gl: no OpenGL ES context");
		free(context);
		return NULL;
	}
	context->st->frontend_context = context;
	return context;
}

void
b2l_gl_destroy(struct b2l_gl_context *context)
{
	if (context == NULL) {
		return;
	}
	if (st_api_get_current() == context->st) {
		st_api_make_current(NULL, NULL, NULL);
	}
	st_destroy_context(context->st);
	free(context);
}

struct _glapi_table *
b2l_gl_make_current(struct b2l_gl_context *context)
{
	struct st_context *st = context != NULL ? context->st : NULL;

	if (st_api_get_current() != st) {
		st_api_make_current(st, NULL, NULL);
	}
	return st != NULL ? _mesa_glapi_get_dispatch() : NULL;
}

int
b2l_gl_plane_usable(const struct b2l_gl_plane *plane)
{
	const unsigned bytes = util_format_get_blocksize((enum pipe_format)plane->format);

	return plane->width != 0 && plane->height != 0 && bytes != 0 &&
	       plane->stride >= plane->width * bytes &&
	       plane->stride % B2L_GL_ROW_ALIGN == 0 && plane->offset % B2L_GL_ROW_ALIGN == 0;
}

int
b2l_gl_tex_plane(struct b2l_gl_context *context, unsigned target, const struct b2l_gl_plane *plane)
{
	struct pipe_screen *screen = gl.frontend.screen;
	const enum pipe_format format = (enum pipe_format)plane->format;
	struct b2l_gl_image image = { NULL, format };
	struct pipe_resource template;
	struct winsys_handle handle;

	if (context == NULL || screen == NULL) {
		return EINVAL;
	}
	if (!b2l_gl_plane_usable(plane) ||
	    !screen->is_format_supported(screen, format, PIPE_TEXTURE_2D, 0, 0, PIPE_BIND_SAMPLER_VIEW)) {
		return ENOTSUP;
	}
	int prime = b2l_drm_surface_fd(gl.fd, plane->surface);
	if (prime < 0) {
		return errno ? errno : EINVAL;
	}
	memset(&template, 0, sizeof(template));
	template.target = PIPE_TEXTURE_2D;
	template.format = format;
	template.width0 = plane->width;
	template.height0 = (uint16_t)plane->height;
	template.depth0 = 1;
	template.array_size = 1;
	template.usage = PIPE_USAGE_DEFAULT;
	template.bind = PIPE_BIND_SAMPLER_VIEW;
	if (screen->is_format_supported(screen, format, PIPE_TEXTURE_2D, 0, 0, PIPE_BIND_RENDER_TARGET)) {
		template.bind |= PIPE_BIND_RENDER_TARGET;
	}
	memset(&handle, 0, sizeof(handle));
	handle.type = WINSYS_HANDLE_TYPE_FD;
	handle.handle = (unsigned)prime;
	handle.stride = plane->stride;
	handle.offset = plane->offset;
	handle.format = format;
	handle.modifier = DRM_FORMAT_MOD_LINEAR;
	errno = 0;
	image.texture = screen->resource_from_handle(screen, &template, &handle, PIPE_HANDLE_USAGE_FRAMEBUFFER_WRITE);
	int error = errno;
	b2l_drm_surface_fd_close(prime);
	if (image.texture == NULL) {
		return error ? error : ENOMEM;
	}
	struct _glapi_table *dispatch = b2l_gl_make_current(context);
	while (CALL_GetError(dispatch, ()) != GL_NO_ERROR) {
	}
	CALL_EGLImageTargetTexture2DOES(dispatch, (target, (GLeglImageOES)&image));
	GLenum failed = CALL_GetError(dispatch, ());
	/* The texture object holds the resource now, or nothing does. */
	pipe_resource_reference(&image.texture, NULL);
	if (failed != GL_NO_ERROR) {
		b2l_drm_logf("gl: surface %u (%ux%u, %s) not accepted as a texture, GL error 0x%x", plane->surface,
		    plane->width, plane->height, util_format_short_name(format), failed);
		return ENOTSUP;
	}
	return 0;
}

void
b2l_gl_finish(struct b2l_gl_context *context)
{
	if (context != NULL) {
		struct _glapi_table *dispatch = b2l_gl_make_current(context);

		CALL_Finish(dispatch, ());
	}
}
