#define _POSIX_C_SOURCE 200809L

#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include <wayland-server-protocol.h>

#include "wlr-layer-shell-unstable-v1-protocol.h"
#include "util.h"

static void layer_surface_commit(struct wls_surface *surf) {
	struct wls_view *view = surf->view;
	if (!view) {
		return;
	}

	/* first commit without a buffer triggers the initial configure event */
	if (!surf->has_buffer && !view->mapped) {
		int32_t width = view->width;
		int32_t height = view->height;

		if (!wl_list_empty(&view->srv->outputs)) {
			struct wls_output *out = wl_container_of(view->srv->outputs.next, out, link);
			if (width <= 0) {
				width = out->width;
			}
			if (height <= 0) {
				height = out->height;
			}
		}

		wls_view_configure(view, width, height, true);
		return;
	}

	if (surf->has_buffer && !view->mapped) {
		view->mapped = true;
		if (view->width <= 0) {
			view->width = surf->width;
		}
		if (view->height <= 0) {
			view->height = surf->height;
		}

		wl_list_insert(&view->srv->views, &view->link);
		if (view->srv->cb.view_map) {
			view->srv->cb.view_map(view->srv, view);
		}
	} else if (!surf->has_buffer && view->mapped) {
		/* Attaching a NULL buffer unmaps the layer surface */
		view->mapped = false;
		wl_list_remove(&view->link);
		if (view->srv->cb.view_unmap) {
			view->srv->cb.view_unmap(view->srv, view);
		}
	}
}

static void destroy_layer_surface(struct wl_resource *res) {
	struct wls_view *view = wl_resource_get_user_data(res);
	if (!view) {
		return;
	}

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

	if (view->surface) {
		view->surface->view = NULL;
		view->surface->commit_notify = NULL;
	}

	free(view->app_id);
	free(view);
}

static void layer_handle_set_size(struct wl_client *client, struct wl_resource *res,
				  uint32_t width, uint32_t height) {
	(void)client;
	struct wls_view *view = wl_resource_get_user_data(res);
	view->width = (int32_t)width;
	view->height = (int32_t)height;
}

static void layer_handle_set_anchor(struct wl_client *client, struct wl_resource *res,
				    uint32_t anchor) {
	(void)client;
	struct wls_view *view = wl_resource_get_user_data(res);
	view->anchor = anchor;
}

static void layer_handle_set_exclusive_zone(struct wl_client *client, struct wl_resource *res,
					    int32_t zone) {
	(void)client;
	struct wls_view *view = wl_resource_get_user_data(res);
	view->exclusive_zone = zone;
}

static void layer_handle_set_margin(struct wl_client *client, struct wl_resource *res,
				    int32_t top, int32_t right, int32_t bottom, int32_t left) {
	(void)client;
	struct wls_view *view = wl_resource_get_user_data(res);
	view->margin_top = top;
	view->margin_right = right;
	view->margin_bottom = bottom;
	view->margin_left = left;
}

static void layer_handle_set_kbd_interactivity(struct wl_client *client, struct wl_resource *res,
					       uint32_t kbd_interactivity) {
	(void)client;
	struct wls_view *view = wl_resource_get_user_data(res);
	view->keyboard_interactive = kbd_interactivity;
}

static void layer_handle_get_popup(struct wl_client *client, struct wl_resource *res,
				   struct wl_resource *popup_res) {
	/* xdg_popup parenting for layer surfaces is currently a no-op */
	(void)client;
	(void)res;
	(void)popup_res;
}

static void layer_handle_ack_configure(struct wl_client *client, struct wl_resource *res,
				       uint32_t serial) {
	(void)client;
	(void)res;
	(void)serial;
}

static void layer_handle_set_layer(struct wl_client *client, struct wl_resource *res,
				   uint32_t layer) {
	(void)client;
	struct wls_view *view = wl_resource_get_user_data(res);
	if (layer <= WLS_LAYER_OVERLAY) {
		view->layer = (enum wls_layer)layer;
	}
}

static const struct zwlr_layer_surface_v1_interface layer_surface_impl = {
	.set_size = layer_handle_set_size,
	.set_anchor = layer_handle_set_anchor,
	.set_exclusive_zone = layer_handle_set_exclusive_zone,
	.set_margin = layer_handle_set_margin,
	.set_keyboard_interactivity = layer_handle_set_kbd_interactivity,
	.get_popup = layer_handle_get_popup,
	.ack_configure = layer_handle_ack_configure,
	.destroy = wls_destroy_resource,
	.set_layer = layer_handle_set_layer,
};

static void shell_get_layer_surface(struct wl_client *client, struct wl_resource *res,
				    uint32_t id, struct wl_resource *surf_res,
				    struct wl_resource *output_res, uint32_t layer,
				    const char *namespace) {
	(void)output_res;
	struct wls_server *srv = wl_resource_get_user_data(res);
	struct wls_surface *surf = wl_resource_get_user_data(surf_res);

	struct wls_view *view = calloc(1, sizeof(*view));
	if (!view) {
		wl_client_post_no_memory(client);
		return;
	}

	view->srv = srv;
	view->type = WLS_VIEW_LAYER;
	view->surface = surf;
	view->layer = (layer <= WLS_LAYER_OVERLAY) ? (enum wls_layer)layer : WLS_LAYER_TOP;
	view->app_id = namespace ? strdup(namespace) : NULL;

	surf->view = view;
	surf->commit_notify = layer_surface_commit;

	uint32_t version = wl_resource_get_version(res);
	view->layer_surface = wl_resource_create(client, &zwlr_layer_surface_v1_interface,
						 version, id);
	if (!view->layer_surface) {
		free(view->app_id);
		free(view);
		wl_client_post_no_memory(client);
		return;
	}

	wl_resource_set_implementation(view->layer_surface, &layer_surface_impl,
				       view, destroy_layer_surface);
}

static const struct zwlr_layer_shell_v1_interface layer_shell_impl = {
	.get_layer_surface = shell_get_layer_surface,
	.destroy = wls_destroy_resource,
};

static void bind_layer_shell(struct wl_client *client, void *data, uint32_t ver, uint32_t id) {
	struct wl_resource *res = wl_resource_create(client, &zwlr_layer_shell_v1_interface, ver, id);
	if (res) {
		wl_resource_set_implementation(res, &layer_shell_impl, data, NULL);
	}
}

EXPORT bool wls_layer_shell_init(struct wls_server *srv) {
	return wl_global_create(srv->display, &zwlr_layer_shell_v1_interface, 4, srv, bind_layer_shell) != NULL;
}

