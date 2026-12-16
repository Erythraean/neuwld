/* wld: egl-gbm.c
 *
 * hardware accelerated drm backend built on libgbm and egl and gles2
 *
 * erythraean made this under THE cucklicense (mit) (dis is snca anyways)
 *
 * Permission is hereby granted, free of charge, to any person obtaining a copy
 * of this software and associated documentation files (the "Software"), to deal
 * in the Software without restriction, including without limitation the rights
 * to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
 * copies of the Software, and to permit persons to whom the Software is
 * furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in
 * all copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
 * AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
 * OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
 * SOFTWARE.
 */

#include "wld-private.h"

#include "drm-private.h"
#include "drm.h"

#include <gbm.h>
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES2/gl2.h>
#include <GLES2/gl2ext.h>
#include <drm.h>
#include <drm_fourcc.h>
#include <xf86drm.h>
#include <xf86drmMode.h>

#include <errno.h>
#include <fcntl.h>
#include <fontconfig/fcfreetype.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#ifndef EGL_NO_PLATFORM_EXT
#define EGL_PLATFORM_GBM_KHR 0x31D7
#endif
#ifndef EGL_LINUX_DMA_BUF_EXT
#define EGL_LINUX_DMA_BUF_EXT 0x3270
#endif

#define EGL_GBM_MAX_PLANES 4

struct egl_gbm_context {
	struct wld_context base;
	EGLDisplay dpy;
	EGLContext ctx;
	EGLSurface dummy_surface;
	struct gbm_device *gbm;
	int fd;
	PFNGLGENFRAMEBUFFERSPROC GenFramebuffers;
	PFNGLBINDFRAMEBUFFERPROC BindFramebuffer;
	PFNGLFRAMEBUFFERTEXTURE2DPROC FramebufferTexture2D;
	PFNGLCHECKFRAMEBUFFERSTATUSPROC CheckFramebufferStatus;
	PFNGLDELETEFRAMEBUFFERSPROC DeleteFramebuffers;
	PFNGLEGLIMAGETARGETTEXTURE2DOESPROC ImageTargetTexture2DOES;
	PFNEGLCREATEIMAGEKHRPROC CreateImage;
	PFNEGLDESTROYIMAGEKHRPROC DestroyImage;
	bool extensions;
};

struct egl_gbm_renderer {
	struct wld_renderer base;
	struct egl_gbm_context *context;
	struct egl_gbm_buffer *target;
	GLuint solid, textured, external;
	GLuint quad;
};

struct egl_gbm_buffer {
	struct buffer base;
	struct wld_exporter exporter;
	struct egl_gbm_context *context;
	struct gbm_bo *bo;
	GLuint name, fbo;
	EGLImage image;
	uint32_t fb_id;
	int prime_fd;
	uint32_t handles[EGL_GBM_MAX_PLANES];
	uint32_t pitches[EGL_GBM_MAX_PLANES];
	uint32_t offsets[EGL_GBM_MAX_PLANES];
	uint64_t modifier;
	void *shadow;
	uint32_t map_stride;
	void *map_handle;
	bool foreign;
	bool external;
};

#define BUFFER_IMPLEMENTS_FLUSH
#include "interface/buffer.h"
#include "interface/context.h"
#include "interface/renderer.h"
#define DRM_DRIVER_NAME egl_gbm
#include "interface/drm.h"

IMPL(egl_gbm_context, wld_context)
IMPL(egl_gbm_renderer, wld_renderer)
IMPL(egl_gbm_buffer, wld_buffer)

static const char *vertex_shader =
	"#version 100\n"
	"attribute vec2 a_pos;\n"
	"attribute vec2 a_uv;\n"
	"uniform mat3 u_proj;\n"
	"varying vec2 v_coord;\n"
	"void main() {\n"
	"  v_coord = a_uv;\n"
	"  gl_Position = vec4(u_proj * vec3(a_pos, 1.0), 1.0);\n"
	"}\n";

static const char *fill_shader =
	"#version 100\n"
	"precision mediump float;\n"
	"uniform vec4 u_color;\n"
	"varying vec2 v_coord;\n"
	"void main() {\n"
	"  gl_FragColor = u_color;\n"
	"}\n";

static const char *tex_shader =
	"#version 100\n"
	"precision mediump float;\n"
	"varying vec2 v_coord;\n"
	"uniform vec4 u_color;\n"
	"uniform bool u_alpha;\n"
	"uniform sampler2D tex;\n"
	"void main() {\n"
	"  vec4 color = texture2D(tex, v_coord);\n"
	"  gl_FragColor = u_alpha ? color.aaaa * u_color : color * u_color;\n"
	"}\n";

static const char *ext_tex_shader =
	"#extension GL_OES_EGL_image_external : require\n"
	"precision mediump float;\n"
	"varying vec2 v_coord;\n"
	"uniform vec4 u_color;\n"
	"uniform bool u_alpha;\n"
	"uniform samplerExternalOES tex;\n"
	"void main() {\n"
	"  vec4 color = texture2D(tex, v_coord);\n"
	"  gl_FragColor = u_alpha ? color.aaaa * u_color : color * u_color;\n"
	"}\n";

static bool export(struct wld_exporter *exporter, struct wld_buffer *base,
                   uint32_t type, union wld_object *object);
static bool compile_check(GLuint shader, const char *name);

/* drm dricer */

bool
driver_device_supported(uint32_t vendor_id, uint32_t device_id)
{
	(void) vendor_id;
	(void) device_id;
	return true;
}

static void
load_extensions(struct egl_gbm_context *context)
{
	context->GenFramebuffers = (PFNGLGENFRAMEBUFFERSPROC)
	    eglGetProcAddress("glGenFramebuffers");
	context->BindFramebuffer = (PFNGLBINDFRAMEBUFFERPROC)
	    eglGetProcAddress("glBindFramebuffer");
	context->FramebufferTexture2D = (PFNGLFRAMEBUFFERTEXTURE2DPROC)
	    eglGetProcAddress("glFramebufferTexture2D");
	context->CheckFramebufferStatus = (PFNGLCHECKFRAMEBUFFERSTATUSPROC)
	    eglGetProcAddress("glCheckFramebufferStatus");
	context->DeleteFramebuffers = (PFNGLDELETEFRAMEBUFFERSPROC)
	    eglGetProcAddress("glDeleteFramebuffers");
	context->ImageTargetTexture2DOES = (PFNGLEGLIMAGETARGETTEXTURE2DOESPROC)
	    eglGetProcAddress("glEGLImageTargetTexture2DOES");
	context->CreateImage = (PFNEGLCREATEIMAGEKHRPROC)
	    eglGetProcAddress("eglCreateImageKHR");
	context->DestroyImage = (PFNEGLDESTROYIMAGEKHRPROC)
	    eglGetProcAddress("eglDestroyImageKHR");

	context->extensions =
	    context->GenFramebuffers && context->BindFramebuffer &&
	    context->FramebufferTexture2D && context->CheckFramebufferStatus &&
	    context->DeleteFramebuffers && context->ImageTargetTexture2DOES &&
	    context->CreateImage && context->DestroyImage;
}

static bool
make_current(struct egl_gbm_context *context)
{
	if (context->dummy_surface != EGL_NO_SURFACE)
		return eglMakeCurrent(context->dpy, context->dummy_surface,
		                      context->dummy_surface, context->ctx) == EGL_TRUE;
	else
		return eglMakeCurrent(context->dpy, EGL_NO_SURFACE,
		                      EGL_NO_SURFACE, context->ctx) == EGL_TRUE;
}

struct wld_context *
driver_create_context(int drm_fd)
{
	struct egl_gbm_context *context;
	const EGLint platform_attrs[] = {EGL_NONE};
	const EGLint display_attrs[] = {
		EGL_SURFACE_TYPE, EGL_DONT_CARE,
		EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT,
		EGL_NONE
	};
	const EGLint context_attrs[] = {
		EGL_CONTEXT_CLIENT_VERSION, 2,
		EGL_NONE
	};
	const EGLint surface_attrs[] = {
		EGL_WIDTH, 1,
		EGL_HEIGHT, 1,
		EGL_NONE
	};
	EGLint num_configs, major, minor;

	if (!(context = malloc(sizeof *context)))
		goto error0;

	memset(context, 0, sizeof *context);
	context_initialize(&context->base, &wld_context_impl);
	context->fd = dup(drm_fd);
	context->dpy = EGL_NO_DISPLAY;
	context->ctx = EGL_NO_CONTEXT;
	context->dummy_surface = EGL_NO_SURFACE;

	if (context->fd < 0) {
		DEBUG("egl-gbm: dup of drm fd failed\n");
		goto error1;
	}

	if (!(context->gbm = gbm_create_device(context->fd))) {
		DEBUG("egl-gbm: gbm_create_device failed\n");
		goto error2;
	}

	PFNEGLGETPLATFORMDISPLAYEXTPROC get_platform_display =
	    (PFNEGLGETPLATFORMDISPLAYEXTPROC)
	        eglGetProcAddress("eglGetPlatformDisplayEXT");

	if (get_platform_display)
		context->dpy = get_platform_display(EGL_PLATFORM_GBM_KHR,
		                                    context->gbm, platform_attrs);
	else
		context->dpy = eglGetDisplay((EGLNativeDisplayType) context->gbm);

	if (context->dpy == EGL_NO_DISPLAY) {
		DEBUG("egl-gbm: eglGetDisplay failed\n");
		goto error2;
	}

	if (eglInitialize(context->dpy, &major, &minor) != EGL_TRUE) {
		DEBUG("egl-gbm: eglInitialize failed\n");
		goto error2;
	}

	eglBindAPI(EGL_OPENGL_ES_API);

	if (eglChooseConfig(context->dpy, display_attrs, NULL, 0, &num_configs) != EGL_TRUE
	    || num_configs == 0) {
		DEBUG("egl-gbm: eglChooseConfig (count) failed\n");
		goto error3;
	}

	EGLConfig config;

	if (eglChooseConfig(context->dpy, display_attrs, &config, 1, &num_configs) != EGL_TRUE
	    || num_configs == 0) {
		DEBUG("egl-gbm: eglChooseConfig (get) failed\n");
		goto error3;
	}

	if (!(context->ctx = eglCreateContext(context->dpy, config,
	                                      EGL_NO_CONTEXT, context_attrs))) {
		DEBUG("egl-gbm: eglCreateContext failed\n");
		goto error3;
	}

	EGLint surface_type = 0;
	eglGetConfigAttrib(context->dpy, config, EGL_SURFACE_TYPE, &surface_type);
	if (surface_type & EGL_PBUFFER_BIT) {
		context->dummy_surface = eglCreatePbufferSurface(context->dpy,
		                                                 config, surface_attrs);
		if (!context->dummy_surface)
			context->dummy_surface = EGL_NO_SURFACE;
	}

	if (!make_current(context)) {
		DEBUG("egl-gbm: make_current failed\n");
		goto error5;
	}

	load_extensions(context);

	if (!context->extensions) {
		DEBUG("egl-gbm: load_extensions failed\n");
		goto error6;
	}

	return &context->base;

error6:
	eglMakeCurrent(context->dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
error5:
	eglDestroySurface(context->dpy, context->dummy_surface);
	context->dummy_surface = EGL_NO_SURFACE;
error3:
	eglDestroyContext(context->dpy, context->ctx);
	context->ctx = EGL_NO_CONTEXT;
error2:
	eglTerminate(context->dpy);
	context->dpy = EGL_NO_DISPLAY;
error1:
	gbm_device_destroy(context->gbm);
	context->gbm = NULL;
	close(context->fd);
error0:
	free(context);
	return NULL;
}

/* context */

struct wld_renderer *
context_create_renderer(struct wld_context *base)
{
	struct egl_gbm_context *context = egl_gbm_context(base);
	struct egl_gbm_renderer *renderer;
	const char *vs, *fs;

	if (!(renderer = malloc(sizeof *renderer)))
		goto error0;

	if (!make_current(context))
		goto error1;

	const GLfloat vertices[] = {
		0.0f, 0.0f,
		1.0f, 0.0f,
		1.0f, 1.0f,
		0.0f, 1.0f,
	};

	glGenBuffers(1, &renderer->quad);
	glBindBuffer(GL_ARRAY_BUFFER, renderer->quad);
	glBufferData(GL_ARRAY_BUFFER, sizeof vertices, vertices, GL_STATIC_DRAW);
	glBindBuffer(GL_ARRAY_BUFFER, 0);

	vs = vertex_shader;

	for (int pass = 0; pass < 3; ++pass) {
		GLuint shader, program;
		fs = pass == 0 ? fill_shader : (pass == 1 ? tex_shader : ext_tex_shader);

		if (!(shader = glCreateShader(GL_VERTEX_SHADER)))
			goto error2;

		glShaderSource(shader, 1, &vs, NULL);
		glCompileShader(shader);

		if (!compile_check(shader, "vertex")) {
			glDeleteShader(shader);
			goto error2;
		}

		if (!(program = glCreateProgram())) {
			glDeleteShader(shader);
			goto error2;
		}

		glAttachShader(program, shader);

		GLuint frag = glCreateShader(GL_FRAGMENT_SHADER);

		if (!frag) {
			glDeleteShader(shader);
			glDeleteProgram(program);
			goto error2;
		}

		glShaderSource(frag, 1, &fs, NULL);
		glCompileShader(frag);

		if (!compile_check(frag, "fragment")) {
			glDeleteShader(shader);
			glDeleteShader(frag);
			glDeleteProgram(program);
			goto error2;
		}

		glAttachShader(program, frag);
		glBindAttribLocation(program, 0, "a_pos");
		glLinkProgram(program);

		glDeleteShader(shader);
		glDeleteShader(frag);

		GLint status;
		glGetProgramiv(program, GL_LINK_STATUS, &status);

		if (!status) {
			GLint length;
			glGetProgramiv(program, GL_INFO_LOG_LENGTH, &length);
			if (length > 1) {
				char *log = malloc(length);
				if (log) {
					glGetProgramInfoLog(program, length, NULL, log);
					DEBUG("failed to link program: %s\n", log);
					free(log);
				}
			}
			glDeleteProgram(program);
			goto error2;
		}

		if (pass == 0)
			renderer->solid = program;
		else if (pass == 1)
			renderer->textured = program;
		else
			renderer->external = program;
	}

	renderer_initialize(&renderer->base, &wld_renderer_impl);
	renderer->context = context;
	renderer->target = NULL;

	return &renderer->base;

error2:
	if (renderer->quad)
		glDeleteBuffers(1, &renderer->quad);
error1:
	free(renderer);
error0:
	return NULL;
}

static bool
compile_check(GLuint shader, const char *name)
{
	GLint status;

	glGetShaderiv(shader, GL_COMPILE_STATUS, &status);

	if (!status) {
		GLint length;

		glGetShaderiv(shader, GL_INFO_LOG_LENGTH, &length);

		if (length > 1) {
			char *log = malloc(length);

			if (log) {
				glGetShaderInfoLog(shader, length, NULL, log);
				DEBUG("failed to compile %s shader: %s\n", name, log);
				free(log);
			}
		}
	}

	return status != 0;
}

static uint32_t
fourcc_for_format(enum wld_format format)
{
	switch (format) {
	case WLD_FORMAT_XRGB8888:
		return DRM_FORMAT_XRGB8888;
	case WLD_FORMAT_ARGB8888:
		return DRM_FORMAT_ARGB8888;
	default:
		return 0;
	}
}

static bool
import_egl_image_fd(struct egl_gbm_buffer *buffer, int external_fd)
{
	struct egl_gbm_context *context = buffer->context;
	struct gbm_bo *bo = buffer->bo;
	EGLint attrs[32];
	int count = 0;
	int fd;

	attrs[count++] = EGL_WIDTH;
	attrs[count++] = gbm_bo_get_width(bo);
	attrs[count++] = EGL_HEIGHT;
	attrs[count++] = gbm_bo_get_height(bo);
	attrs[count++] = EGL_LINUX_DRM_FOURCC_EXT;
	attrs[count++] = gbm_bo_get_format(bo);

	fd = (external_fd >= 0) ? dup(external_fd) : gbm_bo_get_fd(bo);
	if (fd < 0)
		return false;

	attrs[count++] = EGL_DMA_BUF_PLANE0_FD_EXT;
	attrs[count++] = fd;
	attrs[count++] = EGL_DMA_BUF_PLANE0_OFFSET_EXT;
	attrs[count++] = 0;
	attrs[count++] = EGL_DMA_BUF_PLANE0_PITCH_EXT;
	attrs[count++] = gbm_bo_get_stride(bo);

	buffer->modifier = gbm_bo_get_modifier(bo);

	if (buffer->modifier != DRM_FORMAT_MOD_INVALID &&
	    buffer->modifier != DRM_FORMAT_MOD_LINEAR) {
		const char *exts = eglQueryString(context->dpy, EGL_EXTENSIONS);
		if (exts && strstr(exts, "EGL_EXT_image_dma_buf_import_modifiers")) {
			attrs[count++] = EGL_DMA_BUF_PLANE0_MODIFIER_LO_EXT;
			attrs[count++] = (EGLint) (buffer->modifier & 0xffffffff);
			attrs[count++] = EGL_DMA_BUF_PLANE0_MODIFIER_HI_EXT;
			attrs[count++] = (EGLint) (buffer->modifier >> 32);
		}
	}

	attrs[count++] = EGL_NONE;

	buffer->image = context->CreateImage(context->dpy, EGL_NO_CONTEXT,
	                                     EGL_LINUX_DMA_BUF_EXT, NULL, attrs);
	if (buffer->image == EGL_NO_IMAGE) {
		fprintf(stderr, "egl-gbm: eglCreateImageKHR failed: 0x%x (mod=0x%llx)\n",
		        eglGetError(), (unsigned long long) buffer->modifier);
	}

	close(fd);

	if (buffer->image == EGL_NO_IMAGE) {
		DEBUG("failed to import gbm bo as EGLImage\n");
		return false;
	}

	return true;
}

static bool
import_egl_image(struct egl_gbm_buffer *buffer)
{
	return import_egl_image_fd(buffer, -1);
}

static bool
ensure_texture(struct egl_gbm_buffer *buffer)
{
	struct egl_gbm_context *context = buffer->context;

	if (buffer->name)
		return true;

	if (!make_current(context))
		return false;

	glGenTextures(1, &buffer->name);
	glBindTexture(GL_TEXTURE_2D, buffer->name);

	if (buffer->image) {
		while (glGetError() != GL_NO_ERROR)
			;
		context->ImageTargetTexture2DOES(GL_TEXTURE_2D, buffer->image);
		if (glGetError() == GL_NO_ERROR) {
			buffer->external = false;
			glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
			glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
			glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
			glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
		} else {
			glBindTexture(GL_TEXTURE_2D, 0);
			glDeleteTextures(1, &buffer->name);
			glGenTextures(1, &buffer->name);
			glBindTexture(GL_TEXTURE_EXTERNAL_OES, buffer->name);
			context->ImageTargetTexture2DOES(GL_TEXTURE_EXTERNAL_OES, buffer->image);
			glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
			glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
			glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
			glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
			glBindTexture(GL_TEXTURE_EXTERNAL_OES, 0);
			buffer->external = true;
			return buffer->name != 0;
		}
	} else if (buffer->foreign) {
		glBindTexture(GL_TEXTURE_2D, 0);
		glDeleteTextures(1, &buffer->name);
		buffer->name = 0;
		return false;
	}

	glBindTexture(GL_TEXTURE_2D, 0);
	return buffer->name != 0;
}

static bool
ensure_framebuffer(struct egl_gbm_buffer *buffer)
{
	struct egl_gbm_context *context = buffer->context;

	if (buffer->fbo)
		return true;

	if (!ensure_texture(buffer))
		return false;

	if (!make_current(context))
		return false;

	context->GenFramebuffers(1, &buffer->fbo);
	context->BindFramebuffer(GL_FRAMEBUFFER, buffer->fbo);
	context->FramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
	                              GL_TEXTURE_2D, buffer->name, 0);

	bool complete = (context->CheckFramebufferStatus(GL_FRAMEBUFFER)
	                 == GL_FRAMEBUFFER_COMPLETE);

	context->BindFramebuffer(GL_FRAMEBUFFER, 0);

	if (!complete) {
		DEBUG("incomplete framebuffer for gbm bo\n");
		context->DeleteFramebuffers(1, &buffer->fbo);
		buffer->fbo = 0;
	}

	return complete;
}

static struct egl_gbm_buffer *
new_local_buffer(struct egl_gbm_context *context, uint32_t width,
                 uint32_t height, uint32_t format, uint32_t flags)
{
	struct egl_gbm_buffer *buffer;
	uint32_t use = GBM_BO_USE_RENDERING;
	struct gbm_bo *bo = NULL;

	if (flags & WLD_FLAG_CURSOR) {
		bo = gbm_bo_create(context->gbm, width, height,
		                   fourcc_for_format(format),
		                   GBM_BO_USE_CURSOR | GBM_BO_USE_WRITE);
		if (!bo)
			bo = gbm_bo_create(context->gbm, width, height,
			                   fourcc_for_format(format), GBM_BO_USE_LINEAR);
	} else if (flags & WLD_FLAG_MAP) {
		bo = gbm_bo_create(context->gbm, width, height,
		                   fourcc_for_format(format), GBM_BO_USE_LINEAR);
	}

	if (!bo) {
		if (flags & WLD_DRM_FLAG_SCANOUT)
			use |= GBM_BO_USE_SCANOUT;
		bo = gbm_bo_create(context->gbm, width, height,
		                   fourcc_for_format(format), use);
		if (!bo && (use & GBM_BO_USE_SCANOUT))
			bo = gbm_bo_create(context->gbm, width, height,
			                   fourcc_for_format(format), GBM_BO_USE_RENDERING);
	}

	if (!bo)
		return NULL;

	if (!(buffer = malloc(sizeof *buffer))) {
		gbm_bo_destroy(bo);
		return NULL;
	}

	memset(buffer, 0, sizeof *buffer);
	buffer_initialize(&buffer->base, &wld_buffer_impl,
	                  width, height, format, gbm_bo_get_stride(bo));
	buffer->context = context;
	buffer->bo = bo;
	buffer->prime_fd = -1;
	buffer->modifier = gbm_bo_get_modifier(bo);
	buffer->handles[0] = gbm_bo_get_handle(bo).u32;
	buffer->pitches[0] = gbm_bo_get_stride(bo);
	buffer->offsets[0] = 0;

	if (!import_egl_image(buffer)) {
		gbm_bo_destroy(bo);
		free(buffer);
		return NULL;
	}

	buffer->exporter.export = &export;
	wld_buffer_add_exporter(&buffer->base.base, &buffer->exporter);

	return buffer;
}

struct buffer *
context_create_buffer(struct wld_context *base,
                      uint32_t width, uint32_t height,
                      uint32_t format, uint32_t flags)
{
	struct egl_gbm_context *context = egl_gbm_context(base);
	struct egl_gbm_buffer *buffer;

	if (!(buffer = new_local_buffer(context, width, height, format, flags)))
		return NULL;

	return &buffer->base;
}

static bool
export_prime_fd(struct egl_gbm_buffer *buffer, int *fd)
{
	if (buffer->prime_fd < 0) {
		buffer->prime_fd = gbm_bo_get_fd(buffer->bo);

		if (buffer->prime_fd < 0)
			return false;
	}

	*fd = fcntl(buffer->prime_fd, F_DUPFD_CLOEXEC, 0);
	return *fd >= 0;
}

static bool
export(struct wld_exporter *exporter, struct wld_buffer *base,
       uint32_t type, union wld_object *object)
{
	struct egl_gbm_buffer *buffer =
	    CONTAINER_OF(exporter, struct egl_gbm_buffer, exporter);

	switch (type) {
	case WLD_DRM_OBJECT_HANDLE:
		if (buffer->foreign)
			return false;

		object->u32 = gbm_bo_get_handle(buffer->bo).u32;
		return true;
	case WLD_DRM_OBJECT_PRIME_FD:
		if (buffer->foreign)
			return false;

		return export_prime_fd(buffer, &object->i);
	case 0xff000000: /* WLD_USER_ID */
		if (buffer->foreign || !buffer->handles[0])
			return false;

		if (!ensure_framebuffer(buffer))
			return false;

		if (buffer->fb_id == 0) {
			uint64_t mods[EGL_GBM_MAX_PLANES] = {0};
			int ret;

			mods[0] = buffer->modifier;

			if (buffer->modifier != DRM_FORMAT_MOD_INVALID)
				ret = drmModeAddFB2WithModifiers(buffer->context->fd,
				                                 base->width, base->height,
				                                 fourcc_for_format(base->format),
				                                 buffer->handles, buffer->pitches,
				                                 buffer->offsets, mods,
				                                 &buffer->fb_id,
				                                 DRM_MODE_FB_MODIFIERS);
			else
				ret = drmModeAddFB2(buffer->context->fd, base->width, base->height,
				                    fourcc_for_format(base->format),
				                    buffer->handles, buffer->pitches,
				                    buffer->offsets,
				                    &buffer->fb_id, 0);

			if (ret < 0) {
				DEBUG("failed to add framebuffer: %s\n", strerror(-ret));
				return false;
			}
		}

		object->u32 = buffer->fb_id;
		return true;
	default:
		return false;
	}
}

struct buffer *
context_import_buffer(struct wld_context *base,
                      uint32_t type, union wld_object object,
                      uint32_t width, uint32_t height,
                      uint32_t format, uint32_t pitch)
{
	struct egl_gbm_context *context = egl_gbm_context(base);
	struct egl_gbm_buffer *buffer;
	struct gbm_bo *bo;

	switch (type) {
	case WLD_DRM_OBJECT_PRIME_FD: {
		uint32_t fourcc = fourcc_for_format(format);
		if (!fourcc)
			fourcc = format;

		struct gbm_import_fd_modifier_data mod_import = {
			.width = width,
			.height = height,
			.format = fourcc,
			.num_fds = 1,
			.fds = { object.i },
			.strides = { (int) pitch },
			.offsets = { 0 },
			.modifier = DRM_FORMAT_MOD_LINEAR,
		};

		bo = gbm_bo_import(context->gbm, GBM_BO_IMPORT_FD_MODIFIER,
		                   &mod_import, 0);
		if (!bo) {
			struct gbm_import_fd_data import = {
				.fd = object.i,
				.width = width,
				.height = height,
				.stride = pitch,
				.format = fourcc,
			};
			bo = gbm_bo_import(context->gbm, GBM_BO_IMPORT_FD, &import, 0);
		}
		if (!bo) {
			fprintf(stderr, "egl-gbm: gbm_bo_import failed (w=%u h=%u fourcc=0x%x pitch=%u errno=%d)\n",
			        width, height, fourcc, pitch, errno);
			return NULL;
		}

		if (!(buffer = malloc(sizeof *buffer))) {
			gbm_bo_destroy(bo);
			return NULL;
		}

		memset(buffer, 0, sizeof *buffer);
		buffer_initialize(&buffer->base, &wld_buffer_impl,
		                  width, height, format, gbm_bo_get_stride(bo));
		buffer->context = context;
		buffer->bo = bo;
		buffer->prime_fd = -1;
		buffer->modifier = gbm_bo_get_modifier(bo);
		buffer->handles[0] = gbm_bo_get_handle(bo).u32;
		buffer->pitches[0] = gbm_bo_get_stride(bo);
		buffer->offsets[0] = 0;

		if (!import_egl_image_fd(buffer, object.i)) {
			gbm_bo_destroy(bo);
			free(buffer);
			return NULL;
		}

		buffer->exporter.export = &export;
		wld_buffer_add_exporter(&buffer->base.base, &buffer->exporter);

		return &buffer->base;
	}
	case WLD_OBJECT_DATA: {
		if (!(buffer = new_local_buffer(context, width, height, format, 0)))
			return NULL;

		buffer->foreign = true;
		buffer->base.base.map = object.ptr;

		return &buffer->base;
	}
	default:
		return NULL;
	}
}

void
context_destroy(struct wld_context *base)
{
	struct egl_gbm_context *context = egl_gbm_context(base);

	eglMakeCurrent(context->dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);

	if (context->dummy_surface != EGL_NO_SURFACE)
		eglDestroySurface(context->dpy, context->dummy_surface);

	if (context->ctx != EGL_NO_CONTEXT)
		eglDestroyContext(context->dpy, context->ctx);

	if (context->dpy != EGL_NO_DISPLAY)
		eglTerminate(context->dpy);

	if (context->gbm)
		gbm_device_destroy(context->gbm);

	close(context->fd);
	free(context);
}

/* renderer */

uint32_t
renderer_capabilities(struct wld_renderer *base, struct buffer *buffer)
{
	struct egl_gbm_renderer *renderer = egl_gbm_renderer(base);

	if (buffer->base.impl == &wld_buffer_impl) {
		struct egl_gbm_buffer *gbm = egl_gbm_buffer(&buffer->base);

		if (gbm->context == renderer->context) {
			uint32_t caps = 0;

			if (gbm->bo)
				caps |= WLD_CAPABILITY_READ | WLD_CAPABILITY_WRITE;
			else if (buffer->base.map)
				caps |= WLD_CAPABILITY_READ;

			return caps;
		}

		return 0;
	}

	return WLD_CAPABILITY_READ;
}

bool
renderer_set_target(struct wld_renderer *base, struct buffer *buffer)
{
	struct egl_gbm_renderer *renderer = egl_gbm_renderer(base);

	if (!buffer) {
		struct egl_gbm_context *context = renderer->context;

		if (context->BindFramebuffer)
			context->BindFramebuffer(GL_FRAMEBUFFER, 0);

		renderer->target = NULL;
		return true;
	}

	if (buffer->base.impl != &wld_buffer_impl)
		return false;

	struct egl_gbm_buffer *gbm = egl_gbm_buffer(&buffer->base);

	if (gbm->context != renderer->context || !ensure_framebuffer(gbm))
		return false;

	renderer->context->BindFramebuffer(GL_FRAMEBUFFER, gbm->fbo);
	glViewport(0, 0, buffer->base.width, buffer->base.height);
	renderer->target = gbm;

	return true;
}

static void
set_proj(GLuint program, uint32_t width, uint32_t height)
{
	const GLfloat m[9] = {
		2.0f / (GLfloat) width, 0.0f, 0.0f,
		0.0f, 2.0f / (GLfloat) height, 0.0f,
		-1.0f, -1.0f, 1.0f,
	};

	glUniformMatrix3fv(glGetUniformLocation(program, "u_proj"), 1, GL_FALSE, m);
}

static void
begin(struct egl_gbm_renderer *renderer, GLuint program)
{
	glUseProgram(program);
	glEnable(GL_BLEND);
	glBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
	glBindBuffer(GL_ARRAY_BUFFER, renderer->quad);
	glEnableVertexAttribArray(0);
	glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, 0);
	glEnable(GL_SCISSOR_TEST);
}

void
renderer_fill_rectangle(struct wld_renderer *base, uint32_t color,
                        int32_t x, int32_t y, uint32_t width, uint32_t height)
{
	struct egl_gbm_renderer *renderer = egl_gbm_renderer(base);
	struct egl_gbm_buffer *target = renderer->target;

	if (!target || !ensure_framebuffer(target))
		return;

	GLuint program = renderer->solid;

	begin(renderer, program);
	set_proj(program, target->base.base.width, target->base.base.height);

	glUniform4f(glGetUniformLocation(program, "u_color"),
	            ((color >> 16) & 0xff) / 255.0f,
	            ((color >> 8) & 0xff) / 255.0f,
	            (color & 0xff) / 255.0f,
	            ((color >> 24) & 0xff) / 255.0f);

	glScissor(x, y, width, height);

	/* sub 5 rectangle scale / translation */
	GLfloat vertices[8] = {
		(GLfloat) x, (GLfloat) y,
		(GLfloat) (x + width), (GLfloat) y,
		(GLfloat) (x + width), (GLfloat) (y + height),
		(GLfloat) x, (GLfloat) (y + height),
	};

	glBindBuffer(GL_ARRAY_BUFFER, 0);
	glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, vertices);
	glDrawArrays(GL_TRIANGLE_FAN, 0, 4);

	glDisableVertexAttribArray(0);
	glDisable(GL_SCISSOR_TEST);
}

void
renderer_copy_rectangle(struct wld_renderer *base, struct buffer *buffer,
                        int32_t dst_x, int32_t dst_y,
                        int32_t src_x, int32_t src_y,
                        uint32_t width, uint32_t height)
{
	struct egl_gbm_renderer *renderer = egl_gbm_renderer(base);
	struct egl_gbm_buffer *target = renderer->target;
	struct egl_gbm_buffer *src = NULL;
	struct egl_gbm_context *context = renderer->context;

	if (!target || !ensure_framebuffer(target))
		return;

	if (buffer->base.impl == &wld_buffer_impl)
		src = egl_gbm_buffer(&buffer->base);

	GLuint tex = 0;
	bool gpu = src && src->context == context && ensure_texture(src);
	bool is_ext = gpu && src->external;
	GLuint program = is_ext ? renderer->external : renderer->textured;

	if (gpu) {
		tex = src->name;
	} else {
		if (!wld_map(&buffer->base))
			return;

		glGenTextures(1, &tex);
		glBindTexture(GL_TEXTURE_2D, tex);
		glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
		while (glGetError() != GL_NO_ERROR)
			;
		GLenum fmt = GL_BGRA_EXT;
		if (buffer->base.pitch == buffer->base.width * 4) {
			glTexImage2D(GL_TEXTURE_2D, 0, fmt, buffer->base.width,
			             buffer->base.height, 0, fmt,
			             GL_UNSIGNED_BYTE, buffer->base.map);
			if (glGetError() != GL_NO_ERROR) {
				fmt = GL_RGBA;
				glTexImage2D(GL_TEXTURE_2D, 0, fmt, buffer->base.width,
				             buffer->base.height, 0, fmt,
				             GL_UNSIGNED_BYTE, buffer->base.map);
			}
		} else {
			glTexImage2D(GL_TEXTURE_2D, 0, fmt, buffer->base.width,
			             buffer->base.height, 0, fmt,
			             GL_UNSIGNED_BYTE, NULL);
			if (glGetError() != GL_NO_ERROR) {
				fmt = GL_RGBA;
				glTexImage2D(GL_TEXTURE_2D, 0, fmt, buffer->base.width,
				             buffer->base.height, 0, fmt,
				             GL_UNSIGNED_BYTE, NULL);
			}
			for (uint32_t y = 0; y < buffer->base.height; ++y) {
				glTexSubImage2D(GL_TEXTURE_2D, 0, 0, (GLint) y,
				                buffer->base.width, 1, fmt,
				                GL_UNSIGNED_BYTE,
				                (const uint8_t *) buffer->base.map + y * buffer->base.pitch);
			}
		}
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
		glBindTexture(GL_TEXTURE_2D, 0);
		wld_unmap(&buffer->base);
	}

	begin(renderer, program);
	set_proj(program, target->base.base.width, target->base.base.height);

	glUniform1i(glGetUniformLocation(program, "u_alpha"), GL_FALSE);
	glUniform4f(glGetUniformLocation(program, "u_color"), 1.0f, 1.0f, 1.0f, 1.0f);

	GLenum tex_target = is_ext ? GL_TEXTURE_EXTERNAL_OES : GL_TEXTURE_2D;
	glActiveTexture(GL_TEXTURE0);
	glBindTexture(tex_target, tex);
	glUniform1i(glGetUniformLocation(program, "tex"), 0);

	glScissor(dst_x, dst_y, width, height);

	GLfloat src_w = (GLfloat) buffer->base.width;
	GLfloat src_h = (GLfloat) buffer->base.height;

	GLfloat u0 = (GLfloat) src_x / src_w;
	GLfloat v0 = (GLfloat) src_y / src_h;
	GLfloat u1 = (GLfloat) (src_x + width) / src_w;
	GLfloat v1 = (GLfloat) (src_y + height) / src_h;

	GLfloat interleaved[16] = {
		(GLfloat) dst_x, (GLfloat) dst_y,                      u0, v0,
		(GLfloat) (dst_x + width), (GLfloat) dst_y,            u1, v0,
		(GLfloat) (dst_x + width), (GLfloat) (dst_y + height), u1, v1,
		(GLfloat) dst_x, (GLfloat) (dst_y + height),           u0, v1,
	};

	GLint uv_loc = glGetAttribLocation(program, "a_uv");
	glBindBuffer(GL_ARRAY_BUFFER, 0);
	glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 4 * sizeof(GLfloat), interleaved);
	if (uv_loc >= 0) {
		glEnableVertexAttribArray(uv_loc);
		glVertexAttribPointer(uv_loc, 2, GL_FLOAT, GL_FALSE, 4 * sizeof(GLfloat), interleaved + 2);
	}

	glDrawArrays(GL_TRIANGLE_FAN, 0, 4);

	if (uv_loc >= 0)
		glDisableVertexAttribArray(uv_loc);
	glBindTexture(tex_target, 0);
	if (!gpu && tex)
		glDeleteTextures(1, &tex);
	glDisableVertexAttribArray(0);
	glDisable(GL_SCISSOR_TEST);

	if (!gpu)
		glDeleteTextures(1, &tex);
}

void
renderer_draw_text(struct wld_renderer *base, struct font *font,
                   uint32_t color, int32_t x, int32_t y,
                   const char *text, uint32_t length,
                   struct wld_extents *extents)
{
	struct egl_gbm_renderer *renderer = egl_gbm_renderer(base);
	struct egl_gbm_buffer *target = renderer->target;

	if (!target || !ensure_framebuffer(target))
		return;

	GLuint program = renderer->textured;
	begin(renderer, program);
	set_proj(program, target->base.base.width, target->base.base.height);

	glUniform1i(glGetUniformLocation(program, "u_alpha"), GL_TRUE);
	glUniform4f(glGetUniformLocation(program, "u_color"),
	            ((color >> 16) & 0xff) / 255.0f,
	            ((color >> 8) & 0xff) / 255.0f,
	            (color & 0xff) / 255.0f,
	            ((color >> 24) & 0xff) / 255.0f);

	glActiveTexture(GL_TEXTURE0);
	glUniform1i(glGetUniformLocation(program, "tex"), 0);

	int ret;
	uint32_t c;
	FT_UInt glyph_index;
	int32_t origin_x = x;

	if (length == (uint32_t) -1)
		length = strlen(text);

	GLuint tex;
	glGenTextures(1, &tex);
	glBindTexture(GL_TEXTURE_2D, tex);
	glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);

	while ((ret = FcUtf8ToUcs4((FcChar8 *) text, &c, length)) > 0 && c != '\0') {
		text += ret;
		length -= ret;
		glyph_index = FT_Get_Char_Index(font->face, c);

		if (!font_ensure_glyph(font, glyph_index))
			continue;

		struct glyph *glyph = font->glyphs[glyph_index];

		if (glyph->bitmap.width > 0 && glyph->bitmap.rows > 0) {
			int32_t gx = origin_x + glyph->x;
			int32_t gy = y + glyph->y;
			uint32_t gw = glyph->bitmap.width;
			uint32_t gh = glyph->bitmap.rows;

			glTexImage2D(GL_TEXTURE_2D, 0, GL_ALPHA, gw, gh, 0,
			             GL_ALPHA, GL_UNSIGNED_BYTE, glyph->bitmap.buffer);

			glScissor(gx, gy, gw, gh);

			GLfloat quad[16] = {
				(GLfloat) gx, (GLfloat) gy,               0.0f, 0.0f,
				(GLfloat) (gx + gw), (GLfloat) gy,        1.0f, 0.0f,
				(GLfloat) (gx + gw), (GLfloat) (gy + gh), 1.0f, 1.0f,
				(GLfloat) gx, (GLfloat) (gy + gh),        0.0f, 1.0f,
			};

			GLint uv_loc = glGetAttribLocation(program, "a_uv");
			glBindBuffer(GL_ARRAY_BUFFER, 0);
			glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 4 * sizeof(GLfloat), quad);
			if (uv_loc >= 0) {
				glEnableVertexAttribArray(uv_loc);
				glVertexAttribPointer(uv_loc, 2, GL_FLOAT, GL_FALSE, 4 * sizeof(GLfloat), quad + 2);
			}
			glDrawArrays(GL_TRIANGLE_FAN, 0, 4);
			if (uv_loc >= 0)
				glDisableVertexAttribArray(uv_loc);
		}

		origin_x += glyph->advance;
	}

	glBindTexture(GL_TEXTURE_2D, 0);
	glDeleteTextures(1, &tex);
	glDisableVertexAttribArray(0);
	glDisable(GL_SCISSOR_TEST);

	if (extents)
		extents->advance = origin_x - x;
}

void
renderer_flush(struct wld_renderer *base)
{
	(void) base;
	glFlush();
}

void
renderer_destroy(struct wld_renderer *base)
{
	struct egl_gbm_renderer *renderer = egl_gbm_renderer(base);
	struct egl_gbm_context *context = renderer->context;

	if (make_current(context)) {
		if (renderer->solid)
			glDeleteProgram(renderer->solid);

		if (renderer->textured)
			glDeleteProgram(renderer->textured);

		if (renderer->quad)
			glDeleteBuffers(1, &renderer->quad);
	}

	free(renderer);
}

/* buffer */

bool
buffer_map(struct buffer *base)
{
	struct egl_gbm_buffer *buffer = egl_gbm_buffer(&base->base);

	if (buffer->foreign)
		return buffer->base.base.map != NULL;

	void *map = gbm_bo_map(buffer->bo, 0, 0, base->base.width, base->base.height,
	                       GBM_BO_TRANSFER_READ_WRITE, &buffer->map_stride,
	                       &buffer->map_handle);

	if (!map)
		return false;

	if (buffer->map_stride != base->base.pitch) {
		buffer->shadow = malloc((size_t) base->base.pitch * base->base.height);
		gbm_bo_unmap(buffer->bo, buffer->map_handle);
		buffer->map_handle = NULL;

		if (!buffer->shadow)
			return false;

		buffer->base.base.map = buffer->shadow;
		return true;
	}

	buffer->base.base.map = map;
	return true;
}

bool
buffer_unmap(struct buffer *base)
{
	struct egl_gbm_buffer *buffer = egl_gbm_buffer(&base->base);

	if (buffer->foreign)
		return true;

	if (buffer->shadow) {
		void *map = gbm_bo_map(buffer->bo, 0, 0, base->base.width, base->base.height,
		                       GBM_BO_TRANSFER_WRITE, &buffer->map_stride,
		                       &buffer->map_handle);

		if (map) {
			for (uint32_t y = 0; y < base->base.height; ++y) {
				memcpy((uint8_t *) map + y * buffer->map_stride,
				       (uint8_t *) buffer->shadow + y * base->base.pitch,
				       base->base.width * 4);
			}
			gbm_bo_unmap(buffer->bo, buffer->map_handle);
		}

		free(buffer->shadow);
		buffer->shadow = NULL;
		buffer->base.base.map = NULL;
		return true;
	}

	if (buffer->base.base.map) {
		gbm_bo_unmap(buffer->bo, buffer->map_handle);
		buffer->base.base.map = NULL;
	}

	return true;
}

void
buffer_flush(struct buffer *base)
{
	struct egl_gbm_buffer *buffer = egl_gbm_buffer(&base->base);

	if (buffer->shadow && buffer->base.base.map) {
		void *map = gbm_bo_map(buffer->bo, 0, 0, base->base.width, base->base.height,
		                       GBM_BO_TRANSFER_WRITE, &buffer->map_stride,
		                       &buffer->map_handle);
		if (map) {
			pixman_box32_t *boxes;
			int count;
			boxes = pixman_region32_rectangles(&base->base.damage, &count);
			while (count--) {
				for (int32_t y = boxes->y1; y < boxes->y2; ++y) {
					size_t src_off = (size_t) y * base->base.pitch + (size_t) boxes->x1 * 4;
					size_t dst_off = (size_t) y * buffer->map_stride + (size_t) boxes->x1 * 4;
					size_t size = (size_t) (boxes->x2 - boxes->x1) * 4;
					memcpy((uint8_t *) map + dst_off,
					       (uint8_t *) buffer->base.base.map + src_off, size);
				}
				++boxes;
			}
			gbm_bo_unmap(buffer->bo, buffer->map_handle);
		}
	}

	glFinish();
}

void
buffer_destroy(struct buffer *base)
{
	struct egl_gbm_buffer *buffer = egl_gbm_buffer(&base->base);
	struct egl_gbm_context *context = buffer->context;

	if (make_current(context)) {
		if (buffer->fbo)
			context->DeleteFramebuffers(1, &buffer->fbo);

		if (buffer->name)
			glDeleteTextures(1, &buffer->name);
	}

	if (buffer->fb_id)
		drmModeRmFB(context->fd, buffer->fb_id);

	if (buffer->image)
		context->DestroyImage(context->dpy, buffer->image);

	if (buffer->prime_fd >= 0)
		close(buffer->prime_fd);

	for (uint32_t plane = 0; plane < EGL_GBM_MAX_PLANES; ++plane) {
		if (buffer->handles[plane]) {
			struct drm_gem_close close_gem = {.handle = buffer->handles[plane]};
			drmIoctl(context->fd, DRM_IOCTL_GEM_CLOSE, &close_gem);
		}
	}

	if (buffer->bo)
		gbm_bo_destroy(buffer->bo);

	free(buffer);
}

/* 
you get a call


...its from didy	
 */
