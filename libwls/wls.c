#include <errno.h>
#include <libseat.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wayland-server-core.h>
#include <xkbcommon/xkbcommon.h>

#include "util.h"

static void seat_handle_enable(struct libseat *seat, void *user_data) {
	(void)seat;
	struct wls_server *server = user_data;
	server->session_active = true;

	/* Reset XKB state on VT re-entry to clear any keys held before switching */
	if (server->xkb_state && server->xkb_keymap) {
		xkb_state_unref(server->xkb_state);
		server->xkb_state = xkb_state_new(server->xkb_keymap);
	}

	wls_input_resume(server);
	wls_drm_resume(server);

	if (server->cb.session_active) {
		server->cb.session_active(server, true);
	}
}

static void seat_handle_disable(struct libseat *seat, void *user_data) {
	struct wls_server *server = user_data;
	server->session_active = false;

	wls_input_suspend(server);

	if (server->cb.session_active) {
		server->cb.session_active(server, false);
	}
	libseat_disable_seat(seat);
}

static const struct libseat_seat_listener seat_listener = {
	.enable_seat = seat_handle_enable,
	.disable_seat = seat_handle_disable,
};

static int on_seat_readable(int fd, uint32_t mask, void *user_data) {
	(void)fd;
	(void)mask;
	struct wls_server *server = user_data;

	if (libseat_dispatch(server->seat, 0) < 0) {
		perror("libseat_dispatch");
	}
	return 0;
}

EXPORT bool wls_server_init(struct wls_server *server, const struct wls_callbacks *callbacks,
			    void *user_data) {
	memset(server, 0, sizeof(*server));
	if (callbacks) {
		server->cb = *callbacks;
	}
	server->user_data = user_data;
#ifdef WLS_BACKEND_FBDEV
	server->fb_fd = -1;
	server->fb_dev_id = -1;
#else
	server->drm_fd = -1;
#endif

	wl_list_init(&server->outputs);
	wl_list_init(&server->views);

	server->display = wl_display_create();
	if (!server->display) {
		return false;
	}

	server->loop = wl_display_get_event_loop(server->display);
	if (wl_display_init_shm(server->display) < 0) {
		goto fail_display;
	}

	server->seat = libseat_open_seat(&seat_listener, server);
	if (!server->seat) {
		goto fail_display;
	}

	int seat_fd = libseat_get_fd(server->seat);
	server->seat_event = wl_event_loop_add_fd(server->loop, seat_fd, WL_EVENT_READABLE,
						  on_seat_readable, server);
	if (!server->seat_event) {
		goto fail_seat;
	}

	/* Block until libseat confirms initial session activation */
	while (!server->session_active) {
		if (libseat_dispatch(server->seat, -1) < 0) {
			goto fail_event;
		}
	}

	server->socket_name = wl_display_add_socket_auto(server->display);
	if (!server->socket_name) {
		goto fail_event;
	}

	setenv("WAYLAND_DISPLAY", server->socket_name, 1);
	setenv("XDG_SESSION_TYPE", "wayland", 1);
	setenv("XDG_CURRENT_DESKTOP", "wlsucks", 1);
	setenv("XDG_SESSION_DESKTOP", "wlsucks", 1);
	setenv("DESKTOP_SESSION", "wlsucks", 1);
	return true;

fail_event:
	wl_event_source_remove(server->seat_event);
fail_seat:
	libseat_close_seat(server->seat);
fail_display:
	wl_display_destroy(server->display);
	return false;
}

EXPORT void wls_server_run(struct wls_server *server) {
	wl_display_run(server->display);
}

EXPORT void wls_server_terminate(struct wls_server *server) {
	wl_display_terminate(server->display);
}

EXPORT bool wls_server_switch_vt(struct wls_server *server, int target_vt) {
	if (!server->seat || target_vt < 1) {
		return false;
	}
	return libseat_switch_session(server->seat, target_vt) == 0;
}

EXPORT void wls_server_finish(struct wls_server *server) {
	if (!server) {
		return;
	}

	if (server->xkb_state) {
		xkb_state_unref(server->xkb_state);
	}
	if (server->xkb_keymap) {
		xkb_keymap_unref(server->xkb_keymap);
	}
	if (server->xkb_ctx) {
		xkb_context_unref(server->xkb_ctx);
	}
	if (server->seat_event) {
		wl_event_source_remove(server->seat_event);
	}
	if (server->seat) {
		libseat_close_seat(server->seat);
	}
	if (server->display) {
		wl_display_destroy(server->display);
	}
}

