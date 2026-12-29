#ifdef WLS_BACKEND_FBDEV

#include <pixman.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "util.h"

static struct wls_output *cur_out;

static uint16_t f32_to_u16(float v) {
	if (v <= 0.0f) return 0;
	if (v >= 1.0f) return 0xffff;
	return (uint16_t)(v * 65535.0f + 0.5f);
}

EXPORT bool wls_renderer_init(struct wls_server *srv, struct wls_renderer *r) {
	(void)srv;
	memset(r, 0, sizeof(*r));
	pixman_region32_init(&r->clip);
	return true;
}

EXPORT void wls_renderer_finish(struct wls_server *srv, struct wls_renderer *r) {
	(void)srv;
	if (!r) return;
	pixman_region32_fini(&r->clip);
	r->target = NULL;
}

EXPORT void wls_render_begin(struct wls_renderer *r, struct wls_output *out) {
	r->target = out;
	cur_out = out;
	r->has_clip = false;
	pixman_region32_clear(&r->clip);
	if (out && out->back_img)
		pixman_image_set_clip_region32(out->back_img, NULL);
}

EXPORT void wls_render_clear(float cr, float cg, float cb, float ca) {
	if (!cur_out || !cur_out->back_img) return;
	pixman_color_t col = {
		f32_to_u16(cr),
		f32_to_u16(cg),
		f32_to_u16(cb),
		f32_to_u16(ca),
	};
	pixman_rectangle16_t box = {
		0, 0,
		(uint16_t)cur_out->width,
		(uint16_t)cur_out->height,
	};
	pixman_image_fill_rectangles(PIXMAN_OP_SRC, cur_out->back_img, &col, 1, &box);
}

EXPORT void wls_render_scissor(struct wls_output *out, const struct wls_box *box) {
	if (!out || !out->back_img) return;
	if (!box) {
		pixman_image_set_clip_region32(out->back_img, NULL);
		return;
	}
	pixman_region32_t reg;
	pixman_region32_init_rect(&reg, box->x, box->y, (uint32_t)box->width, (uint32_t)box->height);
	pixman_image_set_clip_region32(out->back_img, &reg);
	pixman_region32_fini(&reg);
}

EXPORT void wls_render_rect(struct wls_renderer *r, struct wls_box box, const float rgba[4]) {
	if (!r || !r->target || !r->target->back_img) return;
	int32_t x0 = box.x < 0 ? 0 : box.x;
	int32_t y0 = box.y < 0 ? 0 : box.y;
	int32_t x1 = box.x + box.width;
	int32_t y1 = box.y + box.height;
	if (x1 > r->target->width) x1 = r->target->width;
	if (y1 > r->target->height) y1 = r->target->height;
	if (x1 <= x0 || y1 <= y0) return;

	pixman_color_t col = {
		f32_to_u16(rgba[0] * rgba[3]),
		f32_to_u16(rgba[1] * rgba[3]),
		f32_to_u16(rgba[2] * rgba[3]),
		f32_to_u16(rgba[3]),
	};
	pixman_rectangle16_t rect = {
		(int16_t)x0, (int16_t)y0,
		(uint16_t)(x1 - x0), (uint16_t)(y1 - y0),
	};
	pixman_image_fill_rectangles(PIXMAN_OP_OVER, r->target->back_img, &col, 1, &rect);
}

EXPORT void wls_render_texture(struct wls_renderer *r, struct wls_texture *tex,
			       struct wls_box dst, float alpha) {
	if (!r || !r->target || !r->target->back_img) return;
	if (!tex || !tex->img || dst.width <= 0 || dst.height <= 0 || tex->width <= 0 || tex->height <= 0)
		return;

	pixman_image_t *mask = NULL;
	if (alpha < 0.999f) {
		pixman_color_t a = { .alpha = f32_to_u16(alpha) };
		mask = pixman_image_create_solid_fill(&a);
	}

	bool scaled = (dst.width != tex->width || dst.height != tex->height);
	if (scaled) {
		pixman_transform_t xf;
		pixman_transform_init_scale(
			&xf,
			pixman_double_to_fixed((double)tex->width / dst.width),
			pixman_double_to_fixed((double)tex->height / dst.height)
		);
		pixman_image_set_transform(tex->img, &xf);
		pixman_image_set_filter(tex->img, PIXMAN_FILTER_BILINEAR, NULL, 0);
	}

	pixman_op_t op = (tex->has_alpha || mask) ? PIXMAN_OP_OVER : PIXMAN_OP_SRC;
	pixman_image_composite32(op, tex->img, mask, r->target->back_img,
				 0, 0, 0, 0, dst.x, dst.y, dst.width, dst.height);

	if (scaled) {
		pixman_image_set_transform(tex->img, NULL);
		pixman_image_set_filter(tex->img, PIXMAN_FILTER_NEAREST, NULL, 0);
	}
	if (mask) pixman_image_unref(mask);
}

EXPORT bool wls_texture_from_shm(struct wls_texture *tex, struct wl_shm_buffer *shm) {
	if (!tex || !shm) return false;
	uint32_t fmt = wl_shm_buffer_get_format(shm);
	if (fmt != WL_SHM_FORMAT_ARGB8888 && fmt != WL_SHM_FORMAT_XRGB8888) return false;

	int32_t w = wl_shm_buffer_get_width(shm);
	int32_t h = wl_shm_buffer_get_height(shm);
	int32_t stride = wl_shm_buffer_get_stride(shm);
	if (w <= 0 || h <= 0) return false;

	wls_texture_destroy(tex);
	tex->pixels = malloc((size_t)w * (size_t)h * 4);
	if (!tex->pixels) return false;

	pixman_format_code_t pfmt = (fmt == WL_SHM_FORMAT_ARGB8888) ? PIXMAN_a8r8g8b8 : PIXMAN_x8r8g8b8;
	tex->img = pixman_image_create_bits(pfmt, w, h, tex->pixels, w * 4);
	if (!tex->img) {
		free(tex->pixels);
		tex->pixels = NULL;
		return false;
	}

	wl_shm_buffer_begin_access(shm);
	const uint8_t *src = wl_shm_buffer_get_data(shm);
	uint8_t *dst = (uint8_t *)tex->pixels;
	for (int32_t y = 0; y < h; y++)
		memcpy(dst + (size_t)y * (size_t)w * 4, src + (size_t)y * (size_t)stride, (size_t)w * 4);
	wl_shm_buffer_end_access(shm);

	tex->width = w;
	tex->height = h;
	tex->has_alpha = (fmt == WL_SHM_FORMAT_ARGB8888);
	tex->external = false;
	return true;
}

EXPORT void wls_texture_destroy(struct wls_texture *tex) {
	if (!tex) return;
	if (tex->img) {
		pixman_image_unref(tex->img);
		tex->img = NULL;
	}
	if (tex->pixels) {
		free(tex->pixels);
		tex->pixels = NULL;
	}
}
#else

#define GL_GLEXT_PROTOTYPES
#include <EGL/egl.h>
#include <GLES2/gl2.h>
#include <GLES2/gl2ext.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>

#include "util.h"

static const char *vert_shader_src =
	"attribute vec2 a_pos, a_uv;\n"
	"uniform mat4 u_proj;\n"
	"varying vec2 v_uv;\n"
	"void main() {\n"
	"  v_uv = a_uv;\n"
	"  gl_Position = u_proj * vec4(a_pos, 0.0, 1.0);\n"
	"}\n";

static const char *frag_shader_src =
	"#extension GL_OES_EGL_image_external : require\n"
	"precision mediump float;\n"
	"varying vec2 v_uv;\n"
	"uniform sampler2D u_tex;\n"
	"uniform samplerExternalOES u_ext_tex;\n"
	"uniform vec4 u_color;\n"
	"uniform int u_mode;\n"
	"void main() {\n"
	"  if (u_mode == 0) {\n"
	"    gl_FragColor = u_color;\n"
	"  } else if (u_mode == 1) {\n"
	"    vec4 c = texture2D(u_tex, v_uv);\n"
	"    gl_FragColor = vec4(c.bgr, c.a) * u_color;\n"
	"  } else if (u_mode == 2) {\n"
	"    vec4 c = texture2D(u_tex, v_uv);\n"
	"    gl_FragColor = vec4(c.bgr, 1.0) * u_color.a;\n"
	"  } else if (u_mode == 3) {\n"
	"    vec4 c = texture2D(u_ext_tex, v_uv);\n"
	"    gl_FragColor = vec4(c.rgb, c.a) * u_color.a;\n"
	"  } else {\n"
	"    vec4 c = texture2D(u_ext_tex, v_uv);\n"
	"    gl_FragColor = vec4(c.rgb, 1.0) * u_color.a;\n"
	"  }\n"
	"}\n";

static GLuint compile_shader(GLenum shader_type, const char *src) {
	GLuint sh = glCreateShader(shader_type);
	glShaderSource(sh, 1, &src, NULL);
	glCompileShader(sh);

	GLint status = 0;
	glGetShaderiv(sh, GL_COMPILE_STATUS, &status);
	if (!status) {
		glDeleteShader(sh);
		return 0;
	}
	return sh;
}

EXPORT bool wls_renderer_init(struct wls_server *srv, struct wls_renderer *r) {
	EGLSurface surf = EGL_NO_SURFACE;
	if (!wl_list_empty(&srv->outputs)) {
		struct wls_output *out = wl_container_of(srv->outputs.next, out, link);
		surf = out->egl_surf;
	}

	if (!eglMakeCurrent(srv->egl_dpy, surf, surf, srv->egl_ctx)) return false;

	GLuint vs = compile_shader(GL_VERTEX_SHADER, vert_shader_src);
	GLuint fs = compile_shader(GL_FRAGMENT_SHADER, frag_shader_src);
	if (!vs || !fs) {
		if (vs) glDeleteShader(vs);
		if (fs) glDeleteShader(fs);
		return false;
	}

	GLuint prog = glCreateProgram();
	glAttachShader(prog, vs);
	glAttachShader(prog, fs);
	glLinkProgram(prog);
	glDeleteShader(vs);
	glDeleteShader(fs);

	GLint linked = 0;
	glGetProgramiv(prog, GL_LINK_STATUS, &linked);
	if (!linked) {
		glDeleteProgram(prog);
		return false;
	}

	r->prog = prog;
	r->attr_pos = glGetAttribLocation(prog, "a_pos");
	r->attr_uv = glGetAttribLocation(prog, "a_uv");
	r->unif_proj = glGetUniformLocation(prog, "u_proj");
	r->unif_tex = glGetUniformLocation(prog, "u_tex");
	r->unif_color = glGetUniformLocation(prog, "u_color");
	r->unif_mode = glGetUniformLocation(prog, "u_mode");

	/* bind 2dih sampler to unit 0 and external oes sampler to unit 1 */
	glUseProgram(prog);
	glUniform1i(r->unif_tex, 0);
	glUniform1i(glGetUniformLocation(prog, "u_ext_tex"), 1);

	glEnable(GL_BLEND);
	glBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
	return true;
}

EXPORT void wls_renderer_finish(struct wls_server *srv, struct wls_renderer *r) {
	(void)srv;
	if (!r->prog) return;
	glDeleteProgram(r->prog);
	r->prog = 0;
}

EXPORT void wls_render_begin(struct wls_renderer *r, struct wls_output *out) {
	eglMakeCurrent(out->srv->egl_dpy, out->egl_surf, out->egl_surf, out->srv->egl_ctx);
	glViewport(0, 0, out->width, out->height);
	glDisable(GL_SCISSOR_TEST);
	glUseProgram(r->prog);

	/* top left origin ortho projection for wayland surface coords */
	float w = (float)out->width;
	float h = (float)out->height;
	const float ortho[16] = {
		 2.0f / w,  0.0f,      0.0f, 0.0f,
		 0.0f,     -2.0f / h,  0.0f, 0.0f,
		 0.0f,      0.0f,     -1.0f, 0.0f,
		-1.0f,      1.0f,      0.0f, 1.0f,
	};
	glUniformMatrix4fv(r->unif_proj, 1, GL_FALSE, ortho);
}

EXPORT void wls_render_clear(float cr, float cg, float cb, float ca) {
	glClearColor(cr, cg, cb, ca);
	glClear(GL_COLOR_BUFFER_BIT);
}

EXPORT void wls_render_scissor(struct wls_output *out, const struct wls_box *box) {
	if (!box) {
		glDisable(GL_SCISSOR_TEST);
		return;
	}
	/* flip y from top left wl coords to bottom left gl viewport coords */
	glEnable(GL_SCISSOR_TEST);
	glScissor(box->x, out->height - (box->y + box->height), box->width, box->height);
}

static void draw_quad(struct wls_renderer *r, struct wls_box box) {
	float x0 = (float)box.x;
	float y0 = (float)box.y;
	float x1 = (float)(box.x + box.width);
	float y1 = (float)(box.y + box.height);

	const float vtx[8] = {
		x0, y0,
		x1, y0,
		x0, y1,
		x1, y1,
	};
	static const float uv[8] = { 0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 1.0f, 1.0f, 1.0f };

	glEnableVertexAttribArray((GLuint)r->attr_pos);
	glVertexAttribPointer((GLuint)r->attr_pos, 2, GL_FLOAT, GL_FALSE, 0, vtx);
	glEnableVertexAttribArray((GLuint)r->attr_uv);
	glVertexAttribPointer((GLuint)r->attr_uv, 2, GL_FLOAT, GL_FALSE, 0, uv);

	glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);

	glDisableVertexAttribArray((GLuint)r->attr_pos);
	glDisableVertexAttribArray((GLuint)r->attr_uv);
}

EXPORT void wls_render_rect(struct wls_renderer *r, struct wls_box box, const float rgba[4]) {
	glUniform1i(r->unif_mode, 0);
	glUniform4fv(r->unif_color, 1, rgba);
	draw_quad(r, box);
}

EXPORT void wls_render_texture(struct wls_renderer *r, struct wls_texture *tex,
			       struct wls_box dst_box, float alpha) {
	if (!tex || !tex->id) return;

	if (tex->external) {
		glActiveTexture(GL_TEXTURE1);
		glBindTexture(GL_TEXTURE_EXTERNAL_OES, tex->id);
		glUniform1i(r->unif_mode, tex->has_alpha ? 3 : 4);
	} else {
		glActiveTexture(GL_TEXTURE0);
		glBindTexture(GL_TEXTURE_2D, tex->id);
		glUniform1i(r->unif_mode, tex->has_alpha ? 1 : 2);
	}

	glUniform4f(r->unif_color, 1.0f, 1.0f, 1.0f, alpha);
	draw_quad(r, dst_box);
	glBindTexture(tex->external ? GL_TEXTURE_EXTERNAL_OES : GL_TEXTURE_2D, 0);
}

EXPORT bool wls_texture_from_shm(struct wls_texture *tex, struct wl_shm_buffer *shm) {
	uint32_t fmt = wl_shm_buffer_get_format(shm);
	if (fmt != WL_SHM_FORMAT_ARGB8888 && fmt != WL_SHM_FORMAT_XRGB8888) return false;

	int32_t w = wl_shm_buffer_get_width(shm);
	int32_t h = wl_shm_buffer_get_height(shm);
	int32_t stride = wl_shm_buffer_get_stride(shm);

	if (tex->id && tex->external) {
		glDeleteTextures(1, &tex->id);
		tex->id = 0;
	}
	if (!tex->id) glGenTextures(1, &tex->id);

	tex->width = w;
	tex->height = h;
	tex->has_alpha = (fmt == WL_SHM_FORMAT_ARGB8888);
	tex->external = false;

	glBindTexture(GL_TEXTURE_2D, tex->id);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);

	wl_shm_buffer_begin_access(shm);
	const uint8_t *pixels = wl_shm_buffer_get_data(shm);

	if (stride == w * 4) {
		glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, pixels);
	} else {
		/* Upload row-by-row when shm buffer stride has padding (GLES2 lacks GL_UNPACK_ROW_LENGTH) */
		glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
		for (int32_t y = 0; y < h; y++) {
			glTexSubImage2D(GL_TEXTURE_2D, 0, 0, y, w, 1, GL_RGBA,
					GL_UNSIGNED_BYTE, pixels + y * stride);
		}
	}

	wl_shm_buffer_end_access(shm);
	glBindTexture(GL_TEXTURE_2D, 0);
	return true;
}

EXPORT void wls_texture_destroy(struct wls_texture *tex) {
	if (!tex || !tex->id) return;
	glDeleteTextures(1, &tex->id);
	tex->id = 0;
}


#endif
