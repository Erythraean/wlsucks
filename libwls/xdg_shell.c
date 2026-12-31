#define _POSIX_C_SOURCE 200809L

#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include <wayland-server-protocol.h>

#include "util.h"
#include "xdg-decoration-unstable-v1-protocol.h"
#include "xdg-shell-protocol.h"
#include "wlr-layer-shell-unstable-v1-protocol.h"

static void stub_noop(struct wl_client *client, struct wl_resource *res) {
	(void)client;
	(void)res;
}

static void stub_noop_2i(struct wl_client *client, struct wl_resource *res,
			 int32_t arg_a, int32_t arg_b) {
	(void)client;
	(void)res;
	(void)arg_a;
	(void)arg_b;
}

static void stub_noop_u(struct wl_client *client, struct wl_resource *res, uint32_t val) {
	(void)client;
	(void)res;
	(void)val;
}

static void xdg_surface_commit(struct wls_surface *surf) {
	struct wls_view *view = surf->view;
	if (!view) {
		return;
	}

	/* popups render via their parents subsurface tree and must not map as wm clients */
	if (!view->xdg_toplevel) {
		if (surf->has_buffer && !view->mapped) {
			view->mapped = true;
			view->width = surf->width;
			view->height = surf->height;
		} else if (!surf->has_buffer && view->mapped) {
			view->mapped = false;
		}
		return;
	}

	if (surf->has_buffer && !view->mapped) {
		view->mapped = true;
		view->width = surf->width;
		view->height = surf->height;
		wl_list_insert(&view->srv->views, &view->link);

		if (view->srv->cb.view_map) {
			view->srv->cb.view_map(view->srv, view);
		}
	} else if (!surf->has_buffer && view->mapped) {
		/* committing a null buffer unmaps the xdg toplevel view */
		view->mapped = false;
		wl_list_remove(&view->link);

		if (view->srv->cb.view_unmap) {
			view->srv->cb.view_unmap(view->srv, view);
		}
	} else if (view->mapped && (view->width <= 0 || view->height <= 0)) {
		view->width = surf->width;
		view->height = surf->height;
	}
}

EXPORT void wls_view_configure(struct wls_view *view, int32_t width, int32_t height,
			       bool activated) {
	if (!view) {
		return;
	}

	uint32_t serial = wl_display_next_serial(view->srv->display);
	view->pending_serial = serial;

	if (view->type == WLS_VIEW_XDG && view->xdg_toplevel && view->xdg_surface) {
		struct wl_array states;
		wl_array_init(&states);

		if (activated) {
			uint32_t *entry = wl_array_add(&states, sizeof(uint32_t));
			if (entry) {
				*entry = XDG_TOPLEVEL_STATE_ACTIVATED;
			}
		}
		if (view->fullscreen) {
			uint32_t *entry = wl_array_add(&states, sizeof(uint32_t));
			if (entry) {
				*entry = XDG_TOPLEVEL_STATE_FULLSCREEN;
			}
		}

		xdg_toplevel_send_configure(view->xdg_toplevel, width, height, &states);
		wl_array_release(&states);
		xdg_surface_send_configure(view->xdg_surface, serial);
	} else if (view->type == WLS_VIEW_LAYER && view->layer_surface) {
		zwlr_layer_surface_v1_send_configure(view->layer_surface, serial,
						     (uint32_t)width, (uint32_t)height);
	}
}

EXPORT void wls_view_close(struct wls_view *view) {
	if (!view) {
		return;
	}

	if (view->type == WLS_VIEW_XDG && view->xdg_toplevel) {
		xdg_toplevel_send_close(view->xdg_toplevel);
	} else if (view->type == WLS_VIEW_LAYER && view->layer_surface) {
		zwlr_layer_surface_v1_send_closed(view->layer_surface);
	}
}

static void destroy_xdg_toplevel(struct wl_resource *res) {
	struct wls_view *view = wl_resource_get_user_data(res);
	if (!view) {
		return;
	}
	view->xdg_toplevel = NULL;

	if (view->mapped) {
		view->mapped = false;
		wl_list_remove(&view->link);
		if (view->srv->cb.view_unmap) {
			view->srv->cb.view_unmap(view->srv, view);
		}
	}

	if (view->srv->cb.view_destroy) {
		view->srv->cb.view_destroy(view->srv, view);
	}
}

static void destroy_xdg_popup(struct wl_resource *res) {
	struct wls_view *view = wl_resource_get_user_data(res);
	if (!view) {
		return;
	}

	if (view->surface && view->surface->parent) {
		wl_list_remove(&view->surface->sub_link);
		view->surface->parent = NULL;
	}
}

static void destroy_xdg_surface(struct wl_resource *res) {
	struct wls_view *view = wl_resource_get_user_data(res);
	if (!view) {
		return;
	}

	if (view->mapped && view->xdg_toplevel) {
		view->mapped = false;
		wl_list_remove(&view->link);
		if (view->srv->cb.view_unmap) {
			view->srv->cb.view_unmap(view->srv, view);
		}
	}

	if (view->surface) {
		if (view->surface->parent) {
			wl_list_remove(&view->surface->sub_link);
			view->surface->parent = NULL;
		}
		view->surface->view = NULL;
		view->surface->commit_notify = NULL;
	}

	free(view->title);
	free(view->app_id);
	free(view);
}

static void toplevel_handle_set_parent(struct wl_client *client, struct wl_resource *res,
				       struct wl_resource *parent_res) {
	(void)client;
	(void)res;
	(void)parent_res;
}

static void toplevel_handle_set_title(struct wl_client *client, struct wl_resource *res,
				      const char *title) {
	(void)client;
	struct wls_view *view = wl_resource_get_user_data(res);
	if (!view) {
		return;
	}
	free(view->title);
	view->title = title ? strdup(title) : NULL;
}

static void toplevel_handle_set_app_id(struct wl_client *client, struct wl_resource *res,
				       const char *app_id) {
	(void)client;
	struct wls_view *view = wl_resource_get_user_data(res);
	if (!view) {
		return;
	}
	free(view->app_id);
	view->app_id = app_id ? strdup(app_id) : NULL;
}

static void toplevel_handle_show_menu(struct wl_client *client, struct wl_resource *res,
				      struct wl_resource *seat_res, uint32_t serial,
				      int32_t x, int32_t y) {
	(void)client;
	(void)res;
	(void)seat_res;
	(void)serial;
	(void)x;
	(void)y;
}

static void toplevel_handle_move(struct wl_client *client, struct wl_resource *res,
				 struct wl_resource *seat_res, uint32_t serial) {
	(void)client;
	(void)seat_res;
	struct wls_view *view = wl_resource_get_user_data(res);
	if (view && view->srv->cb.view_request_move) {
		view->srv->cb.view_request_move(view->srv, view, serial);
	}
}

static void toplevel_handle_resize(struct wl_client *client, struct wl_resource *res,
				   struct wl_resource *seat_res, uint32_t serial,
				   uint32_t edges) {
	(void)client;
	(void)seat_res;
	struct wls_view *view = wl_resource_get_user_data(res);
	if (view && view->srv->cb.view_request_resize) {
		view->srv->cb.view_request_resize(view->srv, view, edges, serial);
	}
}

static void toplevel_handle_set_fullscreen(struct wl_client *client, struct wl_resource *res,
					   struct wl_resource *output_res) {
	(void)client;
	struct wls_view *view = wl_resource_get_user_data(res);
	if (!view) {
		return;
	}
	if (output_res) {
		view->output = wl_resource_get_user_data(output_res);
	}
	view->fullscreen = true;
	if (view->srv->cb.view_request_fullscreen) {
		view->srv->cb.view_request_fullscreen(view->srv, view, true);
	}
}

static void toplevel_handle_unset_fullscreen(struct wl_client *client, struct wl_resource *res) {
	(void)client;
	struct wls_view *view = wl_resource_get_user_data(res);
	if (!view) {
		return;
	}
	view->fullscreen = false;
	if (view->srv->cb.view_request_fullscreen) {
		view->srv->cb.view_request_fullscreen(view->srv, view, false);
	}
}

static const struct xdg_toplevel_interface toplevel_impl = {
	.destroy = wls_destroy_resource,
	.set_parent = toplevel_handle_set_parent,
	.set_title = toplevel_handle_set_title,
	.set_app_id = toplevel_handle_set_app_id,
	.show_window_menu = toplevel_handle_show_menu,
	.move = toplevel_handle_move,
	.resize = toplevel_handle_resize,
	.set_max_size = stub_noop_2i,
	.set_min_size = stub_noop_2i,
	.set_maximized = stub_noop,
	.unset_maximized = stub_noop,
	.set_fullscreen = toplevel_handle_set_fullscreen,
	.unset_fullscreen = toplevel_handle_unset_fullscreen,
	.set_minimized = stub_noop,
};

struct wls_positioner {
	int32_t w, h, ax, ay, aw, ah, ox, oy;
	uint32_t anchor, gravity;
};

static void configure_popup(struct wls_view *view, struct wls_view *parent,
			    struct wl_resource *pop, struct wl_resource *pos_res) {
	struct wls_positioner *p = pos_res ? wl_resource_get_user_data(pos_res) : NULL;
	int32_t w = (p && p->w > 0) ? p->w : 200;
	int32_t h = (p && p->h > 0) ? p->h : 200;
	int32_t x = p ? p->ax + p->ox : 0;
	int32_t y = p ? p->ay + p->oy : 0;

	if (p) {
		if (p->anchor & XDG_POSITIONER_ANCHOR_RIGHT) {
			x += p->aw;
		} else if (!(p->anchor & XDG_POSITIONER_ANCHOR_LEFT)) {
			x += p->aw / 2;
		}

		if (p->anchor & XDG_POSITIONER_ANCHOR_BOTTOM) {
			y += p->ah;
		} else if (!(p->anchor & XDG_POSITIONER_ANCHOR_TOP)) {
			y += p->ah / 2;
		}

		if (p->gravity & XDG_POSITIONER_GRAVITY_LEFT) {
			x -= w;
		}
		if (p->gravity & XDG_POSITIONER_GRAVITY_TOP) {
			y -= h;
		}
	}

	if (view->surface) {
		view->surface->sub_x = x + (parent ? parent->geo_x : 0) - view->geo_x;
		view->surface->sub_y = y + (parent ? parent->geo_y : 0) - view->geo_y;
	}

	xdg_popup_send_configure(pop, x, y, w, h);
	xdg_surface_send_configure(view->xdg_surface, wl_display_next_serial(view->srv->display));
}

static void popup_handle_grab(struct wl_client *client, struct wl_resource *res,
			      struct wl_resource *seat_res, uint32_t serial) {
	(void)client;
	(void)res;
	(void)seat_res;
	(void)serial;
}

static void popup_handle_reposition(struct wl_client *client, struct wl_resource *res,
				    struct wl_resource *pos_res, uint32_t token) {
	(void)client;
	struct wls_view *view = wl_resource_get_user_data(res);
	if (!view) {
		return;
	}
	xdg_popup_send_repositioned(res, token);
	configure_popup(view, NULL, res, pos_res);
}

static const struct xdg_popup_interface popup_impl = {
	.destroy = wls_destroy_resource,
	.grab = popup_handle_grab,
	.reposition = popup_handle_reposition,
};

static void xdg_surface_get_toplevel(struct wl_client *client, struct wl_resource *res,
				     uint32_t id) {
	struct wls_view *view = wl_resource_get_user_data(res);
	uint32_t version = wl_resource_get_version(res);

	view->xdg_toplevel = wl_resource_create(client, &xdg_toplevel_interface, version, id);
	if (!view->xdg_toplevel) {
		wl_client_post_no_memory(client);
		return;
	}

	wl_resource_set_implementation(view->xdg_toplevel, &toplevel_impl, view, destroy_xdg_toplevel);
	wls_view_configure(view, 0, 0, true);
}

static void xdg_surface_get_popup(struct wl_client *client, struct wl_resource *res,
				  uint32_t id, struct wl_resource *parent_res,
				  struct wl_resource *pos_res) {
	struct wls_view *view = wl_resource_get_user_data(res);
	struct wls_view *parent = parent_res ? wl_resource_get_user_data(parent_res) : NULL;

	struct wl_resource *pop = wl_resource_create(client, &xdg_popup_interface,
						     wl_resource_get_version(res), id);
	if (!pop) {
		wl_client_post_no_memory(client);
		return;
	}

	wl_resource_set_implementation(pop, &popup_impl, view, destroy_xdg_popup);

	if (parent && parent != view && parent->surface && view->surface && !view->surface->parent) {
		view->surface->parent = parent->surface;
		wl_list_insert(parent->surface->subsurfaces.prev, &view->surface->sub_link);
	}

	configure_popup(view, parent, pop, pos_res);
}

static void xdg_surface_set_geometry(struct wl_client *client, struct wl_resource *res,
				     int32_t x, int32_t y, int32_t width, int32_t height) {
	(void)client;
	(void)width;
	(void)height;
	struct wls_view *view = wl_resource_get_user_data(res);
	if (view) {
		view->geo_x = x;
		view->geo_y = y;
	}
}

static void xdg_surface_ack_configure(struct wl_client *client, struct wl_resource *res,
				      uint32_t serial) {
	(void)client;
	(void)res;
	(void)serial;
}

static const struct xdg_surface_interface xdg_surface_impl = {
	.destroy = wls_destroy_resource,
	.get_toplevel = xdg_surface_get_toplevel,
	.get_popup = xdg_surface_get_popup,
	.set_window_geometry = xdg_surface_set_geometry,
	.ack_configure = xdg_surface_ack_configure,
};

static void pos_handle_set_size(struct wl_client *client, struct wl_resource *res,
				int32_t width, int32_t height) {
	(void)client;
	struct wls_positioner *p = wl_resource_get_user_data(res);
	if (p) {
		p->w = width;
		p->h = height;
	}
}

static void pos_handle_set_anchor_rect(struct wl_client *client, struct wl_resource *res,
				       int32_t x, int32_t y, int32_t width, int32_t height) {
	(void)client;
	struct wls_positioner *p = wl_resource_get_user_data(res);
	if (p) {
		p->ax = x;
		p->ay = y;
		p->aw = width;
		p->ah = height;
	}
}

static void pos_handle_set_anchor(struct wl_client *client, struct wl_resource *res,
				  uint32_t anchor) {
	(void)client;
	struct wls_positioner *p = wl_resource_get_user_data(res);
	if (p) {
		p->anchor = anchor;
	}
}

static void pos_handle_set_gravity(struct wl_client *client, struct wl_resource *res,
				   uint32_t gravity) {
	(void)client;
	struct wls_positioner *p = wl_resource_get_user_data(res);
	if (p) {
		p->gravity = gravity;
	}
}

static void pos_handle_set_offset(struct wl_client *client, struct wl_resource *res,
				  int32_t x, int32_t y) {
	(void)client;
	struct wls_positioner *p = wl_resource_get_user_data(res);
	if (p) {
		p->ox = x;
		p->oy = y;
	}
}

static void destroy_positioner(struct wl_resource *res) {
	free(wl_resource_get_user_data(res));
}

static const struct xdg_positioner_interface positioner_impl = {
	.destroy = wls_destroy_resource,
	.set_size = pos_handle_set_size,
	.set_anchor_rect = pos_handle_set_anchor_rect,
	.set_anchor = pos_handle_set_anchor,
	.set_gravity = pos_handle_set_gravity,
	.set_constraint_adjustment = stub_noop_u,
	.set_offset = pos_handle_set_offset,
	.set_reactive = stub_noop,
	.set_parent_size = stub_noop_2i,
	.set_parent_configure = stub_noop_u,
};

static void wm_create_positioner(struct wl_client *client, struct wl_resource *res,
				 uint32_t id) {
	struct wls_positioner *p = calloc(1, sizeof(*p));
	if (!p) {
		wl_client_post_no_memory(client);
		return;
	}

	struct wl_resource *pos = wl_resource_create(client, &xdg_positioner_interface,
						     wl_resource_get_version(res), id);
	if (!pos) {
		free(p);
		wl_client_post_no_memory(client);
		return;
	}

	wl_resource_set_implementation(pos, &positioner_impl, p, destroy_positioner);
}

static void wm_get_xdg_surface(struct wl_client *client, struct wl_resource *res,
			       uint32_t id, struct wl_resource *surf_res) {
	struct wls_server *srv = wl_resource_get_user_data(res);
	struct wls_surface *surf = wl_resource_get_user_data(surf_res);

	struct wls_view *view = calloc(1, sizeof(*view));
	if (!view) {
		wl_client_post_no_memory(client);
		return;
	}

	view->srv = srv;
	view->type = WLS_VIEW_XDG;
	view->surface = surf;
	surf->view = view;
	surf->commit_notify = xdg_surface_commit;

	uint32_t version = wl_resource_get_version(res);
	view->xdg_surface = wl_resource_create(client, &xdg_surface_interface, version, id);
	if (!view->xdg_surface) {
		free(view);
		wl_client_post_no_memory(client);
		return;
	}

	wl_resource_set_implementation(view->xdg_surface, &xdg_surface_impl, view,
				       destroy_xdg_surface);
}

static void wm_handle_pong(struct wl_client *client, struct wl_resource *res, uint32_t serial) {
	(void)client;
	(void)res;
	(void)serial;
}

static const struct xdg_wm_base_interface wm_base_impl = {
	.destroy = wls_destroy_resource,
	.create_positioner = wm_create_positioner,
	.get_xdg_surface = wm_get_xdg_surface,
	.pong = wm_handle_pong,
};

static void bind_xdg_wm_base(struct wl_client *client, void *data, uint32_t ver, uint32_t id) {
	struct wl_resource *res = wl_resource_create(client, &xdg_wm_base_interface, ver, id);
	if (res) {
		wl_resource_set_implementation(res, &wm_base_impl, data, NULL);
	}
}

static void deco_handle_set_mode(struct wl_client *client, struct wl_resource *res,
				 uint32_t mode) {
	(void)client;
	(void)mode;
	/* server side decorations regardless of client preference */
	zxdg_toplevel_decoration_v1_send_configure(res, ZXDG_TOPLEVEL_DECORATION_V1_MODE_SERVER_SIDE);
}

static void deco_handle_unset_mode(struct wl_client *client, struct wl_resource *res) {
	(void)client;
	zxdg_toplevel_decoration_v1_send_configure(res, ZXDG_TOPLEVEL_DECORATION_V1_MODE_SERVER_SIDE);
}

static const struct zxdg_toplevel_decoration_v1_interface toplevel_deco_impl = {
	.destroy = wls_destroy_resource,
	.set_mode = deco_handle_set_mode,
	.unset_mode = deco_handle_unset_mode,
};

static void deco_mgr_get_toplevel_deco(struct wl_client *client, struct wl_resource *res,
				       uint32_t id, struct wl_resource *toplevel_res) {
	struct wl_resource *deco = wl_resource_create(client,
						      &zxdg_toplevel_decoration_v1_interface,
						      wl_resource_get_version(res), id);
	if (!deco) {
		return;
	}

	wl_resource_set_implementation(deco, &toplevel_deco_impl,
				       wl_resource_get_user_data(toplevel_res), NULL);
	zxdg_toplevel_decoration_v1_send_configure(deco, ZXDG_TOPLEVEL_DECORATION_V1_MODE_SERVER_SIDE);
}

static const struct zxdg_decoration_manager_v1_interface deco_mgr_impl = {
	.destroy = wls_destroy_resource,
	.get_toplevel_decoration = deco_mgr_get_toplevel_deco,
};

static void bind_deco_mgr(struct wl_client *client, void *data, uint32_t ver, uint32_t id) {
	struct wl_resource *res = wl_resource_create(client,
						     &zxdg_decoration_manager_v1_interface,
						     ver, id);
	if (res) {
		wl_resource_set_implementation(res, &deco_mgr_impl, data, NULL);
	}
}

EXPORT bool wls_xdg_shell_init(struct wls_server *srv) {
	return wl_global_create(srv->display, &xdg_wm_base_interface, 5, srv, bind_xdg_wm_base) != NULL;
}

EXPORT bool wls_decoration_init(struct wls_server *srv) {
	return wl_global_create(srv->display, &zxdg_decoration_manager_v1_interface,
				1, srv, bind_deco_mgr) != NULL;
}

