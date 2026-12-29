#include <fcntl.h>
#include <libinput.h>
#include <libseat.h>
#ifndef __OpenBSD__
#include <libudev.h>
#endif
#include <stdio.h>
#include <stdbool.h>
#include <unistd.h>
#include <wayland-server-protocol.h>
#include <xkbcommon/xkbcommon.h>

#include "util.h"

/* lenjuks evdev keycodes are offset by 8 in x11/xkb keymaps */
#define EVDEV_TO_XKB_OFFSET 8

static int open_restricted_device(const char *path, int flags, void *user_data) {
	struct wls_server *srv = user_data;
	int fd = -1;
	(void)flags;

	if (libseat_open_device(srv->seat, path, &fd) < 0) {
		return -1;
	}
	return fd;
}

static void close_restricted_device(int fd, void *user_data) {
	struct wls_server *srv = user_data;

	if (srv->seat) {
		libseat_close_device(srv->seat, fd);
	}
	close(fd);
}

static const struct libinput_interface libinput_impl = {
	.open_restricted = open_restricted_device,
	.close_restricted = close_restricted_device,
};

static uint32_t get_active_modifiers(struct xkb_state *state) {
	static const struct {
		const char *name;
		uint32_t flag;
	} mod_map[] = {
		{ XKB_MOD_NAME_SHIFT, WLS_MOD_SHIFT },
		{ XKB_MOD_NAME_CTRL,  WLS_MOD_CTRL  },
		{ XKB_MOD_NAME_ALT,   WLS_MOD_ALT   },
		{ XKB_MOD_NAME_LOGO,  WLS_MOD_LOGO  },
	};

	uint32_t mask = 0;
	for (size_t i = 0; i < sizeof(mod_map) / sizeof(mod_map[0]); i++) {
		if (xkb_state_mod_name_is_active(state, mod_map[i].name,
						 XKB_STATE_MODS_EFFECTIVE) > 0) {
			mask |= mod_map[i].flag;
		}
	}
	return mask;
}

static void clamp_cursor_to_outputs(struct wls_server *srv) {
	if (wl_list_empty(&srv->outputs)) {
		return;
	}

	struct wls_output *out;
	wl_list_for_each(out, &srv->outputs, link) {
		bool in_x = srv->cursor_x >= out->x && srv->cursor_x < out->x + out->width;
		bool in_y = srv->cursor_y >= out->y && srv->cursor_y < out->y + out->height;
		if (in_x && in_y) {
			return;
		}
	}

	out = wl_container_of(srv->outputs.next, out, link);
	if (srv->cursor_x < out->x) {
		srv->cursor_x = out->x;
	} else if (srv->cursor_x >= out->x + out->width) {
		srv->cursor_x = out->x + out->width - 1;
	}

	if (srv->cursor_y < out->y) {
		srv->cursor_y = out->y;
	} else if (srv->cursor_y >= out->y + out->height) {
		srv->cursor_y = out->y + out->height - 1;
	}
}

static void handle_keyboard_key(struct wls_server *srv, struct libinput_event_keyboard *kbd_ev) {
	uint32_t keycode = libinput_event_keyboard_get_key(kbd_ev);
	bool pressed = libinput_event_keyboard_get_key_state(kbd_ev) == LIBINPUT_KEY_STATE_PRESSED;
	xkb_keycode_t xkb_code = keycode + EVDEV_TO_XKB_OFFSET;

	xkb_keysym_t sym = xkb_state_key_get_one_sym(srv->xkb_state, xkb_code);
	xkb_state_update_key(srv->xkb_state, xkb_code, pressed ? XKB_KEY_DOWN : XKB_KEY_UP);
	uint32_t mods = get_active_modifiers(srv->xkb_state);

	/* Intercept Ctrl+Alt+Fn for TTY switching before forwarding to clients */
	if (pressed && (mods & WLS_MOD_CTRL) && (mods & WLS_MOD_ALT) &&
	    sym >= XKB_KEY_XF86Switch_VT_1 && sym <= XKB_KEY_XF86Switch_VT_12) {
		int target_vt = (int)(sym - XKB_KEY_XF86Switch_VT_1 + 1);
		wls_server_switch_vt(srv, target_vt);
		return;
	}

	if (srv->cb.key_event) {
		uint32_t time_ms = libinput_event_keyboard_get_time(kbd_ev);
		srv->cb.key_event(srv, time_ms, keycode, sym, mods, pressed);
	}
}

static void handle_pointer_motion(struct wls_server *srv, struct libinput_event_pointer *ptr_ev) {
	double dx = libinput_event_pointer_get_dx(ptr_ev);
	double dy = libinput_event_pointer_get_dy(ptr_ev);
	double unaccel_dx = libinput_event_pointer_get_dx_unaccelerated(ptr_ev);
	double unaccel_dy = libinput_event_pointer_get_dy_unaccelerated(ptr_ev);
	uint64_t usec = libinput_event_pointer_get_time_usec(ptr_ev);

	if (srv->seat_obj) {
		wls_seat_notify_relative_motion(srv->seat_obj, usec, dx, dy,
						unaccel_dx, unaccel_dy);
	}
	if (srv->cb.pointer_relative_motion) {
		srv->cb.pointer_relative_motion(srv, usec, dx, dy, unaccel_dx, unaccel_dy);
	}

	/* Freeze virtual cursor coordinates while an FPS pointer lock is active */
	if (!srv->seat_obj || !wls_seat_is_pointer_locked(srv->seat_obj)) {
		srv->cursor_x += dx;
		srv->cursor_y += dy;
		clamp_cursor_to_outputs(srv);
	}

	if (srv->cb.pointer_motion) {
		srv->cb.pointer_motion(srv, libinput_event_pointer_get_time(ptr_ev), dx, dy);
	}
}

static void handle_pointer_motion_abs(struct wls_server *srv, struct libinput_event_pointer *ptr_ev) {
	if (wl_list_empty(&srv->outputs)) {
		return;
	}

	struct wls_output *primary = wl_container_of(srv->outputs.next, primary, link);
	double abs_x = primary->x + libinput_event_pointer_get_absolute_x_transformed(ptr_ev, primary->width);
	double abs_y = primary->y + libinput_event_pointer_get_absolute_y_transformed(ptr_ev, primary->height);

	double dx = abs_x - srv->cursor_x;
	double dy = abs_y - srv->cursor_y;

	if (!srv->seat_obj || !wls_seat_is_pointer_locked(srv->seat_obj)) {
		srv->cursor_x = abs_x;
		srv->cursor_y = abs_y;
	}

	if (srv->cb.pointer_motion) {
		srv->cb.pointer_motion(srv, libinput_event_pointer_get_time(ptr_ev), dx, dy);
	}
}

static void handle_pointer_axis(struct wls_server *srv, struct libinput_event_pointer *ptr_ev) {
	if (!srv->cb.pointer_axis) {
		return;
	}

	uint32_t time_ms = libinput_event_pointer_get_time(ptr_ev);

	if (libinput_event_pointer_has_axis(ptr_ev, LIBINPUT_POINTER_AXIS_SCROLL_VERTICAL)) {
		double val = libinput_event_pointer_get_axis_value(ptr_ev,
								   LIBINPUT_POINTER_AXIS_SCROLL_VERTICAL);
		srv->cb.pointer_axis(srv, time_ms, WL_POINTER_AXIS_VERTICAL_SCROLL, val);
	}

	if (libinput_event_pointer_has_axis(ptr_ev, LIBINPUT_POINTER_AXIS_SCROLL_HORIZONTAL)) {
		double val = libinput_event_pointer_get_axis_value(ptr_ev,
								   LIBINPUT_POINTER_AXIS_SCROLL_HORIZONTAL);
		srv->cb.pointer_axis(srv, time_ms, WL_POINTER_AXIS_HORIZONTAL_SCROLL, val);
	}
}

static int on_libinput_readable(int fd, uint32_t mask, void *user_data) {
	struct wls_server *srv = user_data;
	(void)fd;
	(void)mask;

	libinput_dispatch(srv->libinput);

	struct libinput_event *event;
	while ((event = libinput_get_event(srv->libinput)) != NULL) {
		switch (libinput_event_get_type(event)) {
		case LIBINPUT_EVENT_KEYBOARD_KEY:
			handle_keyboard_key(srv, libinput_event_get_keyboard_event(event));
			break;
		case LIBINPUT_EVENT_POINTER_MOTION:
			handle_pointer_motion(srv, libinput_event_get_pointer_event(event));
			break;
		case LIBINPUT_EVENT_POINTER_MOTION_ABSOLUTE:
			handle_pointer_motion_abs(srv, libinput_event_get_pointer_event(event));
			break;
		case LIBINPUT_EVENT_POINTER_BUTTON: {
			struct libinput_event_pointer *ptr_ev = libinput_event_get_pointer_event(event);
			if (srv->cb.pointer_button) {
				bool pressed = libinput_event_pointer_get_button_state(ptr_ev) ==
					       LIBINPUT_BUTTON_STATE_PRESSED;
				srv->cb.pointer_button(srv, libinput_event_pointer_get_time(ptr_ev),
						       libinput_event_pointer_get_button(ptr_ev),
						       pressed);
			}
			break;
		}
		case LIBINPUT_EVENT_POINTER_AXIS:
			handle_pointer_axis(srv, libinput_event_get_pointer_event(event));
			break;
		default:
			break;
		}
		libinput_event_destroy(event);
	}

	return 0;
}

EXPORT bool wls_input_init(struct wls_server *srv) {
	srv->xkb_ctx = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
	if (!srv->xkb_ctx) return false;

	srv->xkb_keymap = xkb_keymap_new_from_names(srv->xkb_ctx, NULL, XKB_KEYMAP_COMPILE_NO_FLAGS);
	if (!srv->xkb_keymap) return false;

	srv->xkb_state = xkb_state_new(srv->xkb_keymap);
	if (!srv->xkb_state) return false;

#ifdef __OpenBSD__
	srv->libinput = libinput_path_create_context(&libinput_impl, srv);
	if (!srv->libinput) return false;

	for (int i = 0; i < 4; i++) {
		char dev[32];
		snprintf(dev, sizeof(dev), "/dev/wskbd%d", i);
		libinput_path_add_device(srv->libinput, dev);
		snprintf(dev, sizeof(dev), "/dev/wsmouse%d", i);
		libinput_path_add_device(srv->libinput, dev);
	}
#else
	srv->udev = udev_new();
	if (!srv->udev) return false;

	srv->libinput = libinput_udev_create_context(&libinput_impl, srv, srv->udev);
	if (!srv->libinput) return false;

	if (libinput_udev_assign_seat(srv->libinput, "seat0") < 0) return false;
#endif

	/* center the init cursor pos on the first available output */
	if (!wl_list_empty(&srv->outputs)) {
		struct wls_output *first = wl_container_of(srv->outputs.next, first, link);
		srv->cursor_x = first->x + first->width / 2.0;
		srv->cursor_y = first->y + first->height / 2.0;
	}

	int li_fd = libinput_get_fd(srv->libinput);
	srv->input_event = wl_event_loop_add_fd(srv->loop, li_fd, WL_EVENT_READABLE,
						on_libinput_readable, srv);
	return srv->input_event != NULL;
}

EXPORT void wls_input_suspend(struct wls_server *srv) {
	if (srv->libinput) {
		libinput_suspend(srv->libinput);
	}
}

EXPORT void wls_input_resume(struct wls_server *srv) {
	if (srv->libinput) {
		libinput_resume(srv->libinput);
	}
}

EXPORT void wls_input_finish(struct wls_server *srv) {
	if (srv->input_event) wl_event_source_remove(srv->input_event);
	if (srv->libinput) libinput_unref(srv->libinput);
#ifndef __OpenBSD__
	if (srv->udev) udev_unref(srv->udev);
#endif
}
