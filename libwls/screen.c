#ifdef WLS_BACKEND_FBDEV

#include <errno.h>
#include <fcntl.h>
#include <libseat.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>
#include <wayland-server-protocol.h>

#ifdef __FreeBSD__
#include <sys/fbio.h>
#else
#include <linux/fb.h>
#endif

#include "util.h"

static void output_release(struct wl_client *client, struct wl_resource *res) {
	(void)client;
	wl_resource_destroy(res);
}

static const struct wl_output_interface output_impl = {
	.release = output_release,
};

static void bind_output(struct wl_client *client, void *data, uint32_t ver, uint32_t id) {
	struct wls_output *o = data;
	struct wl_resource *res = wl_resource_create(client, &wl_output_interface, ver, id);
	if (!res) return;

	wl_resource_set_implementation(res, &output_impl, o, NULL);
	wl_output_send_geometry(res, o->x, o->y, 0, 0, WL_OUTPUT_SUBPIXEL_UNKNOWN,
				"wlsucks", o->name, WL_OUTPUT_TRANSFORM_NORMAL);
	wl_output_send_mode(res, WL_OUTPUT_MODE_CURRENT | WL_OUTPUT_MODE_PREFERRED,
			    o->width, o->height, o->refresh_mhz);
	if (ver >= WL_OUTPUT_SCALE_SINCE_VERSION) wl_output_send_scale(res, o->scale);
	if (ver >= WL_OUTPUT_NAME_SINCE_VERSION) wl_output_send_name(res, o->name);
	if (ver >= WL_OUTPUT_DONE_SINCE_VERSION) wl_output_send_done(res);
}

static void idle_redraw(void *data) {
	struct wls_output *o = data;
	o->idle_source = NULL;
	if (!o->damage || o->pageflip_pending || !o->srv->session_active) return;

	o->damage = false;
	if (o->srv->cb.output_frame) o->srv->cb.output_frame(o->srv, o);
}

EXPORT void wls_output_damage(struct wls_output *o) {
	if (!o) return;
	o->damage = true;
	if (!o->pageflip_pending && !o->idle_source && o->srv->session_active)
		o->idle_source = wl_event_loop_add_idle(o->srv->loop, idle_redraw, o);
}

static int frame_timer_cb(void *data) {
	struct wls_output *o = data;
	o->pageflip_pending = false;
	if (o->damage && o->srv->session_active && o->srv->cb.output_frame) {
		o->damage = false;
		o->srv->cb.output_frame(o->srv, o);
	}
	return 0;
}

EXPORT bool wls_output_commit(struct wls_output *o) {
	if (!o || !o->srv->session_active || o->pageflip_pending) return false;

	const uint8_t *src = (const uint8_t *)pixman_image_get_data(o->back_img);
	size_t src_stride = (size_t)pixman_image_get_stride(o->back_img);

	if (o->fb_bpp == 32 && pixman_image_get_format(o->fb_img) == PIXMAN_x8r8g8b8) {
		for (int32_t y = 0; y < o->height; y++)
			memcpy(o->fb_mem + (size_t)y * o->fb_stride,
			       src + (size_t)y * src_stride,
			       (size_t)o->width * 4);
	} else {
		pixman_image_set_clip_region32(o->fb_img, NULL);
		pixman_image_composite32(PIXMAN_OP_SRC, o->back_img, NULL, o->fb_img,
					 0, 0, 0, 0, 0, 0, o->width, o->height);
	}

	int ms = o->refresh_mhz > 0 ? (1000000 / o->refresh_mhz) : 16;
	if (ms < 1) ms = 16;
	o->pageflip_pending = true;
	wl_event_source_timer_update(o->frame_timer, ms);
	return true;
}

static bool probe_fb_info(int fd, int32_t *w, int32_t *h, uint32_t *stride,
			  uint32_t *bpp, pixman_format_code_t *fmt, size_t *map_sz) {
#ifdef __FreeBSD__
	struct fbtype fbt;
	int line_bytes = 0;
	if (ioctl(fd, FBIOGTYPE, &fbt) < 0) return false;
	if (ioctl(fd, FBIO_GETLINEWIDTH, &line_bytes) < 0 || line_bytes <= 0)
		line_bytes = fbt.fb_width * ((fbt.fb_depth + 7) / 8);

	*w = fbt.fb_width;
	*h = fbt.fb_height;
	*stride = (uint32_t)line_bytes;
	*bpp = (uint32_t)fbt.fb_depth;
	*map_sz = (size_t)line_bytes * (size_t)fbt.fb_height;

	if (fbt.fb_depth == 32 || fbt.fb_depth == 24) {
		*bpp = 32;
		*fmt = PIXMAN_x8r8g8b8;
		return true;
	}
	if (fbt.fb_depth == 16) {
		*fmt = PIXMAN_r5g6b5;
		return true;
	}
	return false;
#else
	struct fb_fix_screeninfo fi;
	struct fb_var_screeninfo vi;
	if (ioctl(fd, FBIOGET_FSCREENINFO, &fi) < 0 ||
	    ioctl(fd, FBIOGET_VSCREENINFO, &vi) < 0)
		return false;
	if (vi.grayscale || vi.nonstd) return false;

	*w = (int32_t)vi.xres;
	*h = (int32_t)vi.yres;
	*stride = fi.line_length;
	*bpp = vi.bits_per_pixel;
	*map_sz = (size_t)fi.line_length * vi.yres;

	if (vi.bits_per_pixel == 32) {
		if (vi.red.offset == 16 && vi.blue.offset == 0) {
			*fmt = PIXMAN_x8r8g8b8;
			return true;
		}
		if (vi.red.offset == 0 && vi.blue.offset == 16) {
			*fmt = PIXMAN_x8b8g8r8;
			return true;
		}
	} else if (vi.bits_per_pixel == 16) {
		*fmt = PIXMAN_r5g6b5;
		return true;
	}
	return false;
#endif
}

static void destroy_fb_output(struct wls_output *o) {
	if (!o) return;
	if (o->idle_source) wl_event_source_remove(o->idle_source);
	if (o->frame_timer) wl_event_source_remove(o->frame_timer);
	if (o->global) wl_global_destroy(o->global);
	if (o->back_img) pixman_image_unref(o->back_img);
	if (o->fb_img) pixman_image_unref(o->fb_img);
	if (o->fb_mem && o->fb_mem != MAP_FAILED) munmap(o->fb_mem, o->fb_size);
	free(o);
}

EXPORT bool wls_drm_init(struct wls_server *srv) {
	const char *dev = getenv("WLS_FBDEV");
	if (!dev || !*dev) dev = "/dev/fb0";

	int fd = -1;
	int dev_id = libseat_open_device(srv->seat, dev, &fd);
	if (dev_id < 0) {
		fd = open(dev, O_RDWR | O_CLOEXEC);
		if (fd < 0) return false;
	}

	int32_t w = 0, h = 0;
	uint32_t stride = 0, bpp = 0;
	pixman_format_code_t fmt = 0;
	size_t map_sz = 0;

	if (!probe_fb_info(fd, &w, &h, &stride, &bpp, &fmt, &map_sz) || w <= 0 || h <= 0)
		goto err_fd;

	uint8_t *mem = mmap(NULL, map_sz, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	if (mem == MAP_FAILED) goto err_fd;

	struct wls_output *o = calloc(1, sizeof(*o));
	if (!o) {
		munmap(mem, map_sz);
		goto err_fd;
	}

	o->srv = srv;
	o->fb_mem = mem;
	o->fb_size = map_sz;
	o->fb_stride = stride;
	o->fb_bpp = bpp;
	o->width = w;
	o->height = h;
	o->scale = 1;
	o->refresh_mhz = 60000;
	snprintf(o->name, sizeof(o->name), "FB-0");

	o->fb_img = pixman_image_create_bits(fmt, w, h, (uint32_t *)mem, (int)stride);
	o->back_img = pixman_image_create_bits(PIXMAN_x8r8g8b8, w, h, NULL, w * 4);
	o->frame_timer = wl_event_loop_add_timer(srv->loop, frame_timer_cb, o);
	o->global = wl_global_create(srv->display, &wl_output_interface, 4, o, bind_output);

	if (!o->fb_img || !o->back_img || !o->frame_timer || !o->global) {
		destroy_fb_output(o);
		goto err_fd;
	}

	srv->fb_fd = fd;
	srv->fb_dev_id = dev_id;
	wl_list_insert(&srv->outputs, &o->link);
	if (srv->cb.output_add) srv->cb.output_add(srv, o);
	return true;

err_fd:
	if (dev_id >= 0) libseat_close_device(srv->seat, dev_id);
	close(fd);
	return false;
}

EXPORT void wls_drm_resume(struct wls_server *srv) {
	struct wls_output *o;
	wl_list_for_each(o, &srv->outputs, link) {
		o->pageflip_pending = false;
		wls_output_damage(o);
	}
}

EXPORT void wls_drm_finish(struct wls_server *srv) {
	struct wls_output *o, *tmp;
	wl_list_for_each_safe(o, tmp, &srv->outputs, link) {
		wl_list_remove(&o->link);
		destroy_fb_output(o);
	}
	if (srv->fb_fd >= 0) {
		if (srv->fb_dev_id >= 0) libseat_close_device(srv->seat, srv->fb_dev_id);
		close(srv->fb_fd);
		srv->fb_fd = -1;
	}
}
#else

#define GL_GLEXT_PROTOTYPES
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES2/gl2.h>
#include <drm_fourcc.h>
#include <errno.h>
#include <fcntl.h>
#include <gbm.h>
#include <libseat.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <wayland-server-protocol.h>
#include <xf86drm.h>
#include <xf86drmMode.h>

#include "util.h"

struct kms_fb {
	int fd;
	uint32_t id;
};

static void destroy_kms_fb(struct gbm_bo *bo, void *data) {
	(void)bo;
	struct kms_fb *fb = data;
	if (!fb) return;

	if (fb->id) {
		drmModeRmFB(fb->fd, fb->id);
	}
	free(fb);
}

static struct kms_fb *get_or_create_fb(int drm_fd, struct gbm_bo *bo) {
	struct kms_fb *fb = gbm_bo_get_user_data(bo);
	if (fb) return fb;

	fb = calloc(1, sizeof(*fb));
	if (!fb) return NULL;
	fb->fd = drm_fd;

	uint32_t w = gbm_bo_get_width(bo);
	uint32_t h = gbm_bo_get_height(bo);
	uint32_t handles[4] = { gbm_bo_get_handle(bo).u32 };
	uint32_t strides[4] = { gbm_bo_get_stride(bo) };
	uint32_t offsets[4] = { gbm_bo_get_offset(bo, 0) };

	/* Try modern AddFB2 first, falling back to legacy 24/32-bit AddFB */
	if (drmModeAddFB2(drm_fd, w, h, gbm_bo_get_format(bo), handles, strides, offsets, &fb->id, 0) < 0 &&
	    drmModeAddFB(drm_fd, w, h, 24, 32, strides[0], handles[0], &fb->id) < 0) {
		free(fb);
		return NULL;
	}

	gbm_bo_set_user_data(bo, fb, destroy_kms_fb);
	return fb;
}

static void output_handle_release(struct wl_client *client, struct wl_resource *res) {
	(void)client;
	wl_resource_destroy(res);
}

static const struct wl_output_interface output_impl = {
	.release = output_handle_release,
};

static void bind_wl_output(struct wl_client *client, void *data, uint32_t ver, uint32_t id) {
	struct wls_output *out = data;
	struct wl_resource *res = wl_resource_create(client, &wl_output_interface, ver, id);
	if (!res) return;

	wl_resource_set_implementation(res, &output_impl, out, NULL);
	wl_output_send_geometry(res, out->x, out->y, 0, 0, WL_OUTPUT_SUBPIXEL_UNKNOWN,
				"wlsucks", out->name, WL_OUTPUT_TRANSFORM_NORMAL);
	wl_output_send_mode(res, WL_OUTPUT_MODE_CURRENT | WL_OUTPUT_MODE_PREFERRED,
			    out->width, out->height, out->refresh_mhz);

	if (ver >= WL_OUTPUT_SCALE_SINCE_VERSION) {
		wl_output_send_scale(res, out->scale);
	}
	if (ver >= WL_OUTPUT_NAME_SINCE_VERSION) {
		wl_output_send_name(res, out->name);
	}
	if (ver >= WL_OUTPUT_DONE_SINCE_VERSION) {
		wl_output_send_done(res);
	}
}

static void output_idle_redraw(void *data) {
	struct wls_output *out = data;
	out->idle_source = NULL;

	if (!out->damage || out->pageflip_pending || !out->srv->session_active) return;

	out->damage = false;
	if (out->srv->cb.output_frame) {
		out->srv->cb.output_frame(out->srv, out);
	}
}

EXPORT void wls_output_damage(struct wls_output *out) {
	if (!out) return;
	out->damage = true;

	if (!out->pageflip_pending && !out->idle_source && out->srv->session_active) {
		out->idle_source = wl_event_loop_add_idle(out->srv->loop, output_idle_redraw, out);
	}
}

static void handle_page_flip(int fd, unsigned int frame, unsigned int sec,
			     unsigned int usec, void *data) {
	(void)fd;
	(void)frame;
	(void)sec;
	(void)usec;

	struct wls_output *out = data;
	out->pageflip_pending = false;

	if (out->current_bo) {
		gbm_surface_release_buffer(out->gbm_surf, out->current_bo);
	}
	out->current_bo = out->next_bo;
	out->next_bo = NULL;

	if (out->damage && out->srv->session_active && out->srv->cb.output_frame) {
		out->damage = false;
		out->srv->cb.output_frame(out->srv, out);
	}
}

static int on_drm_readable(int fd, uint32_t mask, void *data) {
	(void)mask;
	(void)data;

	drmEventContext ev_ctx = {
		.version = 2,
		.page_flip_handler = handle_page_flip,
	};
	drmHandleEvent(fd, &ev_ctx);
	return 0;
}

EXPORT bool wls_output_commit(struct wls_output *out) {
	struct wls_server *srv = out->srv;
	if (!srv->session_active || out->pageflip_pending) return false;

	eglMakeCurrent(srv->egl_dpy, out->egl_surf, out->egl_surf, srv->egl_ctx);
	if (!eglSwapBuffers(srv->egl_dpy, out->egl_surf)) return false;

	struct gbm_bo *bo = gbm_surface_lock_front_buffer(out->gbm_surf);
	if (!bo) return false;

	struct kms_fb *fb = get_or_create_fb(srv->drm_fd, bo);
	if (!fb) {
		gbm_surface_release_buffer(out->gbm_surf, bo);
		return false;
	}

	/* Initial scanout requires SetCrtc; subsequent frames use async PageFlip */
	if (!out->current_bo) {
		if (drmModeSetCrtc(srv->drm_fd, out->crtc_id, fb->id, 0, 0,
				   &out->connector_id, 1, &out->mode) < 0) {
			gbm_surface_release_buffer(out->gbm_surf, bo);
			return false;
		}
		out->current_bo = bo;
		return true;
	}

	if (drmModePageFlip(srv->drm_fd, out->crtc_id, fb->id, DRM_MODE_PAGE_FLIP_EVENT, out) < 0) {
		gbm_surface_release_buffer(out->gbm_surf, bo);
		return false;
	}

	out->next_bo = bo;
	out->pageflip_pending = true;
	return true;
}

static uint32_t find_connector_crtc(int drm_fd, drmModeRes *res, drmModeConnector *conn) {
	if (conn->encoder_id) {
		drmModeEncoder *enc = drmModeGetEncoder(drm_fd, conn->encoder_id);
		if (enc) {
			uint32_t crtc = enc->crtc_id;
			drmModeFreeEncoder(enc);
			if (crtc) return crtc;
		}
	}

	for (int e = 0; e < conn->count_encoders; e++) {
		drmModeEncoder *enc = drmModeGetEncoder(drm_fd, conn->encoders[e]);
		if (!enc) continue;

		for (int c = 0; c < res->count_crtcs; c++) {
			if (enc->possible_crtcs & (1 << c)) {
				uint32_t crtc = res->crtcs[c];
				drmModeFreeEncoder(enc);
				return crtc;
			}
		}
		drmModeFreeEncoder(enc);
	}
	return 0;
}

static bool init_egl_gbm(struct wls_server *srv) {
	srv->gbm = gbm_create_device(srv->drm_fd);
	if (!srv->gbm) return false;

	PFNEGLGETPLATFORMDISPLAYEXTPROC get_platform_dpy =
		(PFNEGLGETPLATFORMDISPLAYEXTPROC)eglGetProcAddress("eglGetPlatformDisplayEXT");
	srv->egl_dpy = get_platform_dpy
		? get_platform_dpy(EGL_PLATFORM_GBM_KHR, srv->gbm, NULL)
		: eglGetDisplay((EGLNativeDisplayType)srv->gbm);

	if (srv->egl_dpy == EGL_NO_DISPLAY || !eglInitialize(srv->egl_dpy, NULL, NULL)) {
		return false;
	}
	eglBindAPI(EGL_OPENGL_ES_API);

	const EGLint cfg_attrs[] = {
		EGL_SURFACE_TYPE, EGL_WINDOW_BIT,
		EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT,
		EGL_RED_SIZE, 8,
		EGL_GREEN_SIZE, 8,
		EGL_BLUE_SIZE, 8,
		EGL_ALPHA_SIZE, 0,
		EGL_DEPTH_SIZE, 0,
		EGL_STENCIL_SIZE, 0,
		EGL_NONE,
	};

	EGLint num_configs = 0;
	if (!eglChooseConfig(srv->egl_dpy, cfg_attrs, &srv->egl_cfg, 1, &num_configs) || num_configs < 1) {
		return false;
	}

	const EGLint ctx_attrs[] = { EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE };
	srv->egl_ctx = eglCreateContext(srv->egl_dpy, srv->egl_cfg, EGL_NO_CONTEXT, ctx_attrs);
	return srv->egl_ctx != EGL_NO_CONTEXT;
}

EXPORT bool wls_drm_init(struct wls_server *srv) {
	drmDevicePtr devs[16];
	int num_devs = drmGetDevices2(0, devs, 16);

	for (int i = 0; i < num_devs; i++) {
		if (!(devs[i]->available_nodes & (1 << DRM_NODE_PRIMARY))) continue;

		int fd = -1;
		int dev_id = libseat_open_device(srv->seat, devs[i]->nodes[DRM_NODE_PRIMARY], &fd);
		if (dev_id < 0) continue;

		drmModeRes *res = drmModeGetResources(fd);
		if (res && res->count_crtcs > 0 && res->count_connectors > 0) {
			drmModeFreeResources(res);
			srv->drm_fd = fd;
			srv->drm_dev_id = dev_id;
			break;
		}

		if (res) drmModeFreeResources(res);
		libseat_close_device(srv->seat, dev_id);
		close(fd);
	}
	drmFreeDevices(devs, num_devs);

	if (srv->drm_fd < 0 || !init_egl_gbm(srv)) return false;

	drmModeRes *res = drmModeGetResources(srv->drm_fd);
	if (!res) return false;

	int32_t next_x = 0;
	for (int i = 0; i < res->count_connectors; i++) {
		drmModeConnector *conn = drmModeGetConnector(srv->drm_fd, res->connectors[i]);
		if (!conn) continue;

		if (conn->connection != DRM_MODE_CONNECTED || conn->count_modes == 0) {
			drmModeFreeConnector(conn);
			continue;
		}

		uint32_t crtc = find_connector_crtc(srv->drm_fd, res, conn);
		if (!crtc) {
			drmModeFreeConnector(conn);
			continue;
		}

		struct wls_output *out = calloc(1, sizeof(*out));
		out->srv = srv;
		out->connector_id = conn->connector_id;
		out->crtc_id = crtc;
		out->saved_crtc = drmModeGetCrtc(srv->drm_fd, crtc);
		out->scale = 1;
		out->mode = conn->modes[0];

		for (int m = 0; m < conn->count_modes; m++) {
			if (conn->modes[m].type & DRM_MODE_TYPE_PREFERRED) {
				out->mode = conn->modes[m];
				break;
			}
		}

		out->width = out->mode.hdisplay;
		out->height = out->mode.vdisplay;
		out->refresh_mhz = out->mode.vrefresh * 1000;
		out->x = next_x;
		next_x += out->width;
		snprintf(out->name, sizeof(out->name), "DRM-%u", conn->connector_id);

		out->gbm_surf = gbm_surface_create(srv->gbm, out->width, out->height,
						   GBM_FORMAT_XRGB8888,
						   GBM_BO_USE_SCANOUT | GBM_BO_USE_RENDERING);
		out->egl_surf = out->gbm_surf
			? eglCreateWindowSurface(srv->egl_dpy, srv->egl_cfg,
						 (EGLNativeWindowType)out->gbm_surf, NULL)
			: EGL_NO_SURFACE;

		if (out->egl_surf == EGL_NO_SURFACE) {
			if (out->gbm_surf) gbm_surface_destroy(out->gbm_surf);
			drmModeFreeConnector(conn);
			free(out);
			continue;
		}

		eglSurfaceAttrib(srv->egl_dpy, out->egl_surf, EGL_SWAP_BEHAVIOR, EGL_BUFFER_DESTROYED);
		out->global = wl_global_create(srv->display, &wl_output_interface, 4, out, bind_wl_output);
		wl_list_insert(&srv->outputs, &out->link);

		if (srv->cb.output_add) {
			srv->cb.output_add(srv, out);
		}
		drmModeFreeConnector(conn);
	}
	drmModeFreeResources(res);

	if (wl_list_empty(&srv->outputs)) return false;

	srv->drm_event = wl_event_loop_add_fd(srv->loop, srv->drm_fd, WL_EVENT_READABLE,
					      on_drm_readable, srv);
	return true;
}

EXPORT void wls_drm_resume(struct wls_server *srv) {
	struct wls_output *out;
	wl_list_for_each(out, &srv->outputs, link) {
		out->pageflip_pending = false;
		if (out->next_bo) {
			gbm_surface_release_buffer(out->gbm_surf, out->next_bo);
			out->next_bo = NULL;
		}
		if (out->current_bo) {
			gbm_surface_release_buffer(out->gbm_surf, out->current_bo);
			out->current_bo = NULL;
		}
		wls_output_damage(out);
	}
}

EXPORT void wls_drm_finish(struct wls_server *srv) {
	struct wls_output *out, *tmp;
	wl_list_for_each_safe(out, tmp, &srv->outputs, link) {
		wl_list_remove(&out->link);
		if (out->idle_source) {
			wl_event_source_remove(out->idle_source);
		}
		/* Restore original CRTC state before tearing down GBM/EGL */
		if (out->saved_crtc) {
			drmModeSetCrtc(srv->drm_fd, out->saved_crtc->crtc_id,
				       out->saved_crtc->buffer_id, out->saved_crtc->x,
				       out->saved_crtc->y, &out->connector_id, 1,
				       &out->saved_crtc->mode);
			drmModeFreeCrtc(out->saved_crtc);
		}
		if (out->global) wl_global_destroy(out->global);
		if (out->egl_surf != EGL_NO_SURFACE) eglDestroySurface(srv->egl_dpy, out->egl_surf);
		if (out->gbm_surf) gbm_surface_destroy(out->gbm_surf);
		free(out);
	}

	if (srv->drm_event) wl_event_source_remove(srv->drm_event);
	if (srv->egl_ctx != EGL_NO_CONTEXT) eglDestroyContext(srv->egl_dpy, srv->egl_ctx);
	if (srv->egl_dpy != EGL_NO_DISPLAY) eglTerminate(srv->egl_dpy);
	if (srv->gbm) gbm_device_destroy(srv->gbm);
	if (srv->drm_fd >= 0) {
		libseat_close_device(srv->seat, srv->drm_dev_id);
		close(srv->drm_fd);
	}
}


#endif
