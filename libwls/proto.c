#define _POSIX_C_SOURCE 200809L

#ifndef WLS_BACKEND_FBDEV
#include <GLES2/gl2.h>
#endif
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <wayland-server-protocol.h>

#include "ext-session-lock-v1-protocol.h"
#include "viewporter-protocol.h"
#include "wlr-screencopy-unstable-v1-protocol.h"
#include "util.h"
#include "xdg-output-unstable-v1-protocol.h"

static struct wl_list screencopy_frames = { &screencopy_frames, &screencopy_frames };

struct screencopy_frame {
	struct wl_list link;
	struct wl_resource *res;
	struct wl_resource *buf;
	struct wls_output *out;
	bool with_damage;
	bool copied;
};

static void destroy_screencopy_frame(struct wl_resource *res) {
	struct screencopy_frame *frame = wl_resource_get_user_data(res);
	if (!frame) {
		return;
	}

	wl_list_remove(&frame->link);
	free(frame);
}

static void frame_handle_copy(struct wl_client *client, struct wl_resource *res,
			      struct wl_resource *buf_res) {
	(void)client;
	struct screencopy_frame *frame = wl_resource_get_user_data(res);
	if (frame) {
		frame->buf = buf_res;
		wls_output_damage(frame->out);
	}
}

static void frame_handle_copy_damage(struct wl_client *client, struct wl_resource *res,
				     struct wl_resource *buf_res) {
	struct screencopy_frame *frame = wl_resource_get_user_data(res);
	if (frame) {
		frame->with_damage = true;
	}
	frame_handle_copy(client, res, buf_res);
}

static const struct zwlr_screencopy_frame_v1_interface screencopy_frame_impl = {
	.copy = frame_handle_copy,
	.destroy = wls_destroy_resource,
	.copy_with_damage = frame_handle_copy_damage,
};

EXPORT void wls_screencopy_capture_output(struct wls_output *out) {
	if (!out) {
		return;
	}

	struct screencopy_frame *frame, *tmp;
	wl_list_for_each_safe(frame, tmp, &screencopy_frames, link) {
		if (frame->out != out || !frame->buf || frame->copied) {
			continue;
		}

		struct wl_shm_buffer *shm = wl_shm_buffer_get(frame->buf);
		if (!shm) {
			zwlr_screencopy_frame_v1_send_failed(frame->res);
			frame->copied = true;
			continue;
		}

		int32_t width = wl_shm_buffer_get_width(shm);
		int32_t height = wl_shm_buffer_get_height(shm);

		wl_shm_buffer_begin_access(shm);
		uint8_t *pixels = wl_shm_buffer_get_data(shm);
#ifdef WLS_BACKEND_FBDEV
		const uint8_t *src = (const uint8_t *)pixman_image_get_data(out->back_img);
		size_t src_stride = (size_t)pixman_image_get_stride(out->back_img);
		size_t dst_stride = (size_t)wl_shm_buffer_get_stride(shm);
		int32_t copy_w = width < out->width ? width : out->width;
		int32_t copy_h = height < out->height ? height : out->height;

		if (copy_w < width || copy_h < height)
			memset(pixels, 0, dst_stride * (size_t)height);
		for (int32_t y = 0; y < copy_h; y++)
			memcpy(pixels + (size_t)y * dst_stride,
			       src + (size_t)y * src_stride,
			       (size_t)copy_w * 4);
		uint32_t sc_flags = 0;
#else
		glReadPixels(0, 0, width, height, GL_RGBA, GL_UNSIGNED_BYTE, pixels);

		/* GL_RGBA reads R,G,B,A in byte order; swap R and B for XRGB8888 */
		for (int i = 0; i < width * height; i++) {
			uint8_t red = pixels[i * 4];
			pixels[i * 4] = pixels[i * 4 + 2];
			pixels[i * 4 + 2] = red;
		}
		uint32_t sc_flags = ZWLR_SCREENCOPY_FRAME_V1_FLAGS_Y_INVERT;
#endif
		wl_shm_buffer_end_access(shm);
		if (frame->with_damage) {
			zwlr_screencopy_frame_v1_send_damage(frame->res, 0, 0,
							     (uint32_t)width, (uint32_t)height);
		}

		struct timespec ts;
		clock_gettime(CLOCK_MONOTONIC, &ts);
		uint64_t tv_sec = (uint64_t)ts.tv_sec;

		/* opengl readback origin is flipping inverted for some reason, so mark frame y inverted */
		zwlr_screencopy_frame_v1_send_flags(frame->res,
						    sc_flags);
		zwlr_screencopy_frame_v1_send_ready(frame->res,
						    (uint32_t)(tv_sec >> 32),
						    (uint32_t)tv_sec,
						    (uint32_t)ts.tv_nsec);
		frame->copied = true;
	}
}

static void screencopy_capture_output(struct wl_client *client, struct wl_resource *res,
				      uint32_t id, int32_t overlay_cursor,
				      struct wl_resource *out_res) {
	(void)overlay_cursor;
	struct wls_output *out = wl_resource_get_user_data(out_res);

	struct screencopy_frame *frame = calloc(1, sizeof(*frame));
	if (!frame) {
		wl_client_post_no_memory(client);
		return;
	}

	frame->out = out;
	frame->res = wl_resource_create(client, &zwlr_screencopy_frame_v1_interface,
					wl_resource_get_version(res), id);
	if (!frame->res) {
		free(frame);
		wl_client_post_no_memory(client);
		return;
	}

	wl_resource_set_implementation(frame->res, &screencopy_frame_impl,
				       frame, destroy_screencopy_frame);
	wl_list_insert(&screencopy_frames, &frame->link);

	uint32_t stride = (uint32_t)(out->width * 4);
	zwlr_screencopy_frame_v1_send_buffer(frame->res, WL_SHM_FORMAT_XRGB8888,
					     (uint32_t)out->width, (uint32_t)out->height, stride);

	if (wl_resource_get_version(frame->res) >= ZWLR_SCREENCOPY_FRAME_V1_BUFFER_DONE_SINCE_VERSION) {
		zwlr_screencopy_frame_v1_send_buffer_done(frame->res);
	}
}

static void screencopy_capture_region(struct wl_client *client, struct wl_resource *res,
				      uint32_t id, int32_t overlay_cursor,
				      struct wl_resource *out_res, int32_t x, int32_t y,
				      int32_t width, int32_t height) {
	(void)x;
	(void)y;
	(void)width;
	(void)height;
	screencopy_capture_output(client, res, id, overlay_cursor, out_res);
}

static const struct zwlr_screencopy_manager_v1_interface screencopy_mgr_impl = {
	.capture_output = screencopy_capture_output,
	.capture_output_region = screencopy_capture_region,
	.destroy = wls_destroy_resource,
};

static void bind_screencopy_mgr(struct wl_client *client, void *data, uint32_t ver, uint32_t id) {
	struct wl_resource *res = wl_resource_create(client, &zwlr_screencopy_manager_v1_interface, ver, id);
	if (res) {
		wl_resource_set_implementation(res, &screencopy_mgr_impl, data, NULL);
	}
}

static void viewport_set_source(struct wl_client *client, struct wl_resource *res,
				wl_fixed_t x, wl_fixed_t y, wl_fixed_t width, wl_fixed_t height) {
	(void)client;
	(void)res;
	(void)x;
	(void)y;
	(void)width;
	(void)height;
}

static void viewport_set_destination(struct wl_client *client, struct wl_resource *res,
				     int32_t width, int32_t height) {
	(void)client;
	(void)res;
	(void)width;
	(void)height;
}

static const struct wp_viewport_interface viewport_impl = {
	.destroy = wls_destroy_resource,
	.set_source = viewport_set_source,
	.set_destination = viewport_set_destination,
};

static void viewporter_get_viewport(struct wl_client *client, struct wl_resource *res,
				    uint32_t id, struct wl_resource *surf_res) {
	(void)res;
	(void)surf_res;
	struct wl_resource *vp_res = wl_resource_create(client, &wp_viewport_interface, 1, id);
	if (vp_res) {
		wl_resource_set_implementation(vp_res, &viewport_impl, NULL, NULL);
	}
}

static const struct wp_viewporter_interface viewporter_impl = {
	.destroy = wls_destroy_resource,
	.get_viewport = viewporter_get_viewport,
};

static void bind_viewporter(struct wl_client *client, void *data, uint32_t ver, uint32_t id) {
	struct wl_resource *res = wl_resource_create(client, &wp_viewporter_interface, ver, id);
	if (res) {
		wl_resource_set_implementation(res, &viewporter_impl, data, NULL);
	}
}

static const struct zxdg_output_v1_interface xdg_output_impl = {
	.destroy = wls_destroy_resource,
};

static void xdg_output_mgr_get_output(struct wl_client *client, struct wl_resource *res,
				      uint32_t id, struct wl_resource *out_res) {
	struct wls_output *out = wl_resource_get_user_data(out_res);
	uint32_t version = wl_resource_get_version(res);

	struct wl_resource *xdg_out = wl_resource_create(client, &zxdg_output_v1_interface, version, id);
	if (!xdg_out) {
		return;
	}

	wl_resource_set_implementation(xdg_out, &xdg_output_impl, out, NULL);
	zxdg_output_v1_send_logical_position(xdg_out, out->x, out->y);
	zxdg_output_v1_send_logical_size(xdg_out, out->width, out->height);

	if (version >= ZXDG_OUTPUT_V1_NAME_SINCE_VERSION) {
		zxdg_output_v1_send_name(xdg_out, out->name);
	}
	if (version >= ZXDG_OUTPUT_V1_DESCRIPTION_SINCE_VERSION) {
		zxdg_output_v1_send_description(xdg_out, out->name);
	}

	/* v3 deprecates xdg_output.done in favor of wl_output.done */
	if (version < 3) {
		zxdg_output_v1_send_done(xdg_out);
	} else {
		wl_output_send_done(out_res);
	}
}

static const struct zxdg_output_manager_v1_interface xdg_output_mgr_impl = {
	.destroy = wls_destroy_resource,
	.get_xdg_output = xdg_output_mgr_get_output,
};

static void bind_xdg_output_mgr(struct wl_client *client, void *data, uint32_t ver, uint32_t id) {
	struct wl_resource *res = wl_resource_create(client, &zxdg_output_manager_v1_interface, ver, id);
	if (res) {
		wl_resource_set_implementation(res, &xdg_output_mgr_impl, data, NULL);
	}
}

static void lock_surf_ack_configure(struct wl_client *client, struct wl_resource *res,
				    uint32_t serial) {
	(void)client;
	(void)res;
	(void)serial;
}

static const struct ext_session_lock_surface_v1_interface lock_surface_impl = {
	.destroy = wls_destroy_resource,
	.ack_configure = lock_surf_ack_configure,
};

static void session_lock_get_surface(struct wl_client *client, struct wl_resource *res,
				     uint32_t id, struct wl_resource *surf_res,
				     struct wl_resource *out_res) {
	struct wls_session_lock *lock = wl_resource_get_user_data(res);
	struct wls_output *out = wl_resource_get_user_data(out_res);

	struct wl_resource *ls_res = wl_resource_create(client, &ext_session_lock_surface_v1_interface, 1, id);
	if (!ls_res) {
		return;
	}

	wl_resource_set_implementation(ls_res, &lock_surface_impl, lock, NULL);
	lock->lock_surface = wl_resource_get_user_data(surf_res);

	uint32_t serial = wl_display_next_serial(out->srv->display);
	ext_session_lock_surface_v1_send_configure(ls_res, serial,
						   (uint32_t)out->width, (uint32_t)out->height);
}

static void session_lock_unlock(struct wl_client *client, struct wl_resource *res) {
	(void)client;
	struct wls_session_lock *lock = wl_resource_get_user_data(res);
	if (lock) {
		lock->locked = false;
		lock->lock_surface = NULL;
	}
	wl_resource_destroy(res);
}

static const struct ext_session_lock_v1_interface session_lock_impl = {
	.destroy = wls_destroy_resource,
	.get_lock_surface = session_lock_get_surface,
	.unlock_and_destroy = session_lock_unlock,
};

static void lock_mgr_lock(struct wl_client *client, struct wl_resource *res, uint32_t id) {
	struct wls_session_lock *lock = wl_resource_get_user_data(res);
	struct wl_resource *lock_res = wl_resource_create(client, &ext_session_lock_v1_interface, 1, id);
	if (!lock_res) {
		return;
	}

	wl_resource_set_implementation(lock_res, &session_lock_impl, lock, NULL);
	lock->locked = true;
	ext_session_lock_v1_send_locked(lock_res);
}

static const struct ext_session_lock_manager_v1_interface session_lock_mgr_impl = {
	.destroy = wls_destroy_resource,
	.lock = lock_mgr_lock,
};

static void bind_session_lock_mgr(struct wl_client *client, void *data, uint32_t ver, uint32_t id) {
	struct wl_resource *res = wl_resource_create(client, &ext_session_lock_manager_v1_interface, ver, id);
	if (res) {
		wl_resource_set_implementation(res, &session_lock_mgr_impl, data, NULL);
	}
}

EXPORT bool wls_proto_init(struct wls_server *srv, struct wls_session_lock *lock) {
	memset(lock, 0, sizeof(*lock));

	struct wl_global *sc_glob = wl_global_create(srv->display,
						     &zwlr_screencopy_manager_v1_interface,
						     3, srv, bind_screencopy_mgr);
	struct wl_global *lock_glob = wl_global_create(srv->display,
						       &ext_session_lock_manager_v1_interface,
						       1, lock, bind_session_lock_mgr);
	struct wl_global *vp_glob = wl_global_create(srv->display,
						     &wp_viewporter_interface,
						     1, srv, bind_viewporter);
	struct wl_global *xo_glob = wl_global_create(srv->display,
						     &zxdg_output_manager_v1_interface,
						     3, srv, bind_xdg_output_mgr);

	return sc_glob != NULL && lock_glob != NULL && vp_glob != NULL && xo_glob != NULL;
}

