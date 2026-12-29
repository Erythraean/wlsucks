#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <wayland-server-protocol.h>

#include "wlr-data-control-unstable-v1-protocol.h"
#include "util.h"

static void stub_noop(struct wl_client *client, struct wl_resource *res) {
	(void)client;
	(void)res;
}

static void destroy_data_source(struct wls_data_source *src) {
	if (!src) {
		return;
	}

	if (src->clip && src->clip->current == src) {
		src->clip->current = NULL;
	}

	/* Detach active offers without destroying client-owned resources */
	struct wl_resource *offer, *tmp;
	wl_resource_for_each_safe(offer, tmp, &src->offers) {
		wl_resource_set_user_data(offer, NULL);
		wl_list_remove(wl_resource_get_link(offer));
		wl_list_init(wl_resource_get_link(offer));
	}

	for (int idx = 0; idx < src->num_mimes; idx++) {
		free(src->mimes[idx]);
	}
	free(src);
}

static void append_mime_type(struct wls_data_source *src, const char *mime) {
	if (!mime || src->num_mimes >= WLS_MAX_MIME_TYPES) {
		return;
	}

	for (int i = 0; i < src->num_mimes; i++) {
		if (strcmp(src->mimes[i], mime) == 0) {
			return;
		}
	}

	char *dup = strdup(mime);
	if (dup) {
		src->mimes[src->num_mimes++] = dup;
	}
}

static void offer_handle_accept(struct wl_client *client, struct wl_resource *res,
				uint32_t serial, const char *mime_type) {
	(void)client;
	(void)res;
	(void)serial;
	(void)mime_type;
}

static void offer_handle_receive(struct wl_client *client, struct wl_resource *res,
				 const char *mime, int32_t fd) {
	(void)client;
	struct wls_data_source *src = wl_resource_get_user_data(res);

	if (src && src->send_cb) {
		src->send_cb(src, mime, fd);
	}
	close(fd);
}

static void offer_handle_actions(struct wl_client *client, struct wl_resource *res,
				 uint32_t dnd_actions, uint32_t preferred_action) {
	(void)client;
	(void)res;
	(void)dnd_actions;
	(void)preferred_action;
}

static const struct wl_data_offer_interface wl_offer_impl = {
	.accept = offer_handle_accept,
	.receive = offer_handle_receive,
	.destroy = wls_destroy_resource,
	.finish = stub_noop,
	.set_actions = offer_handle_actions,
};

static const struct zwlr_data_control_offer_v1_interface ctrl_offer_impl = {
	.receive = offer_handle_receive,
	.destroy = wls_destroy_resource,
};

static void send_selection_offer(struct wl_resource *dev_res, struct wls_data_source *src,
				 bool is_ctrl) {
	if (!src) {
		if (is_ctrl) {
			zwlr_data_control_device_v1_send_selection(dev_res, NULL);
		} else {
			wl_data_device_send_selection(dev_res, NULL);
		}
		return;
	}

	const struct wl_interface *iface = is_ctrl
		? &zwlr_data_control_offer_v1_interface
		: &wl_data_offer_interface;
	const void *impl = is_ctrl
		? (const void *)&ctrl_offer_impl
		: &wl_offer_impl;

	/* Server-created new_id objects must use id 0 in libwayland */
	struct wl_resource *offer = wl_resource_create(wl_resource_get_client(dev_res),
						       iface,
						       wl_resource_get_version(dev_res), 0);
	if (!offer) {
		return;
	}

	wl_resource_set_implementation(offer, impl, src, wls_unlink_resource);
	wl_list_insert(&src->offers, wl_resource_get_link(offer));

	if (is_ctrl) {
		zwlr_data_control_device_v1_send_data_offer(dev_res, offer);
		for (int i = 0; i < src->num_mimes; i++) {
			zwlr_data_control_offer_v1_send_offer(offer, src->mimes[i]);
		}
		zwlr_data_control_device_v1_send_selection(dev_res, offer);
	} else {
		wl_data_device_send_data_offer(dev_res, offer);
		for (int i = 0; i < src->num_mimes; i++) {
			wl_data_offer_send_offer(offer, src->mimes[i]);
		}
		wl_data_device_send_selection(dev_res, offer);
	}
}

EXPORT void wls_clipboard_set_selection(struct wls_clipboard *clip, struct wls_data_source *src) {
	if (clip->current && clip->current != src && clip->current->cancel_cb) {
		clip->current->cancel_cb(clip->current);
	}

	clip->current = src;

	struct wl_resource *dev;
	wl_resource_for_each(dev, &clip->devices) {
		send_selection_offer(dev, src, false);
	}
	wl_resource_for_each(dev, &clip->control_devices) {
		send_selection_offer(dev, src, true);
	}
}

static void wl_src_send(struct wls_data_source *src, const char *mime, int32_t fd) {
	if (src->resource) {
		wl_data_source_send_send(src->resource, mime, fd);
	}
}

static void wl_src_cancel(struct wls_data_source *src) {
	if (src->resource) {
		wl_data_source_send_cancelled(src->resource);
	}
}

static void ctrl_src_send(struct wls_data_source *src, const char *mime, int32_t fd) {
	if (src->resource) {
		zwlr_data_control_source_v1_send_send(src->resource, mime, fd);
	}
}

static void ctrl_src_cancel(struct wls_data_source *src) {
	if (src->resource) {
		zwlr_data_control_source_v1_send_cancelled(src->resource);
	}
}

static void source_handle_offer(struct wl_client *client, struct wl_resource *res,
				const char *mime) {
	(void)client;
	append_mime_type(wl_resource_get_user_data(res), mime);
}

static void source_handle_actions(struct wl_client *client, struct wl_resource *res,
				  uint32_t dnd_actions) {
	(void)client;
	(void)res;
	(void)dnd_actions;
}

static void source_resource_destroy(struct wl_resource *res) {
	destroy_data_source(wl_resource_get_user_data(res));
}

static const struct wl_data_source_interface wl_src_impl = {
	.offer = source_handle_offer,
	.destroy = wls_destroy_resource,
	.set_actions = source_handle_actions,
};

static const struct zwlr_data_control_source_v1_interface ctrl_src_impl = {
	.offer = source_handle_offer,
	.destroy = wls_destroy_resource,
};

static void dev_start_drag(struct wl_client *client, struct wl_resource *res,
			   struct wl_resource *src_res, struct wl_resource *origin_res,
			   struct wl_resource *icon_res, uint32_t serial) {
	(void)client;
	(void)res;
	(void)src_res;
	(void)origin_res;
	(void)icon_res;
	(void)serial;
}

static void wl_dev_set_selection(struct wl_client *client, struct wl_resource *res,
				 struct wl_resource *src_res, uint32_t serial) {
	(void)client;
	(void)serial;
	struct wls_clipboard *clip = wl_resource_get_user_data(res);
	struct wls_data_source *src = src_res ? wl_resource_get_user_data(src_res) : NULL;
	wls_clipboard_set_selection(clip, src);
}

static void ctrl_dev_set_selection(struct wl_client *client, struct wl_resource *res,
				   struct wl_resource *src_res) {
	(void)client;
	struct wls_clipboard *clip = wl_resource_get_user_data(res);
	struct wls_data_source *src = src_res ? wl_resource_get_user_data(src_res) : NULL;
	wls_clipboard_set_selection(clip, src);
}

static void ctrl_dev_set_primary(struct wl_client *client, struct wl_resource *res,
				 struct wl_resource *src_res) {
	/* primary selection is currently ignored */
	(void)client;
	(void)res;
	(void)src_res;
}

static const struct wl_data_device_interface wl_dev_impl = {
	.start_drag = dev_start_drag,
	.set_selection = wl_dev_set_selection,
	.release = wls_destroy_resource,
};

static const struct zwlr_data_control_device_v1_interface ctrl_dev_impl = {
	.set_selection = ctrl_dev_set_selection,
	.destroy = wls_destroy_resource,
	.set_primary_selection = ctrl_dev_set_primary,
};

static void create_source_resource(struct wl_client *client, struct wl_resource *mgr_res,
				   uint32_t id, bool is_ctrl) {
	struct wls_data_source *src = calloc(1, sizeof(*src));
	if (!src) {
		wl_client_post_no_memory(client);
		return;
	}

	src->is_control = is_ctrl;
	src->clip = wl_resource_get_user_data(mgr_res);
	wl_list_init(&src->offers);
	src->send_cb = is_ctrl ? ctrl_src_send : wl_src_send;
	src->cancel_cb = is_ctrl ? ctrl_src_cancel : wl_src_cancel;

	const struct wl_interface *iface = is_ctrl
		? &zwlr_data_control_source_v1_interface
		: &wl_data_source_interface;
	const void *impl = is_ctrl
		? (const void *)&ctrl_src_impl
		: &wl_src_impl;

	src->resource = wl_resource_create(client, iface, wl_resource_get_version(mgr_res), id);
	if (!src->resource) {
		free(src);
		wl_client_post_no_memory(client);
		return;
	}

	wl_resource_set_implementation(src->resource, impl, src, source_resource_destroy);
}

static void wl_mgr_create_source(struct wl_client *client, struct wl_resource *res, uint32_t id) {
	create_source_resource(client, res, id, false);
}

static void ctrl_mgr_create_source(struct wl_client *client, struct wl_resource *res, uint32_t id) {
	create_source_resource(client, res, id, true);
}

static void create_device_resource(struct wl_client *client, struct wl_resource *mgr_res,
				   uint32_t id, bool is_ctrl) {
	struct wls_clipboard *clip = wl_resource_get_user_data(mgr_res);
	const struct wl_interface *iface = is_ctrl
		? &zwlr_data_control_device_v1_interface
		: &wl_data_device_interface;
	const void *impl = is_ctrl
		? (const void *)&ctrl_dev_impl
		: &wl_dev_impl;

	struct wl_resource *dev = wl_resource_create(client, iface, wl_resource_get_version(mgr_res), id);
	if (!dev) {
		wl_client_post_no_memory(client);
		return;
	}

	wl_resource_set_implementation(dev, impl, clip, wls_unlink_resource);
	wl_list_insert(is_ctrl ? &clip->control_devices : &clip->devices, wl_resource_get_link(dev));

	if (clip->current) {
		send_selection_offer(dev, clip->current, is_ctrl);
	}
}

static void wl_mgr_get_device(struct wl_client *client, struct wl_resource *res,
			      uint32_t id, struct wl_resource *seat_res) {
	(void)seat_res;
	create_device_resource(client, res, id, false);
}

static void ctrl_mgr_get_device(struct wl_client *client, struct wl_resource *res,
				uint32_t id, struct wl_resource *seat_res) {
	(void)seat_res;
	create_device_resource(client, res, id, true);
}

static const struct wl_data_device_manager_interface wl_mgr_impl = {
	.create_data_source = wl_mgr_create_source,
	.get_data_device = wl_mgr_get_device,
};

static const struct zwlr_data_control_manager_v1_interface ctrl_mgr_impl = {
	.create_data_source = ctrl_mgr_create_source,
	.get_data_device = ctrl_mgr_get_device,
	.destroy = wls_destroy_resource,
};

static void bind_wl_data_mgr(struct wl_client *client, void *data, uint32_t ver, uint32_t id) {
	struct wl_resource *res = wl_resource_create(client, &wl_data_device_manager_interface, ver, id);
	if (res) {
		wl_resource_set_implementation(res, &wl_mgr_impl, data, NULL);
	}
}

static void bind_ctrl_data_mgr(struct wl_client *client, void *data, uint32_t ver, uint32_t id) {
	struct wl_resource *res = wl_resource_create(client, &zwlr_data_control_manager_v1_interface, ver, id);
	if (res) {
		wl_resource_set_implementation(res, &ctrl_mgr_impl, data, NULL);
	}
}

EXPORT bool wls_clipboard_init(struct wls_server *srv, struct wls_seat *seat,
			       struct wls_clipboard *clip) {
	memset(clip, 0, sizeof(*clip));
	clip->srv = srv;
	clip->seat = seat;
	wl_list_init(&clip->devices);
	wl_list_init(&clip->control_devices);

	struct wl_global *wl_glob = wl_global_create(srv->display,
						     &wl_data_device_manager_interface,
						     3, clip, bind_wl_data_mgr);
	struct wl_global *ctrl_glob = wl_global_create(srv->display,
						       &zwlr_data_control_manager_v1_interface,
						       2, clip, bind_ctrl_data_mgr);
	return wl_glob != NULL && ctrl_glob != NULL;
}

