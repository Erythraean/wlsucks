#define _POSIX_C_SOURCE 200809L

#include <stdbool.h>
#include <stdlib.h>
#include <string.h>

#include "util.h"

#ifndef WLS_HAS_XWAYLAND

EXPORT bool wls_xwayland_init(struct wls_server *srv, struct wls_xwayland *xw) {
	(void)srv;
	if (xw) {
		memset(xw, 0, sizeof(*xw));
		xw->x_fd = -1;
		xw->wm_fd = -1;
		xw->pid = -1;
	}
	return false;
}

EXPORT void wls_xwayland_finish(struct wls_xwayland *xw) {
	(void)xw;
}

EXPORT void wls_xwayland_configure(struct wls_xwayland *xw, struct wls_view *view,
				   int32_t x, int32_t y, int32_t w, int32_t h) {
	(void)xw;
	(void)view;
	(void)x;
	(void)y;
	(void)w;
	(void)h;
}

EXPORT void wls_xwayland_close(struct wls_xwayland *xw, struct wls_view *view) {
	(void)xw;
	(void)view;
}

#else /* WLS_HAS_XWAYLAND */

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>
#include <wayland-server-protocol.h>
#include <xcb/xcb.h>

struct pending_xwin {
	struct wl_list link;
	xcb_window_t win;
	uint32_t surface_id;
	int32_t x, y, width, height;
	bool override_redirect;
	char *title;
	char *app_id;
};

static xcb_atom_t intern_atom(xcb_connection_t *conn, const char *name) {
	xcb_intern_atom_cookie_t cookie = xcb_intern_atom(conn, 0, (uint16_t)strlen(name), name);
	xcb_intern_atom_reply_t *reply = xcb_intern_atom_reply(conn, cookie, NULL);
	if (!reply) return XCB_ATOM_NONE;
	xcb_atom_t atom = reply->atom;
	free(reply);
	return atom;
}

static char *read_window_text_prop(xcb_connection_t *conn, xcb_window_t win,
				   xcb_atom_t prop, xcb_atom_t type) {
	xcb_get_property_cookie_t cookie = xcb_get_property(conn, 0, win, prop, type, 0, 256);
	xcb_get_property_reply_t *reply = xcb_get_property_reply(conn, cookie, NULL);
	if (!reply) return NULL;

	int len = xcb_get_property_value_length(reply);
	if (len <= 0) {
		free(reply);
		return NULL;
	}

	char *out = malloc((size_t)len + 1);
	if (out) {
		memcpy(out, xcb_get_property_value(reply), (size_t)len);
		out[len] = '\0';
	}
	free(reply);
	return out;
}

static void refresh_window_metadata(struct wls_xwayland *xw, struct pending_xwin *item) {
	char *title = read_window_text_prop(xw->conn, item->win, xw->atom_net_wm_name, xw->atom_utf8_string);
	if (!title) {
		title = read_window_text_prop(xw->conn, item->win, XCB_ATOM_WM_NAME, XCB_ATOM_STRING);
	}
	if (title) {
		free(item->title);
		item->title = title;
	}

	char *wm_class = read_window_text_prop(xw->conn, item->win, XCB_ATOM_WM_CLASS, XCB_ATOM_STRING);
	if (wm_class) {
		free(item->app_id);
		item->app_id = wm_class;
	}
}

static struct wls_view *find_xwayland_view(struct wls_xwayland *xw, xcb_window_t win) {
	struct wls_view *view;
	wl_list_for_each(view, &xw->srv->views, link) {
		if (view->type == WLS_VIEW_XWAYLAND && view->x11_window == win) {
			return view;
		}
	}
	return NULL;
}

static struct pending_xwin *find_pending_xwin(struct wls_xwayland *xw, xcb_window_t win) {
	struct pending_xwin *item;
	wl_list_for_each(item, &xw->pending_xwins, link) {
		if (item->win == win) return item;
	}
	return NULL;
}

static void free_pending_xwin(struct pending_xwin *item) {
	wl_list_remove(&item->link);
	free(item->title);
	free(item->app_id);
	free(item);
}

static void xwayland_surface_commit(struct wls_surface *surf) {
	struct wls_view *view = surf->view;
	if (!view) return;

	if (surf->has_buffer && !view->mapped) {
		view->mapped = true;
		if (view->width <= 0) view->width = surf->width;
		if (view->height <= 0) view->height = surf->height;
		wl_list_insert(&view->srv->views, &view->link);

		if (view->srv->cb.view_map) {
			view->srv->cb.view_map(view->srv, view);
		}
	} else if (!surf->has_buffer && view->mapped) {
		view->mapped = false;
		wl_list_remove(&view->link);
		if (view->srv->cb.view_unmap) {
			view->srv->cb.view_unmap(view->srv, view);
		}
	}
}

static void bind_xwin_to_surface(struct wls_xwayland *xw, struct pending_xwin *item) {
	if (!xw->client || item->surface_id == 0) return;

	struct wl_resource *surf_res = wl_client_get_object(xw->client, item->surface_id);
	if (!surf_res) return;

	struct wls_surface *surf = wl_resource_get_user_data(surf_res);
	if (!surf || surf->view) return;

	struct wls_view *view = calloc(1, sizeof(*view));
	if (!view) return;

	view->srv = xw->srv;
	view->type = WLS_VIEW_XWAYLAND;
	view->surface = surf;
	view->x = item->x;
	view->y = item->y;
	view->width = item->width > 0 ? item->width : 640;
	view->height = item->height > 0 ? item->height : 480;
	view->x11_window = item->win;
	view->title = item->title;
	view->app_id = item->app_id;

	item->title = NULL;
	item->app_id = NULL;

	surf->view = view;
	surf->commit_notify = xwayland_surface_commit;
	free_pending_xwin(item);

	if (surf->has_buffer) {
		xwayland_surface_commit(surf);
	}
}

static void handle_x11_create_notify(struct wls_xwayland *xw, xcb_create_notify_event_t *ev) {
	if (ev->parent != xw->screen->root) return;

	struct pending_xwin *item = calloc(1, sizeof(*item));
	if (!item) return;

	item->win = ev->window;
	item->x = ev->x;
	item->y = ev->y;
	item->width = ev->width;
	item->height = ev->height;
	item->override_redirect = ev->override_redirect != 0;
	wl_list_insert(&xw->pending_xwins, &item->link);

	uint32_t mask = XCB_EVENT_MASK_PROPERTY_CHANGE | XCB_EVENT_MASK_STRUCTURE_NOTIFY;
	xcb_change_window_attributes(xw->conn, ev->window, XCB_CW_EVENT_MASK, &mask);
}

static void handle_x11_map_request(struct wls_xwayland *xw, xcb_map_request_event_t *ev) {
	xcb_map_window(xw->conn, ev->window);
	struct pending_xwin *item = find_pending_xwin(xw, ev->window);
	if (item) {
		refresh_window_metadata(xw, item);
		bind_xwin_to_surface(xw, item);
	}
}

static void handle_x11_configure_request(struct wls_xwayland *xw,
					 xcb_configure_request_event_t *ev) {
	uint32_t vals[5];
	uint16_t mask = 0;
	int idx = 0;

	if (ev->value_mask & XCB_CONFIG_WINDOW_X) {
		mask |= XCB_CONFIG_WINDOW_X;
		vals[idx++] = (uint32_t)ev->x;
	}
	if (ev->value_mask & XCB_CONFIG_WINDOW_Y) {
		mask |= XCB_CONFIG_WINDOW_Y;
		vals[idx++] = (uint32_t)ev->y;
	}
	if (ev->value_mask & XCB_CONFIG_WINDOW_WIDTH) {
		mask |= XCB_CONFIG_WINDOW_WIDTH;
		vals[idx++] = ev->width;
	}
	if (ev->value_mask & XCB_CONFIG_WINDOW_HEIGHT) {
		mask |= XCB_CONFIG_WINDOW_HEIGHT;
		vals[idx++] = ev->height;
	}
	if (ev->value_mask & XCB_CONFIG_WINDOW_BORDER_WIDTH) {
		mask |= XCB_CONFIG_WINDOW_BORDER_WIDTH;
		vals[idx++] = 0;
	}

	if (mask) {
		xcb_configure_window(xw->conn, ev->window, mask, vals);
	}
}

static void handle_x11_property_notify(struct wls_xwayland *xw, xcb_property_notify_event_t *ev) {
	struct pending_xwin *item = find_pending_xwin(xw, ev->window);
	if (item) {
		refresh_window_metadata(xw, item);
		return;
	}

	struct wls_view *view = find_xwayland_view(xw, ev->window);
	if (!view) return;

	if (ev->atom == xw->atom_net_wm_name || ev->atom == XCB_ATOM_WM_NAME) {
		char *title = read_window_text_prop(xw->conn, ev->window,
						    xw->atom_net_wm_name, xw->atom_utf8_string);
		if (!title) {
			title = read_window_text_prop(xw->conn, ev->window,
						      XCB_ATOM_WM_NAME, XCB_ATOM_STRING);
		}
		if (title) {
			free(view->title);
			view->title = title;
		}
	}
}

static void handle_x11_client_message(struct wls_xwayland *xw, xcb_client_message_event_t *ev) {
	if (ev->type != xw->atom_wl_surface_id) return;

	struct pending_xwin *item = find_pending_xwin(xw, ev->window);
	if (!item) return;

	item->surface_id = ev->data.data32[0];
	refresh_window_metadata(xw, item);
	bind_xwin_to_surface(xw, item);
}

static void handle_x11_unmap_or_destroy(struct wls_xwayland *xw, xcb_window_t win) {
	struct pending_xwin *item = find_pending_xwin(xw, win);
	if (item) {
		free_pending_xwin(item);
		return;
	}

	struct wls_view *view = find_xwayland_view(xw, win);
	if (!view) return;

	if (view->mapped) {
		view->mapped = false;
		wl_list_remove(&view->link);
		if (xw->srv->cb.view_unmap) {
			xw->srv->cb.view_unmap(xw->srv, view);
		}
	}
	if (view->surface) {
		view->surface->view = NULL;
		view->surface->commit_notify = NULL;
	}
	free(view->title);
	free(view->app_id);
	free(view);
}

static int on_wm_events(int fd, uint32_t mask, void *data) {
	(void)fd;
	struct wls_xwayland *xw = data;

	if (mask & (WL_EVENT_ERROR | WL_EVENT_HANGUP)) {
		if (xw->wm_event) {
			wl_event_source_remove(xw->wm_event);
			xw->wm_event = NULL;
		}
		return 0;
	}

	xcb_generic_event_t *ev;
	while ((ev = xcb_poll_for_event(xw->conn)) != NULL) {
		uint8_t type = ev->response_type & ~0x80;
		switch (type) {
		case XCB_CREATE_NOTIFY:
			handle_x11_create_notify(xw, (xcb_create_notify_event_t *)ev);
			break;
		case XCB_MAP_REQUEST:
			handle_x11_map_request(xw, (xcb_map_request_event_t *)ev);
			break;
		case XCB_CONFIGURE_REQUEST:
			handle_x11_configure_request(xw, (xcb_configure_request_event_t *)ev);
			break;
		case XCB_PROPERTY_NOTIFY:
			handle_x11_property_notify(xw, (xcb_property_notify_event_t *)ev);
			break;
		case XCB_CLIENT_MESSAGE:
			handle_x11_client_message(xw, (xcb_client_message_event_t *)ev);
			break;
		case XCB_UNMAP_NOTIFY:
			handle_x11_unmap_or_destroy(xw, ((xcb_unmap_notify_event_t *)ev)->window);
			break;
		case XCB_DESTROY_NOTIFY:
			handle_x11_unmap_or_destroy(xw, ((xcb_destroy_notify_event_t *)ev)->window);
			break;
		default:
			break;
		}
		free(ev);
	}
	xcb_flush(xw->conn);
	return 0;
}

static void connect_x11_wm(struct wls_xwayland *xw) {
	xw->conn = xcb_connect_to_fd(xw->wm_fd, NULL);
	if (xcb_connection_has_error(xw->conn)) {
		return;
	}

	const xcb_setup_t *setup = xcb_get_setup(xw->conn);
	xw->screen = xcb_setup_roots_iterator(setup).data;

	xw->atom_wl_surface_id = intern_atom(xw->conn, "WL_SURFACE_ID");
	xw->atom_wm_protocols = intern_atom(xw->conn, "WM_PROTOCOLS");
	xw->atom_wm_delete_window = intern_atom(xw->conn, "WM_DELETE_WINDOW");
	xw->atom_net_wm_name = intern_atom(xw->conn, "_NET_WM_NAME");
	xw->atom_utf8_string = intern_atom(xw->conn, "UTF8_STRING");

	uint32_t mask = XCB_EVENT_MASK_SUBSTRUCTURE_REDIRECT |
			XCB_EVENT_MASK_SUBSTRUCTURE_NOTIFY |
			XCB_EVENT_MASK_PROPERTY_CHANGE;
	xcb_change_window_attributes(xw->conn, xw->screen->root, XCB_CW_EVENT_MASK, &mask);

	int xcb_fd = xcb_get_file_descriptor(xw->conn);
	xw->wm_event = wl_event_loop_add_fd(xw->srv->loop, xcb_fd, WL_EVENT_READABLE,
					    on_wm_events, xw);
	xcb_flush(xw->conn);
}

static int on_x11_client_connect(int fd, uint32_t mask, void *data) {
	(void)mask;
	struct wls_xwayland *xw = data;

	int client_fd = accept(fd, NULL, NULL);
	if (client_fd >= 0) {
		close(client_fd);
	}

	if (xw->pid > 0) {
		return 0;
	}

	int wl_pair[2], wm_pair[2];
	if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, wl_pair) < 0) {
		return 0;
	}
	if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, wm_pair) < 0) {
		close(wl_pair[0]);
		close(wl_pair[1]);
		return 0;
	}

	xw->client = wl_client_create(xw->srv->display, wl_pair[0]);
	xw->wm_fd = wm_pair[0];

	pid_t pid = fork();
	if (pid == 0) {
		fcntl(wl_pair[1], F_SETFD, 0);
		fcntl(wm_pair[1], F_SETFD, 0);
		fcntl(xw->x_fd, F_SETFD, 0);

		char wl_fd_str[16], wm_fd_str[16], listen_fd_str[16];
		snprintf(wl_fd_str, sizeof(wl_fd_str), "%d", wl_pair[1]);
		snprintf(wm_fd_str, sizeof(wm_fd_str), "%d", wm_pair[1]);
		snprintf(listen_fd_str, sizeof(listen_fd_str), "%d", xw->x_fd);

		setenv("WAYLAND_SOCKET", wl_fd_str, 1);
		execlp("Xwayland", "Xwayland", xw->display_name,
		       "-rootless", "-terminate",
		       "-listenfd", listen_fd_str,
		       "-wm", wm_fd_str,
		       (char *)NULL);
		_exit(127);
	}

	close(wl_pair[1]);
	close(wm_pair[1]);

	if (pid < 0) {
		close(wm_pair[0]);
		xw->wm_fd = -1;
		return 0;
	}

	xw->pid = pid;
	connect_x11_wm(xw);
	return 0;
}

static bool bind_x11_display_socket(struct wls_xwayland *xw) {
	mkdir("/tmp/.X11-unix", 01777);

	for (int disp = 0; disp < 32; disp++) {
		char lock_path[64];
		snprintf(lock_path, sizeof(lock_path), "/tmp/.X%d-lock", disp);

		int lock_fd = open(lock_path, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0444);
		if (lock_fd < 0) continue;

		char pid_str[16];
		snprintf(pid_str, sizeof(pid_str), "%10d\n", (int)getpid());
		ssize_t ignored = write(lock_fd, pid_str, 11);
		(void)ignored;
		close(lock_fd);

		int sock = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
		if (sock < 0) {
			unlink(lock_path);
			continue;
		}

		struct sockaddr_un addr = { .sun_family = AF_UNIX };
		snprintf(addr.sun_path, sizeof(addr.sun_path), "/tmp/.X11-unix/X%d", disp);
		unlink(addr.sun_path);

		if (bind(sock, (struct sockaddr *)&addr, sizeof(addr)) == 0 &&
		    listen(sock, 8) == 0) {
			xw->display_num = disp;
			xw->x_fd = sock;
			snprintf(xw->display_name, sizeof(xw->display_name), ":%d", disp);
			return true;
		}

		close(sock);
		unlink(lock_path);
	}
	return false;
}

EXPORT bool wls_xwayland_init(struct wls_server *srv, struct wls_xwayland *xw) {
	memset(xw, 0, sizeof(*xw));
	xw->srv = srv;
	xw->x_fd = -1;
	xw->wm_fd = -1;
	xw->pid = -1;
	wl_list_init(&xw->pending_xwins);

	if (!bind_x11_display_socket(xw)) {
		return false;
	}

	xw->x_event = wl_event_loop_add_fd(srv->loop, xw->x_fd, WL_EVENT_READABLE,
					   on_x11_client_connect, xw);
	if (!xw->x_event) {
		wls_xwayland_finish(xw);
		return false;
	}

	setenv("DISPLAY", xw->display_name, 1);
	return true;
}

EXPORT void wls_xwayland_configure(struct wls_xwayland *xw, struct wls_view *view,
				   int32_t x, int32_t y, int32_t w, int32_t h) {
	if (!xw || !xw->conn || !view || view->type != WLS_VIEW_XWAYLAND) return;

	uint32_t vals[4] = { (uint32_t)x, (uint32_t)y, (uint32_t)w, (uint32_t)h };
	xcb_configure_window(xw->conn, view->x11_window,
			     XCB_CONFIG_WINDOW_X | XCB_CONFIG_WINDOW_Y |
			     XCB_CONFIG_WINDOW_WIDTH | XCB_CONFIG_WINDOW_HEIGHT,
			     vals);
	xcb_flush(xw->conn);
}

EXPORT void wls_xwayland_close(struct wls_xwayland *xw, struct wls_view *view) {
	if (!xw || !xw->conn || !view || view->type != WLS_VIEW_XWAYLAND) return;

	xcb_client_message_event_t msg = {
		.response_type = XCB_CLIENT_MESSAGE,
		.format = 32,
		.window = view->x11_window,
		.type = xw->atom_wm_protocols,
		.data.data32 = { xw->atom_wm_delete_window, XCB_CURRENT_TIME },
	};
	xcb_send_event(xw->conn, 0, view->x11_window, XCB_EVENT_MASK_NO_EVENT,
		       (const char *)&msg);
	xcb_flush(xw->conn);
}

EXPORT void wls_xwayland_finish(struct wls_xwayland *xw) {
	if (!xw) return;

	struct pending_xwin *item, *tmp;
	wl_list_for_each_safe(item, tmp, &xw->pending_xwins, link) {
		free_pending_xwin(item);
	}

	if (xw->wm_event) {
		wl_event_source_remove(xw->wm_event);
	}
	if (xw->x_event) {
		wl_event_source_remove(xw->x_event);
	}
	if (xw->conn) {
		xcb_disconnect(xw->conn);
	}
	if (xw->pid > 0) {
		kill(xw->pid, SIGTERM);
	}
	if (xw->x_fd >= 0) {
		close(xw->x_fd);
		char path[64];
		snprintf(path, sizeof(path), "/tmp/.X11-unix/X%d", xw->display_num);
		unlink(path);
		snprintf(path, sizeof(path), "/tmp/.X%d-lock", xw->display_num);
		unlink(path);
	}
}

#endif /* WLS_HAS_XWAYLAND */
