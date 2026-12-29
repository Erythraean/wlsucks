#ifdef WLS_BACKEND_FBDEV

#include <stdbool.h>
#include "util.h"

EXPORT struct wls_dmabuf *wls_dmabuf_get(struct wl_resource *res) {
	(void)res;
	return NULL;
}

EXPORT bool wls_texture_from_dmabuf(struct wls_texture *tex, struct wls_server *srv,
				    struct wls_dmabuf *db) {
	(void)tex;
	(void)srv;
	(void)db;
	return false;
}

EXPORT bool wls_dmabuf_init(struct wls_server *srv) {
	(void)srv;
	return true;
}

#else

#define _POSIX_C_SOURCE 200809L
#define GL_GLEXT_PROTOTYPES

#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES2/gl2.h>
#include <GLES2/gl2ext.h>
#include <drm_fourcc.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#include <wayland-server-protocol.h>
#include <xf86drm.h>

#include "linux-dmabuf-v1-protocol.h"
#include "util.h"

struct dmabuf_plane {
	int fd;
	uint32_t offset;
	uint32_t stride;
	uint64_t modifier;
};

struct dmabuf_params {
	struct wls_server *srv;
	int num_planes;
	struct dmabuf_plane planes[WLS_DMABUF_MAX_PLANES];
};

/* layout of each 16 byte entry in v4 feedback format table */
struct dmabuf_fmt_entry {
	uint32_t format;
	uint32_t padding;
	uint64_t modifier;
};

static const uint32_t supported_fmts[] = {
	DRM_FORMAT_ARGB8888,
	DRM_FORMAT_XRGB8888,
	DRM_FORMAT_ABGR8888,
	DRM_FORMAT_XBGR8888,
};

#define NUM_SUPPORTED_FMTS (sizeof(supported_fmts) / sizeof(supported_fmts[0]))

static void destroy_dmabuf_buffer(struct wl_resource *res) {
	struct wls_dmabuf *dmabuf = wl_resource_get_user_data(res);
	if (!dmabuf) return;

	for (int i = 0; i < dmabuf->num_planes; i++) {
		if (dmabuf->fds[i] >= 0) {
			close(dmabuf->fds[i]);
		}
	}
	free(dmabuf);
}

static const struct wl_buffer_interface dmabuf_buffer_impl = {
	.destroy = wls_destroy_resource,
};

EXPORT struct wls_dmabuf *wls_dmabuf_get(struct wl_resource *res) {
	if (!res || !wl_resource_instance_of(res, &wl_buffer_interface, &dmabuf_buffer_impl)) {
		return NULL;
	}
	return wl_resource_get_user_data(res);
}

EXPORT bool wls_texture_from_dmabuf(struct wls_texture *tex, struct wls_server *srv,
				    struct wls_dmabuf *dmabuf) {
	static PFNEGLCREATEIMAGEKHRPROC create_img_fn;
	static PFNEGLDESTROYIMAGEKHRPROC destroy_img_fn;
	static PFNGLEGLIMAGETARGETTEXTURE2DOESPROC target_tex_fn;

	if (!create_img_fn) {
		create_img_fn = (PFNEGLCREATEIMAGEKHRPROC)eglGetProcAddress("eglCreateImageKHR");
		destroy_img_fn = (PFNEGLDESTROYIMAGEKHRPROC)eglGetProcAddress("eglDestroyImageKHR");
		target_tex_fn = (PFNGLEGLIMAGETARGETTEXTURE2DOESPROC)
			eglGetProcAddress("glEGLImageTargetTexture2DOES");
	}

	if (!create_img_fn || !destroy_img_fn || !target_tex_fn || dmabuf->num_planes < 1) {
		return false;
	}

	static const EGLint plane_fd_keys[4] = {
		EGL_DMA_BUF_PLANE0_FD_EXT,
		EGL_DMA_BUF_PLANE1_FD_EXT,
		EGL_DMA_BUF_PLANE2_FD_EXT,
		EGL_DMA_BUF_PLANE3_FD_EXT,
	};
	static const EGLint plane_off_keys[4] = {
		EGL_DMA_BUF_PLANE0_OFFSET_EXT,
		EGL_DMA_BUF_PLANE1_OFFSET_EXT,
		EGL_DMA_BUF_PLANE2_OFFSET_EXT,
		EGL_DMA_BUF_PLANE3_OFFSET_EXT,
	};
	static const EGLint plane_pitch_keys[4] = {
		EGL_DMA_BUF_PLANE0_PITCH_EXT,
		EGL_DMA_BUF_PLANE1_PITCH_EXT,
		EGL_DMA_BUF_PLANE2_PITCH_EXT,
		EGL_DMA_BUF_PLANE3_PITCH_EXT,
	};
	static const EGLint plane_mod_lo_keys[4] = {
		EGL_DMA_BUF_PLANE0_MODIFIER_LO_EXT,
		EGL_DMA_BUF_PLANE1_MODIFIER_LO_EXT,
		EGL_DMA_BUF_PLANE2_MODIFIER_LO_EXT,
		EGL_DMA_BUF_PLANE3_MODIFIER_LO_EXT,
	};
	static const EGLint plane_mod_hi_keys[4] = {
		EGL_DMA_BUF_PLANE0_MODIFIER_HI_EXT,
		EGL_DMA_BUF_PLANE1_MODIFIER_HI_EXT,
		EGL_DMA_BUF_PLANE2_MODIFIER_HI_EXT,
		EGL_DMA_BUF_PLANE3_MODIFIER_HI_EXT,
	};

	EGLint attrs[64];
	int pos = 0;

	attrs[pos++] = EGL_WIDTH;
	attrs[pos++] = dmabuf->width;
	attrs[pos++] = EGL_HEIGHT;
	attrs[pos++] = dmabuf->height;
	attrs[pos++] = EGL_LINUX_DRM_FOURCC_EXT;
	attrs[pos++] = (EGLint)dmabuf->format;

	for (int i = 0; i < dmabuf->num_planes && i < 4; i++) {
		attrs[pos++] = plane_fd_keys[i];
		attrs[pos++] = dmabuf->fds[i];
		attrs[pos++] = plane_off_keys[i];
		attrs[pos++] = (EGLint)dmabuf->offsets[i];
		attrs[pos++] = plane_pitch_keys[i];
		attrs[pos++] = (EGLint)dmabuf->strides[i];

		if (dmabuf->modifiers[i] != DRM_FORMAT_MOD_INVALID) {
			attrs[pos++] = plane_mod_lo_keys[i];
			attrs[pos++] = (EGLint)(dmabuf->modifiers[i] & 0xffffffffULL);
			attrs[pos++] = plane_mod_hi_keys[i];
			attrs[pos++] = (EGLint)(dmabuf->modifiers[i] >> 32);
		}
	}
	attrs[pos] = EGL_NONE;

	EGLImageKHR egl_img = create_img_fn(srv->egl_dpy, EGL_NO_CONTEXT,
					    EGL_LINUX_DMA_BUF_EXT, NULL, attrs);
	if (egl_img == EGL_NO_IMAGE_KHR) {
		return false;
	}

	if (tex->id && !tex->external) {
		glDeleteTextures(1, &tex->id);
		tex->id = 0;
	}
	if (!tex->id) {
		glGenTextures(1, &tex->id);
	}

	tex->width = dmabuf->width;
	tex->height = dmabuf->height;
	tex->has_alpha = (dmabuf->format == DRM_FORMAT_ARGB8888 ||
			  dmabuf->format == DRM_FORMAT_ABGR8888);
	tex->external = true;

	glBindTexture(GL_TEXTURE_EXTERNAL_OES, tex->id);
	glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
	glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
	glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
	glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
	target_tex_fn(GL_TEXTURE_EXTERNAL_OES, egl_img);
	glBindTexture(GL_TEXTURE_EXTERNAL_OES, 0);

	destroy_img_fn(srv->egl_dpy, egl_img);
	return true;
}

static void destroy_dmabuf_params(struct wl_resource *res) {
	struct dmabuf_params *params = wl_resource_get_user_data(res);
	if (!params) return;

	for (int i = 0; i < WLS_DMABUF_MAX_PLANES; i++) {
		if (params->planes[i].fd >= 0) {
			close(params->planes[i].fd);
		}
	}
	free(params);
}

static void params_handle_add(struct wl_client *client, struct wl_resource *res,
			      int32_t fd, uint32_t plane_idx, uint32_t offset,
			      uint32_t stride, uint32_t mod_hi, uint32_t mod_lo) {
	(void)client;
	struct dmabuf_params *params = wl_resource_get_user_data(res);

	if (plane_idx >= WLS_DMABUF_MAX_PLANES) {
		close(fd);
		return;
	}
	if (params->planes[plane_idx].fd >= 0) {
		close(params->planes[plane_idx].fd);
	}

	params->planes[plane_idx] = (struct dmabuf_plane){
		.fd = fd,
		.offset = offset,
		.stride = stride,
		.modifier = ((uint64_t)mod_hi << 32) | mod_lo,
	};

	if ((int)plane_idx + 1 > params->num_planes) {
		params->num_planes = (int)plane_idx + 1;
	}
}

static struct wl_resource *create_dmabuf_buffer(struct wl_client *client,
						struct dmabuf_params *params,
						uint32_t id, int32_t width, int32_t height,
						uint32_t fmt, uint32_t flags) {
	struct wls_dmabuf *dmabuf = calloc(1, sizeof(*dmabuf));
	if (!dmabuf) return NULL;

	dmabuf->width = width;
	dmabuf->height = height;
	dmabuf->format = fmt;
	dmabuf->flags = flags;
	dmabuf->num_planes = params->num_planes;

	for (int i = 0; i < WLS_DMABUF_MAX_PLANES; i++) {
		dmabuf->fds[i] = params->planes[i].fd;
		params->planes[i].fd = -1;
		dmabuf->offsets[i] = params->planes[i].offset;
		dmabuf->strides[i] = params->planes[i].stride;
		dmabuf->modifiers[i] = params->planes[i].modifier;
	}

	dmabuf->resource = wl_resource_create(client, &wl_buffer_interface, 1, id);
	if (!dmabuf->resource) {
		for (int i = 0; i < dmabuf->num_planes; i++) {
			if (dmabuf->fds[i] >= 0) close(dmabuf->fds[i]);
		}
		free(dmabuf);
		return NULL;
	}

	wl_resource_set_implementation(dmabuf->resource, &dmabuf_buffer_impl,
				       dmabuf, destroy_dmabuf_buffer);
	return dmabuf->resource;
}

static void params_handle_create(struct wl_client *client, struct wl_resource *res,
				 int32_t width, int32_t height, uint32_t fmt, uint32_t flags) {
	struct dmabuf_params *params = wl_resource_get_user_data(res);
	struct wl_resource *buf_res = create_dmabuf_buffer(client, params, 0, width, height, fmt, flags);

	if (buf_res) {
		zwp_linux_buffer_params_v1_send_created(res, buf_res);
	} else {
		zwp_linux_buffer_params_v1_send_failed(res);
	}
}

static void params_handle_create_immed(struct wl_client *client, struct wl_resource *res,
				       uint32_t id, int32_t width, int32_t height,
				       uint32_t fmt, uint32_t flags) {
	struct dmabuf_params *params = wl_resource_get_user_data(res);
	if (!create_dmabuf_buffer(client, params, id, width, height, fmt, flags)) {
		wl_client_post_no_memory(client);
	}
}

static const struct zwp_linux_buffer_params_v1_interface dmabuf_params_impl = {
	.destroy = wls_destroy_resource,
	.add = params_handle_add,
	.create = params_handle_create,
	.create_immed = params_handle_create_immed,
};

static void dmabuf_create_params(struct wl_client *client, struct wl_resource *res, uint32_t id) {
	struct dmabuf_params *params = calloc(1, sizeof(*params));
	if (!params) {
		wl_client_post_no_memory(client);
		return;
	}

	params->srv = wl_resource_get_user_data(res);
	for (int i = 0; i < WLS_DMABUF_MAX_PLANES; i++) {
		params->planes[i].fd = -1;
	}

	struct wl_resource *params_res = wl_resource_create(client,
							    &zwp_linux_buffer_params_v1_interface,
							    wl_resource_get_version(res), id);
	if (!params_res) {
		free(params);
		wl_client_post_no_memory(client);
		return;
	}

	wl_resource_set_implementation(params_res, &dmabuf_params_impl,
				       params, destroy_dmabuf_params);
}

static size_t query_format_modifiers(struct wls_server *srv, uint32_t fmt,
				     uint64_t *out_mods, size_t max_mods) {
	PFNEGLQUERYDMABUFMODIFIERSEXTPROC query_mods =
		(PFNEGLQUERYDMABUFMODIFIERSEXTPROC)eglGetProcAddress("eglQueryDmaBufModifiersEXT");
	EGLint count = 0;
	size_t written = 0;

	if (query_mods && query_mods(srv->egl_dpy, (EGLint)fmt, 0, NULL, NULL, &count) && count > 0) {
		EGLuint64KHR *mods = calloc((size_t)count, sizeof(*mods));
		if (mods && query_mods(srv->egl_dpy, (EGLint)fmt, count, mods, NULL, &count)) {
			for (EGLint i = 0; i < count && written < max_mods; i++) {
				/* Skip LINEAR (0) because proprietary NVIDIA rejects linear scanout/import */
				if (mods[i] == DRM_FORMAT_MOD_LINEAR) continue;
				out_mods[written++] = (uint64_t)mods[i];
			}
		}
		free(mods);
	}

	/* Fall back to implicit modifier only if EGL returned no explicit GPU modifiers */
	if (written == 0 && max_mods > 0) {
		out_mods[written++] = DRM_FORMAT_MOD_INVALID;
	}
	return written;
}

static bool get_drm_render_dev(struct wls_server *srv, dev_t *out_dev) {
	struct stat st;
	char *render_node = drmGetRenderDeviceNameFromFd(srv->drm_fd);
	if (render_node) {
		int rc = stat(render_node, &st);
		free(render_node);
		if (rc == 0) {
			*out_dev = st.st_rdev;
			return true;
		}
	}
	if (fstat(srv->drm_fd, &st) == 0) {
		*out_dev = st.st_rdev;
		return true;
	}
	return false;
}

static int create_feedback_table(struct wls_server *srv, size_t *out_size, uint16_t *out_count) {
	struct dmabuf_fmt_entry entries[256];
	uint64_t mods[64];
	uint16_t total = 0;

	for (size_t f = 0; f < NUM_SUPPORTED_FMTS; f++) {
		size_t n = query_format_modifiers(srv, supported_fmts[f], mods, 64);
		for (size_t m = 0; m < n && total < 256; m++) {
			entries[total++] = (struct dmabuf_fmt_entry){
				.format = supported_fmts[f],
				.padding = 0,
				.modifier = mods[m],
			};
		}
	}

	size_t byte_len = total * sizeof(struct dmabuf_fmt_entry);
	char tmpl[] = "/tmp/wls-dmabuf-tbl-XXXXXX";
	int fd = mkstemp(tmpl);
	if (fd < 0) return -1;
	unlink(tmpl);

	if (ftruncate(fd, (off_t)byte_len) < 0) {
		close(fd);
		return -1;
	}

	void *map = mmap(NULL, byte_len, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	if (map == MAP_FAILED) {
		close(fd);
		return -1;
	}

	memcpy(map, entries, byte_len);
	munmap(map, byte_len);

	*out_size = byte_len;
	*out_count = total;
	return fd;
}

static const struct zwp_linux_dmabuf_feedback_v1_interface feedback_impl = {
	.destroy = wls_destroy_resource,
};

static void send_dmabuf_feedback(struct wls_server *srv, struct wl_client *client, uint32_t id) {
	struct wl_resource *fb_res = wl_resource_create(client,
							&zwp_linux_dmabuf_feedback_v1_interface,
							4, id);
	if (!fb_res) {
		wl_client_post_no_memory(client);
		return;
	}
	wl_resource_set_implementation(fb_res, &feedback_impl, NULL, NULL);

	dev_t dev_id = 0;
	if (!get_drm_render_dev(srv, &dev_id)) return;

	size_t tbl_size = 0;
	uint16_t entry_count = 0;
	int tbl_fd = create_feedback_table(srv, &tbl_size, &entry_count);
	if (tbl_fd < 0) return;

	struct wl_array dev_arr;
	wl_array_init(&dev_arr);
	dev_t *dev_ptr = wl_array_add(&dev_arr, sizeof(dev_t));
	if (dev_ptr) *dev_ptr = dev_id;

	struct wl_array idx_arr;
	wl_array_init(&idx_arr);
	for (uint16_t i = 0; i < entry_count; i++) {
		uint16_t *slot = wl_array_add(&idx_arr, sizeof(uint16_t));
		if (slot) *slot = i;
	}

	zwp_linux_dmabuf_feedback_v1_send_main_device(fb_res, &dev_arr);
	zwp_linux_dmabuf_feedback_v1_send_format_table(fb_res, tbl_fd, (uint32_t)tbl_size);

	zwp_linux_dmabuf_feedback_v1_send_tranche_target_device(fb_res, &dev_arr);
	zwp_linux_dmabuf_feedback_v1_send_tranche_formats(fb_res, &idx_arr);
	zwp_linux_dmabuf_feedback_v1_send_tranche_flags(fb_res, 0);
	zwp_linux_dmabuf_feedback_v1_send_tranche_done(fb_res);
	zwp_linux_dmabuf_feedback_v1_send_done(fb_res);

	wl_array_release(&idx_arr);
	wl_array_release(&dev_arr);
	close(tbl_fd);
}

static void dmabuf_get_default_feedback(struct wl_client *client, struct wl_resource *res,
					uint32_t id) {
	send_dmabuf_feedback(wl_resource_get_user_data(res), client, id);
}

static void dmabuf_get_surface_feedback(struct wl_client *client, struct wl_resource *res,
					uint32_t id, struct wl_resource *surf_res) {
	(void)surf_res;
	send_dmabuf_feedback(wl_resource_get_user_data(res), client, id);
}

static const struct zwp_linux_dmabuf_v1_interface dmabuf_impl = {
	.destroy = wls_destroy_resource,
	.create_params = dmabuf_create_params,
	.get_default_feedback = dmabuf_get_default_feedback,
	.get_surface_feedback = dmabuf_get_surface_feedback,
};

static void bind_dmabuf(struct wl_client *client, void *data, uint32_t ver, uint32_t id) {
	struct wl_resource *res = wl_resource_create(client, &zwp_linux_dmabuf_v1_interface, ver, id);
	if (!res) return;

	wl_resource_set_implementation(res, &dmabuf_impl, data, NULL);

	if (ver >= 4) return;

	uint64_t mods[64];
	for (size_t i = 0; i < NUM_SUPPORTED_FMTS; i++) {
		uint32_t fmt = supported_fmts[i];
		if (ver < 3) {
			zwp_linux_dmabuf_v1_send_format(res, fmt);
			continue;
		}
		size_t n = query_format_modifiers(data, fmt, mods, 64);
		for (size_t m = 0; m < n; m++) {
			zwp_linux_dmabuf_v1_send_modifier(res, fmt,
							  (uint32_t)(mods[m] >> 32),
							  (uint32_t)mods[m]);
		}
	}
}

EXPORT bool wls_dmabuf_init(struct wls_server *srv) {
	return wl_global_create(srv->display, &zwp_linux_dmabuf_v1_interface, 4, srv, bind_dmabuf) != NULL;
}

#endif
