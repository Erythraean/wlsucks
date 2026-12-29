/* wlsucks: libwls/surface.c */

#include <stdbool.h>
#include <stdlib.h>
#include <wayland-server-protocol.h>

#include "util.h"

static void stub_noop_res(struct wl_client *client, struct wl_resource *res,
			  struct wl_resource *arg_res) {
	(void)client;
	(void)res;
	(void)arg_res;
}

static void stub_noop_int(struct wl_client *client, struct wl_resource *res, int32_t val) {
	(void)client;
	(void)res;
	(void)val;
}

static void stub_noop(struct wl_client *client, struct wl_resource *res) {
	(void)client;
	(void)res;
}

static void surface_state_init(struct wls_surface_state *st) {
	pixman_region32_init(&st->damage);
	pixman_region32_init(&st->input_region);
	wl_list_init(&st->frame_callbacks);
}

static void surface_state_fini(struct wls_surface_state *st) {
	pixman_region32_fini(&st->damage);
	pixman_region32_fini(&st->input_region);
	struct wl_resource *cb, *tmp;
	wl_resource_for_each_safe(cb, tmp, &st->frame_callbacks) {
		wl_resource_destroy(cb);
	}
}

EXPORT bool wls_surface_accepts_input(struct wls_surface *surf, double sx, double sy) {
	if (!surf || !surf->has_buffer) return false;
	if (sx < 0 || sy < 0 || sx >= surf->width || sy >= surf->height) return false;
	if (!surf->has_input_region) return true;
	return pixman_region32_contains_point(&surf->input_region, (int)sx, (int)sy, NULL);
}

EXPORT void wls_surface_send_frame_done(struct wls_surface *surf, uint32_t time_ms) {
	struct wl_resource *cb, *tmp;
	wl_resource_for_each_safe(cb, tmp, &surf->current.frame_callbacks) {
		wl_callback_send_done(cb, time_ms);
		wl_resource_destroy(cb);
	}

	/* Recursively notify attached subsurfaces after parent frame completion */
	struct wls_surface *sub;
	wl_list_for_each(sub, &surf->subsurfaces, sub_link) {
		wls_surface_send_frame_done(sub, time_ms);
	}
}

static void destroy_surface(struct wl_resource *res) {
	struct wls_surface *surf = wl_resource_get_user_data(res);
	if (!surf) return;

	if (surf->view) {
		surf->view->surface = NULL;
	}

	/* Clear any dangling seat references before freeing the surface */
	if (surf->srv && surf->srv->seat_obj) {
		struct wls_seat *seat = surf->srv->seat_obj;
		if (seat->cursor_surface == surf) seat->cursor_surface = NULL;
		if (seat->keyboard_focus == surf) seat->keyboard_focus = NULL;
		if (seat->pointer_focus == surf) seat->pointer_focus = NULL;
	}

	if (surf->parent) {
		wl_list_remove(&surf->sub_link);
	}

	struct wls_surface *sub, *tmp;
	wl_list_for_each_safe(sub, tmp, &surf->subsurfaces, sub_link) {
		wl_list_remove(&sub->sub_link);
		sub->parent = NULL;
	}

	wls_texture_destroy(&surf->tex);
	pixman_region32_fini(&surf->input_region);
	surface_state_fini(&surf->current);
	surface_state_fini(&surf->pending);
	free(surf);
}

static void surface_handle_attach(struct wl_client *client, struct wl_resource *res,
				  struct wl_resource *buf_res, int32_t dx, int32_t dy) {
	(void)client;
	struct wls_surface *surf = wl_resource_get_user_data(res);
	surf->pending.buffer = buf_res;
	surf->pending.dx = dx;
	surf->pending.dy = dy;
	surf->pending.buffer_attached = true;
}

static void surface_handle_damage(struct wl_client *client, struct wl_resource *res,
				  int32_t x, int32_t y, int32_t width, int32_t height) {
	(void)client;
	struct wls_surface *surf = wl_resource_get_user_data(res);
	pixman_region32_union_rect(&surf->pending.damage, &surf->pending.damage,
				   x, y, (uint32_t)width, (uint32_t)height);
}

static void surface_handle_frame(struct wl_client *client, struct wl_resource *res, uint32_t id) {
	struct wls_surface *surf = wl_resource_get_user_data(res);
	struct wl_resource *cb = wl_resource_create(client, &wl_callback_interface, 1, id);
	if (!cb) {
		wl_client_post_no_memory(client);
		return;
	}

	wl_resource_set_implementation(cb, NULL, NULL, wls_unlink_resource);
	wl_list_insert(surf->pending.frame_callbacks.prev, wl_resource_get_link(cb));
}

static void surface_handle_set_input_region(struct wl_client *client, struct wl_resource *res,
					    struct wl_resource *reg_res) {
	(void)client;
	struct wls_surface *surf = wl_resource_get_user_data(res);
	surf->pending.input_region_set = true;

	if (!reg_res) {
		surf->pending.has_input_region = false;
		pixman_region32_clear(&surf->pending.input_region);
	} else {
		pixman_region32_t *reg = wl_resource_get_user_data(reg_res);
		surf->pending.has_input_region = true;
		pixman_region32_copy(&surf->pending.input_region, reg);
	}
}

static void surface_handle_commit(struct wl_client *client, struct wl_resource *res) {
	(void)client;
	struct wls_surface *surf = wl_resource_get_user_data(res);

	wl_list_insert_list(&surf->current.frame_callbacks, &surf->pending.frame_callbacks);
	wl_list_init(&surf->pending.frame_callbacks);

	if (surf->pending.buffer_attached) {
		surf->pending.buffer_attached = false;
		if (!surf->pending.buffer) {
			surf->has_buffer = false;
			surf->width = 0;
			surf->height = 0;
		} else {
			struct wl_shm_buffer *shm = wl_shm_buffer_get(surf->pending.buffer);
			struct wls_dmabuf *db = shm ? NULL : wls_dmabuf_get(surf->pending.buffer);

			if ((shm && wls_texture_from_shm(&surf->tex, shm)) ||
			    (db && wls_texture_from_dmabuf(&surf->tex, surf->srv, db))) {
				surf->has_buffer = true;
				surf->width = surf->tex.width;
				surf->height = surf->tex.height;
			}
			/* Texture upload copies SHM or imports DMA-BUF, so release immediately */
			wl_buffer_send_release(surf->pending.buffer);
		}
		surf->pending.buffer = NULL;
	}

	if (surf->pending.input_region_set) {
		surf->pending.input_region_set = false;
		surf->has_input_region = surf->pending.has_input_region;
		if (surf->has_input_region) {
			pixman_region32_copy(&surf->input_region, &surf->pending.input_region);
		} else {
			pixman_region32_clear(&surf->input_region);
		}
	}

	pixman_region32_copy(&surf->current.damage, &surf->pending.damage);
	pixman_region32_clear(&surf->pending.damage);

	struct wls_output *out;
	wl_list_for_each(out, &surf->srv->outputs, link) {
		wls_output_damage(out);
	}

	if (surf->commit_notify) {
		surf->commit_notify(surf);
	}
}

static void surface_handle_offset(struct wl_client *client, struct wl_resource *res,
				  int32_t dx, int32_t dy) {
	(void)client;
	struct wls_surface *surf = wl_resource_get_user_data(res);
	surf->pending.dx = dx;
	surf->pending.dy = dy;
}

static const struct wl_surface_interface surface_impl = {
	.destroy = wls_destroy_resource,
	.attach = surface_handle_attach,
	.damage = surface_handle_damage,
	.frame = surface_handle_frame,
	.set_opaque_region = stub_noop_res,
	.set_input_region = surface_handle_set_input_region,
	.commit = surface_handle_commit,
	.set_buffer_transform = stub_noop_int,
	.set_buffer_scale = stub_noop_int,
	.damage_buffer = surface_handle_damage,
	.offset = surface_handle_offset,
};

static void destroy_region(struct wl_resource *res) {
	pixman_region32_t *reg = wl_resource_get_user_data(res);
	if (reg) {
		pixman_region32_fini(reg);
		free(reg);
	}
}

static void region_handle_add(struct wl_client *client, struct wl_resource *res,
			      int32_t x, int32_t y, int32_t w, int32_t h) {
	(void)client;
	pixman_region32_t *reg = wl_resource_get_user_data(res);
	pixman_region32_union_rect(reg, reg, x, y, (uint32_t)w, (uint32_t)h);
}

static void region_handle_sub(struct wl_client *client, struct wl_resource *res,
			      int32_t x, int32_t y, int32_t w, int32_t h) {
	(void)client;
	pixman_region32_t *reg = wl_resource_get_user_data(res);
	pixman_region32_t sub;
	pixman_region32_init_rect(&sub, x, y, (uint32_t)w, (uint32_t)h);
	pixman_region32_subtract(reg, reg, &sub);
	pixman_region32_fini(&sub);
}

static const struct wl_region_interface region_impl = {
	.destroy = wls_destroy_resource,
	.add = region_handle_add,
	.subtract = region_handle_sub,
};

static void compositor_create_surface(struct wl_client *client, struct wl_resource *res,
				      uint32_t id) {
	struct wls_surface *surf = calloc(1, sizeof(*surf));
	if (!surf) {
		wl_client_post_no_memory(client);
		return;
	}

	surf->srv = wl_resource_get_user_data(res);
	wl_list_init(&surf->subsurfaces);
	pixman_region32_init(&surf->input_region);
	surface_state_init(&surf->current);
	surface_state_init(&surf->pending);

	uint32_t version = wl_resource_get_version(res);
	surf->resource = wl_resource_create(client, &wl_surface_interface, version, id);
	if (!surf->resource) {
		free(surf);
		wl_client_post_no_memory(client);
		return;
	}

	wl_resource_set_implementation(surf->resource, &surface_impl, surf, destroy_surface);
}

static void compositor_create_region(struct wl_client *client, struct wl_resource *res,
				     uint32_t id) {
	pixman_region32_t *reg = malloc(sizeof(*reg));
	if (!reg) {
		wl_client_post_no_memory(client);
		return;
	}
	pixman_region32_init(reg);

	struct wl_resource *reg_res = wl_resource_create(client, &wl_region_interface,
							 wl_resource_get_version(res), id);
	if (!reg_res) {
		pixman_region32_fini(reg);
		free(reg);
		wl_client_post_no_memory(client);
		return;
	}
	wl_resource_set_implementation(reg_res, &region_impl, reg, destroy_region);
}

static const struct wl_compositor_interface compositor_impl = {
	.create_surface = compositor_create_surface,
	.create_region = compositor_create_region,
};

static void bind_compositor(struct wl_client *client, void *data, uint32_t ver, uint32_t id) {
	struct wl_resource *res = wl_resource_create(client, &wl_compositor_interface, ver, id);
	if (!res) {
		wl_client_post_no_memory(client);
		return;
	}
	wl_resource_set_implementation(res, &compositor_impl, data, NULL);
}

static void subsurface_handle_destroy(struct wl_client *client, struct wl_resource *res) {
	(void)client;
	struct wls_surface *surf = wl_resource_get_user_data(res);
	if (surf && surf->parent) {
		wl_list_remove(&surf->sub_link);
		surf->parent = NULL;
	}
	wl_resource_destroy(res);
}

static void subsurface_handle_position(struct wl_client *client, struct wl_resource *res,
				       int32_t x, int32_t y) {
	(void)client;
	struct wls_surface *surf = wl_resource_get_user_data(res);
	if (surf) {
		surf->sub_x = x;
		surf->sub_y = y;
	}
}

static void subsurface_place_above(struct wl_client *client, struct wl_resource *res,
				   struct wl_resource *sibling_res) {
	(void)client;
	struct wls_surface *surf = wl_resource_get_user_data(res);
	struct wls_surface *sib = wl_resource_get_user_data(sibling_res);

	if (surf && sib && surf->parent == sib->parent) {
		wl_list_remove(&surf->sub_link);
		wl_list_insert(&sib->sub_link, &surf->sub_link);
	}
}

static void subsurface_place_below(struct wl_client *client, struct wl_resource *res,
				   struct wl_resource *sibling_res) {
	(void)client;
	struct wls_surface *surf = wl_resource_get_user_data(res);
	struct wls_surface *sib = wl_resource_get_user_data(sibling_res);

	if (surf && sib && surf->parent == sib->parent) {
		wl_list_remove(&surf->sub_link);
		wl_list_insert(sib->sub_link.prev, &surf->sub_link);
	}
}

static const struct wl_subsurface_interface subsurface_impl = {
	.destroy = subsurface_handle_destroy,
	.set_position = subsurface_handle_position,
	.place_above = subsurface_place_above,
	.place_below = subsurface_place_below,
	.set_sync = stub_noop,
	.set_desync = stub_noop,
};

static void subcompositor_get_subsurface(struct wl_client *client, struct wl_resource *res,
					 uint32_t id, struct wl_resource *surf_res,
					 struct wl_resource *parent_res) {
	(void)res;
	struct wls_surface *surf = wl_resource_get_user_data(surf_res);
	struct wls_surface *parent = wl_resource_get_user_data(parent_res);

	struct wl_resource *sub_res = wl_resource_create(client, &wl_subsurface_interface, 1, id);
	if (!sub_res) {
		wl_client_post_no_memory(client);
		return;
	}

	surf->parent = parent;
	wl_list_insert(parent->subsurfaces.prev, &surf->sub_link);
	wl_resource_set_implementation(sub_res, &subsurface_impl, surf, NULL);
}

static const struct wl_subcompositor_interface subcompositor_impl = {
	.destroy = wls_destroy_resource,
	.get_subsurface = subcompositor_get_subsurface,
};

static void bind_subcompositor(struct wl_client *client, void *data, uint32_t ver, uint32_t id) {
	struct wl_resource *res = wl_resource_create(client, &wl_subcompositor_interface, ver, id);
	if (!res) {
		wl_client_post_no_memory(client);
		return;
	}
	wl_resource_set_implementation(res, &subcompositor_impl, data, NULL);
}

EXPORT bool wls_compositor_init(struct wls_server *srv) {
	struct wl_global *comp_glob = wl_global_create(srv->display, &wl_compositor_interface,
						       5, srv, bind_compositor);
	struct wl_global *sub_glob = wl_global_create(srv->display, &wl_subcompositor_interface,
						      1, srv, bind_subcompositor);
	return comp_glob != NULL && sub_glob != NULL;
}

