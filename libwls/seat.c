#define _POSIX_C_SOURCE 200809L

#include <errno.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>
#include <wayland-server-protocol.h>
#include <xkbcommon/xkbcommon.h>

#include "pointer-constraints-unstable-v1-protocol.h"
#include "relative-pointer-unstable-v1-protocol.h"
#include "util.h"

struct wls_pointer_constraint {
	struct wl_list link;
	struct wls_seat *seat;
	struct wls_surface *surface;
	struct wl_resource *resource;
	struct wl_listener surface_destroy;
	bool is_lock;
	bool active;
	uint32_t lifetime;
	double hint_x, hint_y;
	bool has_hint;
};

static inline void send_pointer_frame(struct wl_resource *pointer) {
	if (wl_resource_get_version(pointer) >= WL_POINTER_FRAME_SINCE_VERSION) {
		wl_pointer_send_frame(pointer);
	}
}

static void deactivate_constraint(struct wls_pointer_constraint *con) {
	if (!con || !con->active) return;

	con->active = false;
	if (con->seat->active_constraint == con) {
		con->seat->active_constraint = NULL;
	}

	if (con->is_lock && con->has_hint && con->surface) {
		double ox = 0.0, oy = 0.0;
		struct wls_surface *s = con->surface;
		while (s && !s->view && s->parent) {
			ox += s->sub_x;
			oy += s->sub_y;
			s = s->parent;
		}
		if (s && s->view) {
			con->seat->srv->cursor_x = s->view->x - s->view->geo_x + ox + con->hint_x;
			con->seat->srv->cursor_y = s->view->y - s->view->geo_y + oy + con->hint_y;
		}
		if (con->seat->pointer_focus == con->surface && con->surface->resource) {
			struct wl_client *tgt = wl_resource_get_client(con->surface->resource);
			wl_fixed_t fx = wl_fixed_from_double(con->hint_x);
			wl_fixed_t fy = wl_fixed_from_double(con->hint_y);
			struct wl_resource *ptr;
			wl_resource_for_each(ptr, &con->seat->pointers) {
				if (wl_resource_get_client(ptr) == tgt) {
					wl_pointer_send_motion(ptr, 0, fx, fy);
					send_pointer_frame(ptr);
				}
			}
			wl_display_flush_clients(con->seat->srv->display);
		}
		con->has_hint = false;
	}
	if (con->is_lock) {
		zwp_locked_pointer_v1_send_unlocked(con->resource);
	} else {
		zwp_confined_pointer_v1_send_unconfined(con->resource);
	}
}

static void activate_constraint(struct wls_pointer_constraint *con) {
	if (!con || con->active) return;

	if (con->seat->active_constraint && con->seat->active_constraint != con) {
		deactivate_constraint(con->seat->active_constraint);
	}

	con->active = true;
	con->seat->active_constraint = con;

	if (con->is_lock) {
		zwp_locked_pointer_v1_send_locked(con->resource);
	} else {
		zwp_confined_pointer_v1_send_confined(con->resource);
	}
}

static void update_seat_constraints(struct wls_seat *seat) {
	if (seat->active_constraint &&
	    seat->active_constraint->surface != seat->pointer_focus) {
		deactivate_constraint(seat->active_constraint);
	}

	if (!seat->pointer_focus || seat->active_constraint) return;

	struct wls_pointer_constraint *con;
	wl_list_for_each(con, &seat->pointer_constraints, link) {
		if (con->surface == seat->pointer_focus) {
			activate_constraint(con);
			break;
		}
	}
}

static void destroy_pointer_constraint(struct wls_pointer_constraint *con) {
	if (!con) return;

	if (con->active) {
		deactivate_constraint(con);
	}
	wl_list_remove(&con->surface_destroy.link);
	wl_list_remove(&con->link);
	free(con);
}

static void constraint_resource_destroy(struct wl_resource *res) {
	struct wls_pointer_constraint *con = wl_resource_get_user_data(res);
	destroy_pointer_constraint(con);
}

static void constraint_surface_destroyed(struct wl_listener *listener, void *data) {
	(void)data;
	struct wls_pointer_constraint *con = wl_container_of(listener, con, surface_destroy);
	wl_resource_set_user_data(con->resource, NULL);
	destroy_pointer_constraint(con);
}

static void locked_pointer_set_cursor_hint(struct wl_client *client, struct wl_resource *res,
					   wl_fixed_t surface_x, wl_fixed_t surface_y) {
	(void)client;
	struct wls_pointer_constraint *con = wl_resource_get_user_data(res);
	if (!con) return;
	con->hint_x = wl_fixed_to_double(surface_x);
	con->hint_y = wl_fixed_to_double(surface_y);
	con->has_hint = true;
}

static void constraint_set_region(struct wl_client *client, struct wl_resource *res,
				  struct wl_resource *region_res) {
	(void)client;
	(void)res;
	(void)region_res;
}

static const struct zwp_locked_pointer_v1_interface locked_pointer_impl = {
	.destroy = wls_destroy_resource,
	.set_cursor_position_hint = locked_pointer_set_cursor_hint,
	.set_region = constraint_set_region,
};

static const struct zwp_confined_pointer_v1_interface confined_pointer_impl = {
	.destroy = wls_destroy_resource,
	.set_region = constraint_set_region,
};

static void create_constraint(struct wl_client *client, struct wl_resource *res,
			      uint32_t id, struct wl_resource *surf_res,
			      struct wl_resource *ptr_res, uint32_t lifetime, bool is_lock) {
	struct wls_seat *seat = wl_resource_get_user_data(res);
	struct wls_surface *surf = wl_resource_get_user_data(surf_res);
	(void)ptr_res;

	const struct wl_interface *iface = is_lock
		? &zwp_locked_pointer_v1_interface
		: &zwp_confined_pointer_v1_interface;
	const void *impl = is_lock
		? (const void *)&locked_pointer_impl
		: (const void *)&confined_pointer_impl;

	struct wls_pointer_constraint *con = calloc(1, sizeof(*con));
	if (!con) {
		wl_client_post_no_memory(client);
		return;
	}

	con->resource = wl_resource_create(client, iface, wl_resource_get_version(res), id);
	if (!con->resource) {
		free(con);
		wl_client_post_no_memory(client);
		return;
	}

	con->seat = seat;
	con->surface = surf;
	con->is_lock = is_lock;
	con->lifetime = lifetime;

	con->surface_destroy.notify = constraint_surface_destroyed;
	wl_resource_add_destroy_listener(surf->resource, &con->surface_destroy);

	wl_list_insert(&seat->pointer_constraints, &con->link);
	wl_resource_set_implementation(con->resource, impl, con, constraint_resource_destroy);

	if (seat->pointer_focus == surf) {
		activate_constraint(con);
	}
}

static void constraints_lock_pointer(struct wl_client *client, struct wl_resource *res,
				     uint32_t id, struct wl_resource *surf_res,
				     struct wl_resource *ptr_res, struct wl_resource *region_res,
				     uint32_t lifetime) {
	(void)region_res;
	create_constraint(client, res, id, surf_res, ptr_res, lifetime, true);
}

static void constraints_confine_pointer(struct wl_client *client, struct wl_resource *res,
					uint32_t id, struct wl_resource *surf_res,
					struct wl_resource *ptr_res, struct wl_resource *region_res,
					uint32_t lifetime) {
	(void)region_res;
	create_constraint(client, res, id, surf_res, ptr_res, lifetime, false);
}

static const struct zwp_pointer_constraints_v1_interface pointer_constraints_impl = {
	.destroy = wls_destroy_resource,
	.lock_pointer = constraints_lock_pointer,
	.confine_pointer = constraints_confine_pointer,
};

static void bind_pointer_constraints(struct wl_client *client, void *data,
				     uint32_t ver, uint32_t id) {
	struct wl_resource *res = wl_resource_create(client,
						     &zwp_pointer_constraints_v1_interface,
						     ver, id);
	if (res) {
		wl_resource_set_implementation(res, &pointer_constraints_impl, data, NULL);
	}
}

static const struct zwp_relative_pointer_v1_interface rel_pointer_impl = {
	.destroy = wls_destroy_resource,
};

static void rel_ptr_mgr_get_relative_pointer(struct wl_client *client, struct wl_resource *res,
					     uint32_t id, struct wl_resource *ptr_res) {
	struct wls_seat *seat = wl_resource_get_user_data(res);
	(void)ptr_res;

	struct wl_resource *rel = wl_resource_create(client,
						     &zwp_relative_pointer_v1_interface,
						     wl_resource_get_version(res), id);
	if (!rel) {
		wl_client_post_no_memory(client);
		return;
	}

	wl_resource_set_implementation(rel, &rel_pointer_impl, seat, wls_unlink_resource);
	wl_list_insert(&seat->rel_pointers, wl_resource_get_link(rel));
}

static const struct zwp_relative_pointer_manager_v1_interface rel_ptr_mgr_impl = {
	.destroy = wls_destroy_resource,
	.get_relative_pointer = rel_ptr_mgr_get_relative_pointer,
};

static void bind_relative_pointer_mgr(struct wl_client *client, void *data,
				      uint32_t ver, uint32_t id) {
	struct wl_resource *res = wl_resource_create(client,
						     &zwp_relative_pointer_manager_v1_interface,
						     ver, id);
	if (res) {
		wl_resource_set_implementation(res, &rel_ptr_mgr_impl, data, NULL);
	}
}

static void pointer_set_cursor(struct wl_client *client, struct wl_resource *resource,
			       uint32_t serial, struct wl_resource *surface_res,
			       int32_t hotspot_x, int32_t hotspot_y) {
	struct wls_seat *seat = wl_resource_get_user_data(resource);
	(void)client;
	(void)serial;

	seat->cursor_surface = surface_res ? wl_resource_get_user_data(surface_res) : NULL;
	seat->cursor_hot_x = hotspot_x;
	seat->cursor_hot_y = hotspot_y;
}

static const struct wl_pointer_interface pointer_impl = {
	.set_cursor = pointer_set_cursor,
	.release = wls_destroy_resource,
};

static const struct wl_keyboard_interface keyboard_impl = {
	.release = wls_destroy_resource,
};

static int create_shm_keymap(const char *keymap_str, size_t len) {
	char tmpl[] = "/tmp/wls-keymap-XXXXXX";
	int fd = mkstemp(tmpl);
	if (fd < 0) return -1;
	unlink(tmpl);

	if (ftruncate(fd, (off_t)len) < 0) {
		close(fd);
		return -1;
	}

	void *map = mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	if (map == MAP_FAILED) {
		close(fd);
		return -1;
	}

	memcpy(map, keymap_str, len);
	munmap(map, len);
	return fd;
}

static void send_keymap_to_client(struct wls_seat *seat, struct wl_resource *kbd_res) {
	char *keymap_str = xkb_keymap_get_as_string(seat->srv->xkb_keymap,
						    XKB_KEYMAP_FORMAT_TEXT_V1);
	if (!keymap_str) return;

	size_t size = strlen(keymap_str) + 1;
	int fd = create_shm_keymap(keymap_str, size);
	free(keymap_str);

	if (fd >= 0) {
		wl_keyboard_send_keymap(kbd_res, WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1,
					fd, (uint32_t)size);
		close(fd);
	}
}

static void seat_get_pointer(struct wl_client *client, struct wl_resource *resource, uint32_t id) {
	struct wls_seat *seat = wl_resource_get_user_data(resource);
	uint32_t version = wl_resource_get_version(resource);

	struct wl_resource *ptr = wl_resource_create(client, &wl_pointer_interface, version, id);
	if (!ptr) {
		wl_client_post_no_memory(client);
		return;
	}

	wl_resource_set_implementation(ptr, &pointer_impl, seat, wls_unlink_resource);
	wl_list_insert(&seat->pointers, wl_resource_get_link(ptr));
}

static void seat_get_keyboard(struct wl_client *client, struct wl_resource *resource, uint32_t id) {
	struct wls_seat *seat = wl_resource_get_user_data(resource);
	uint32_t version = wl_resource_get_version(resource);

	struct wl_resource *kbd = wl_resource_create(client, &wl_keyboard_interface, version, id);
	if (!kbd) {
		wl_client_post_no_memory(client);
		return;
	}

	wl_resource_set_implementation(kbd, &keyboard_impl, seat, wls_unlink_resource);
	wl_list_insert(&seat->keyboards, wl_resource_get_link(kbd));

	if (version >= WL_KEYBOARD_REPEAT_INFO_SINCE_VERSION) {
		wl_keyboard_send_repeat_info(kbd, 30, 300);
	}

	send_keymap_to_client(seat, kbd);
}

static void seat_get_touch(struct wl_client *client, struct wl_resource *resource, uint32_t id) {
	struct wl_resource *touch = wl_resource_create(client, &wl_touch_interface,
						       wl_resource_get_version(resource), id);
	if (touch) {
		wl_resource_set_implementation(touch, NULL, NULL, NULL);
	}
}

static const struct wl_seat_interface seat_impl = {
	.get_pointer = seat_get_pointer,
	.get_keyboard = seat_get_keyboard,
	.get_touch = seat_get_touch,
	.release = wls_destroy_resource,
};

static void seat_bind(struct wl_client *client, void *data, uint32_t version, uint32_t id) {
	struct wls_seat *seat = data;
	struct wl_resource *res = wl_resource_create(client, &wl_seat_interface, version, id);
	if (!res) {
		wl_client_post_no_memory(client);
		return;
	}

	wl_resource_set_implementation(res, &seat_impl, seat, NULL);
	wl_seat_send_capabilities(res, WL_SEAT_CAPABILITY_POINTER | WL_SEAT_CAPABILITY_KEYBOARD);

	if (version >= WL_SEAT_NAME_SINCE_VERSION) {
		wl_seat_send_name(res, "seat0");
	}
}

EXPORT bool wls_seat_init(struct wls_server *srv, struct wls_seat *seat) {
	memset(seat, 0, sizeof(*seat));
	seat->srv = srv;
	srv->seat_obj = seat;

	wl_list_init(&seat->pointers);
	wl_list_init(&seat->keyboards);
	wl_list_init(&seat->rel_pointers);
	wl_list_init(&seat->pointer_constraints);

	seat->global = wl_global_create(srv->display, &wl_seat_interface, 7, seat, seat_bind);
	seat->rel_ptr_global = wl_global_create(srv->display,
						&zwp_relative_pointer_manager_v1_interface,
						1, seat, bind_relative_pointer_mgr);
	seat->constraints_global = wl_global_create(srv->display,
						    &zwp_pointer_constraints_v1_interface,
						    1, seat, bind_pointer_constraints);

	return seat->global != NULL &&
	       seat->rel_ptr_global != NULL &&
	       seat->constraints_global != NULL;
}

EXPORT void wls_seat_finish(struct wls_seat *seat) {
	if (!seat) return;

	struct wls_pointer_constraint *con, *tmp;
	wl_list_for_each_safe(con, tmp, &seat->pointer_constraints, link) {
		wl_resource_destroy(con->resource);
	}

	if (seat->constraints_global) {
		wl_global_destroy(seat->constraints_global);
		seat->constraints_global = NULL;
	}
	if (seat->rel_ptr_global) {
		wl_global_destroy(seat->rel_ptr_global);
		seat->rel_ptr_global = NULL;
	}
	if (seat->global) {
		wl_global_destroy(seat->global);
		seat->global = NULL;
	}
}

EXPORT bool wls_seat_is_pointer_locked(struct wls_seat *seat) {
	return seat && seat->active_constraint && seat->active_constraint->is_lock;
}

EXPORT void wls_seat_set_pointer_focus(struct wls_seat *seat, struct wls_surface *surface,
				       double sx, double sy) {
	if (seat->pointer_focus == surface) {
		return;
	}

	uint32_t serial = wl_display_next_serial(seat->srv->display);
	struct wl_resource *ptr;

	if (seat->pointer_focus && seat->pointer_focus->resource) {
		struct wl_client *old_client = wl_resource_get_client(seat->pointer_focus->resource);
		wl_resource_for_each(ptr, &seat->pointers) {
			if (wl_resource_get_client(ptr) == old_client) {
				wl_pointer_send_leave(ptr, serial, seat->pointer_focus->resource);
				send_pointer_frame(ptr);
			}
		}
	}

	seat->pointer_focus = surface;
	update_seat_constraints(seat);

	if (surface && surface->resource) {
		struct wl_client *new_client = wl_resource_get_client(surface->resource);
		wl_fixed_t fx = wl_fixed_from_double(sx);
		wl_fixed_t fy = wl_fixed_from_double(sy);

		wl_resource_for_each(ptr, &seat->pointers) {
			if (wl_resource_get_client(ptr) == new_client) {
				wl_pointer_send_enter(ptr, serial, surface->resource, fx, fy);
				send_pointer_frame(ptr);
			}
		}
	}
}

EXPORT void wls_seat_notify_motion(struct wls_seat *seat, uint32_t time_ms, double sx, double sy) {
	if (!seat->pointer_focus || !seat->pointer_focus->resource) {
		return;
	}

	/* Suppress standard wl_pointer motion while pointer is locked for FPS relative input */
	if (wls_seat_is_pointer_locked(seat)) {
		return;
	}

	struct wl_client *target = wl_resource_get_client(seat->pointer_focus->resource);
	wl_fixed_t fx = wl_fixed_from_double(sx);
	wl_fixed_t fy = wl_fixed_from_double(sy);
	struct wl_resource *ptr;

	wl_resource_for_each(ptr, &seat->pointers) {
		if (wl_resource_get_client(ptr) == target) {
			wl_pointer_send_motion(ptr, time_ms, fx, fy);
			send_pointer_frame(ptr);
		}
	}
}

EXPORT void wls_seat_notify_relative_motion(struct wls_seat *seat, uint64_t usec,
					    double dx, double dy,
					    double unaccel_dx, double unaccel_dy) {
	if (!seat->pointer_focus || !seat->pointer_focus->resource) {
		return;
	}

	struct wl_client *target = wl_resource_get_client(seat->pointer_focus->resource);
	uint32_t utime_hi = (uint32_t)(usec >> 32);
	uint32_t utime_lo = (uint32_t)(usec & 0xffffffffULL);

	wl_fixed_t fdx = wl_fixed_from_double(dx);
	wl_fixed_t fdy = wl_fixed_from_double(dy);
	wl_fixed_t fudx = wl_fixed_from_double(unaccel_dx);
	wl_fixed_t fudy = wl_fixed_from_double(unaccel_dy);

	struct wl_resource *rel;
	wl_resource_for_each(rel, &seat->rel_pointers) {
		if (wl_resource_get_client(rel) == target) {
			zwp_relative_pointer_v1_send_relative_motion(rel, utime_hi, utime_lo,
								     fdx, fdy, fudx, fudy);
		}
	}
	struct wl_resource *ptr;
	wl_resource_for_each(ptr, &seat->pointers) {
		if (wl_resource_get_client(ptr) == target) {
			send_pointer_frame(ptr);
		}
	}
		}

EXPORT void wls_seat_notify_button(struct wls_seat *seat, uint32_t time_ms,
				   uint32_t button, bool pressed) {
	if (!seat->pointer_focus || !seat->pointer_focus->resource) {
		return;
	}

	uint32_t serial = wl_display_next_serial(seat->srv->display);
	struct wl_client *target = wl_resource_get_client(seat->pointer_focus->resource);
	enum wl_pointer_button_state state = pressed
		? WL_POINTER_BUTTON_STATE_PRESSED
		: WL_POINTER_BUTTON_STATE_RELEASED;
	struct wl_resource *ptr;

	wl_resource_for_each(ptr, &seat->pointers) {
		if (wl_resource_get_client(ptr) == target) {
			wl_pointer_send_button(ptr, serial, time_ms, button, state);
			send_pointer_frame(ptr);
		}
	}
}

EXPORT void wls_seat_notify_axis(struct wls_seat *seat, uint32_t time_ms,
				 uint32_t axis, double value) {
	if (!seat->pointer_focus || !seat->pointer_focus->resource) {
		return;
	}

	struct wl_client *target = wl_resource_get_client(seat->pointer_focus->resource);
	wl_fixed_t fixed_val = wl_fixed_from_double(value);
	struct wl_resource *ptr;

	wl_resource_for_each(ptr, &seat->pointers) {
		if (wl_resource_get_client(ptr) == target) {
			wl_pointer_send_axis(ptr, time_ms, axis, fixed_val);
			send_pointer_frame(ptr);
		}
	}
}

EXPORT void wls_seat_set_keyboard_focus(struct wls_seat *seat, struct wls_surface *surface) {
	if (seat->keyboard_focus == surface) {
		return;
	}

	uint32_t serial = wl_display_next_serial(seat->srv->display);
	struct wl_resource *kbd;

	if (seat->keyboard_focus && seat->keyboard_focus->resource) {
		struct wl_client *old_client = wl_resource_get_client(seat->keyboard_focus->resource);
		wl_resource_for_each(kbd, &seat->keyboards) {
			if (wl_resource_get_client(kbd) == old_client) {
				wl_keyboard_send_leave(kbd, serial, seat->keyboard_focus->resource);
			}
		}
	}

	seat->keyboard_focus = surface;

	if (surface && surface->resource) {
		struct wl_client *new_client = wl_resource_get_client(surface->resource);
		struct wl_array keys;
		wl_array_init(&keys);

		wl_resource_for_each(kbd, &seat->keyboards) {
			if (wl_resource_get_client(kbd) == new_client) {
				wl_keyboard_send_enter(kbd, serial, surface->resource, &keys);
			}
		}

		wl_array_release(&keys);
		wls_seat_notify_modifiers(seat);
	}
}

EXPORT void wls_seat_notify_key(struct wls_seat *seat, uint32_t time_ms,
				uint32_t keycode, bool pressed) {
	if (!seat->keyboard_focus || !seat->keyboard_focus->resource) {
		return;
	}

	uint32_t serial = wl_display_next_serial(seat->srv->display);
	struct wl_client *target = wl_resource_get_client(seat->keyboard_focus->resource);
	enum wl_keyboard_key_state state = pressed
		? WL_KEYBOARD_KEY_STATE_PRESSED
		: WL_KEYBOARD_KEY_STATE_RELEASED;
	struct wl_resource *kbd;

	wl_resource_for_each(kbd, &seat->keyboards) {
		if (wl_resource_get_client(kbd) == target) {
			wl_keyboard_send_key(kbd, serial, time_ms, keycode, state);
		}
	}
}

EXPORT void wls_seat_notify_modifiers(struct wls_seat *seat) {
	if (!seat->keyboard_focus || !seat->keyboard_focus->resource || !seat->srv->xkb_state) {
		return;
	}

	uint32_t serial = wl_display_next_serial(seat->srv->display);
	struct xkb_state *state = seat->srv->xkb_state;

	xkb_mod_mask_t depressed = xkb_state_serialize_mods(state, XKB_STATE_MODS_DEPRESSED);
	xkb_mod_mask_t latched = xkb_state_serialize_mods(state, XKB_STATE_MODS_LATCHED);
	xkb_mod_mask_t locked = xkb_state_serialize_mods(state, XKB_STATE_MODS_LOCKED);
	xkb_layout_index_t group = xkb_state_serialize_layout(state, XKB_STATE_LAYOUT_EFFECTIVE);

	struct wl_client *target = wl_resource_get_client(seat->keyboard_focus->resource);
	struct wl_resource *kbd;

	wl_resource_for_each(kbd, &seat->keyboards) {
		if (wl_resource_get_client(kbd) == target) {
			wl_keyboard_send_modifiers(kbd, serial, depressed, latched, locked, group);
		}
	}
}

