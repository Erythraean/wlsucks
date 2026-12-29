#define _POSIX_C_SOURCE 200809L
#ifdef __linux__
#include <linux/input-event-codes.h>
#else
#include <dev/evdev/input-event-codes.h>
#endif
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <xkbcommon/xkbcommon-keysyms.h>

#include "wlr-layer-shell-unstable-v1-protocol.h"
#include "wls.h"

/* reference compositor. i wouldn't use it if i were you */

struct compositor {
struct wls_server srv;
struct wls_renderer renderer;
struct wls_seat seat;
struct wls_clipboard clipboard;
struct wls_session_lock lock;
struct wls_xwayland xwayland;

struct wls_view *focused;
struct wls_view *grabbed;
double grab_dx, grab_dy;
};

static uint32_t now_msec(void) {
struct timespec ts;
clock_gettime(CLOCK_MONOTONIC, &ts);
return (uint32_t)(ts.tv_sec * 1000 + ts.tv_nsec / 1000000);
}

static void spawn(const char *cmd) {
if (fork() == 0) {
setsid();
execl("/bin/sh", "sh", "-c", cmd, (char *)NULL);
_exit(127);
}
}

static bool is_tiled_view(struct wls_view *v) {
return v->mapped && (v->type == WLS_VIEW_XDG || v->type == WLS_VIEW_XWAYLAND);
}

static void arrange_views(struct compositor *comp) {
if (wl_list_empty(&comp->srv.outputs)) return;
struct wls_output *out = wl_container_of(comp->srv.outputs.next, out, link);

int32_t work_x = out->x;
int32_t work_y = out->y;
int32_t work_w = out->width;
int32_t work_h = out->height;

struct wls_view *v;
wl_list_for_each(v, &comp->srv.views, link) {
if (!v->mapped || v->type != WLS_VIEW_LAYER) continue;

int32_t w = v->width > 0 ? v->width : work_w;
int32_t h = v->height > 0 ? v->height : work_h;

if ((v->anchor & ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT) &&
    (v->anchor & ZWLR_LAYER_SURFACE_V1_ANCHOR_RIGHT)) {
w = work_w - v->margin_left - v->margin_right;
}
if ((v->anchor & ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP) &&
    (v->anchor & ZWLR_LAYER_SURFACE_V1_ANCHOR_BOTTOM)) {
h = work_h - v->margin_top - v->margin_bottom;
}

v->x = work_x + (work_w - w) / 2;
v->y = work_y + (work_h - h) / 2;

if (v->anchor & ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT)   v->x = work_x + v->margin_left;
if (v->anchor & ZWLR_LAYER_SURFACE_V1_ANCHOR_RIGHT)  v->x = work_x + work_w - w - v->margin_right;
if (v->anchor & ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP)    v->y = work_y + v->margin_top;
if (v->anchor & ZWLR_LAYER_SURFACE_V1_ANCHOR_BOTTOM) v->y = work_y + work_h - h - v->margin_bottom;

wls_view_configure(v, w, h, true);

if (v->exclusive_zone > 0) {
if (v->anchor == ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP ||
    (v->anchor & ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP && !(v->anchor & ZWLR_LAYER_SURFACE_V1_ANCHOR_BOTTOM))) {
work_y += v->exclusive_zone;
work_h -= v->exclusive_zone;
} else if (v->anchor == ZWLR_LAYER_SURFACE_V1_ANCHOR_BOTTOM ||
           (v->anchor & ZWLR_LAYER_SURFACE_V1_ANCHOR_BOTTOM && !(v->anchor & ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP))) {
work_h -= v->exclusive_zone;
}
}
}

int count = 0;
wl_list_for_each(v, &comp->srv.views, link) {
if (is_tiled_view(v)) count++;
}
if (count == 0) return;

const int32_t gap = 6;
int idx = 0;
int32_t master_w = (count == 1) ? (work_w - 2 * gap) : (work_w / 2 - gap);
int32_t stack_x  = work_x + master_w + 2 * gap;
int32_t stack_w  = work_w - master_w - 3 * gap;
int32_t stack_h  = (count > 1) ? ((work_h - gap * count) / (count - 1)) : 0;

wl_list_for_each(v, &comp->srv.views, link) {
if (!is_tiled_view(v)) continue;
bool active = (v == comp->focused);

if (idx == 0) {
v->x = work_x + gap;
v->y = work_y + gap;
v->width = master_w;
v->height = work_h - 2 * gap;
} else {
v->x = stack_x;
v->y = work_y + gap + (idx - 1) * (stack_h + gap);
v->width = stack_w;
v->height = stack_h;
}

if (v->type == WLS_VIEW_XDG) {
wls_view_configure(v, v->width, v->height, active);
} else if (v->type == WLS_VIEW_XWAYLAND) {
wls_xwayland_configure(&comp->xwayland, v, v->x, v->y, v->width, v->height);
}
idx++;
}
}

static void focus_view(struct compositor *comp, struct wls_view *v) {
if (comp->focused && comp->focused != v && comp->focused->type == WLS_VIEW_XDG) {
wls_view_configure(comp->focused, comp->focused->width, comp->focused->height, false);
}
comp->focused = v;
if (v && v->surface) {
wls_seat_set_keyboard_focus(&comp->seat, v->surface);
if (v->type == WLS_VIEW_XDG) {
wls_view_configure(v, v->width, v->height, true);
}
} else {
wls_seat_set_keyboard_focus(&comp->seat, NULL);
}
}

static void render_surface_tree(struct wls_renderer *r, struct wls_surface *surf,
                                int32_t x, int32_t y) {
if (!surf) return;
if (surf->has_buffer) {
struct wls_box dst = { x, y, surf->width, surf->height };
wls_render_texture(r, &surf->tex, dst, 1.0f);
}
struct wls_surface *sub;
wl_list_for_each(sub, &surf->subsurfaces, sub_link) {
render_surface_tree(r, sub, x + sub->sub_x, y + sub->sub_y);
}
}

static void on_output_frame(struct wls_server *srv, struct wls_output *out) {
struct compositor *comp = srv->user_data;
uint32_t msec = now_msec();

wls_render_begin(&comp->renderer, out);
wls_render_clear(0.09f, 0.10f, 0.12f, 1.0f);

if (comp->lock.locked) {
if (comp->lock.lock_surface) {
render_surface_tree(&comp->renderer, comp->lock.lock_surface, 0, 0);
wls_surface_send_frame_done(comp->lock.lock_surface, msec);
}
} else {

struct wls_view *v;
wl_list_for_each(v, &srv->views, link) {
if (v->mapped && v->type == WLS_VIEW_LAYER && v->layer <= WLS_LAYER_BOTTOM) {
render_surface_tree(&comp->renderer, v->surface, v->x - out->x, v->y - out->y);
wls_surface_send_frame_done(v->surface, msec);
}
}

wl_list_for_each(v, &srv->views, link) {
if (!is_tiled_view(v)) continue;
const float border_col[4] = {
(v == comp->focused) ? 0.35f : 0.18f,
(v == comp->focused) ? 0.65f : 0.20f,
(v == comp->focused) ? 0.95f : 0.24f,
1.0f,
};
struct wls_box border = {
v->x - out->x - 2, v->y - out->y - 2,
v->width + 4, v->height + 4
};
wls_render_rect(&comp->renderer, border, border_col);
render_surface_tree(&comp->renderer, v->surface, v->x - out->x, v->y - out->y);
wls_surface_send_frame_done(v->surface, msec);
}

wl_list_for_each(v, &srv->views, link) {
if (v->mapped && v->type == WLS_VIEW_LAYER && v->layer >= WLS_LAYER_TOP) {
render_surface_tree(&comp->renderer, v->surface, v->x - out->x, v->y - out->y);
wls_surface_send_frame_done(v->surface, msec);
}
}
}

int32_t cx = (int32_t)srv->cursor_x - out->x;
int32_t cy = (int32_t)srv->cursor_y - out->y;
if (comp->seat.cursor_surface && comp->seat.cursor_surface->has_buffer) {
render_surface_tree(&comp->renderer, comp->seat.cursor_surface,
cx - comp->seat.cursor_hot_x, cy - comp->seat.cursor_hot_y);
} else {
const float white[4] = { 0.95f, 0.95f, 0.95f, 1.0f };
struct wls_box cbox = { cx, cy, 12, 12 };
wls_render_rect(&comp->renderer, cbox, white);
}

wls_screencopy_capture_output(out);
wls_output_commit(out);
}

static void on_view_map(struct wls_server *srv, struct wls_view *v) {
struct compositor *comp = srv->user_data;
arrange_views(comp);
if (v->type != WLS_VIEW_LAYER || v->keyboard_interactive) {
focus_view(comp, v);
}
}

static void on_view_unmap(struct wls_server *srv, struct wls_view *v) {
struct compositor *comp = srv->user_data;
if (comp->focused == v) {
comp->focused = NULL;
}
arrange_views(comp);
struct wls_view *next;
wl_list_for_each(next, &srv->views, link) {
if (is_tiled_view(next)) {
focus_view(comp, next);
break;
}
}
}

static void on_key_event(struct wls_server *srv, uint32_t time_msec, uint32_t keycode,
                         xkb_keysym_t sym, uint32_t mods, bool pressed) {
struct compositor *comp = srv->user_data;
if (comp->lock.locked) {
wls_seat_notify_key(&comp->seat, time_msec, keycode, pressed);
wls_seat_notify_modifiers(&comp->seat);
return;
}

if (pressed && (mods & WLS_MOD_LOGO)) {
switch (sym) {
case XKB_KEY_Escape:
wls_server_terminate(srv);
return;
case XKB_KEY_Return:
spawn("foot");
return;
case XKB_KEY_d:
spawn("fuzzel");
return;
case XKB_KEY_q:
if (comp->focused) {
if (comp->focused->type == WLS_VIEW_XWAYLAND) {
wls_xwayland_close(&comp->xwayland, comp->focused);
} else {
wls_view_close(comp->focused);
}
}
return;
default:
break;
}
}

wls_seat_notify_key(&comp->seat, time_msec, keycode, pressed);
wls_seat_notify_modifiers(&comp->seat);
}

static struct wls_view *view_at(struct wls_server *srv, double x, double y,
                                double *sx, double *sy) {
struct wls_view *v;
wl_list_for_each(v, &srv->views, link) {
if (!v->mapped) continue;
if (x >= v->x && x < v->x + v->width &&
    y >= v->y && y < v->y + v->height) {
*sx = x - v->x;
*sy = y - v->y;
return v;
}
}
return NULL;
}

static void on_pointer_motion(struct wls_server *srv, uint32_t time_msec, double dx, double dy) {
(void)dx; (void)dy;
struct compositor *comp = srv->user_data;
double sx = 0, sy = 0;
struct wls_view *v = view_at(srv, srv->cursor_x, srv->cursor_y, &sx, &sy);
if (v && v->surface) {
wls_seat_set_pointer_focus(&comp->seat, v->surface, sx, sy);
wls_seat_notify_motion(&comp->seat, time_msec, sx, sy);
} else {
wls_seat_set_pointer_focus(&comp->seat, NULL, 0, 0);
}
}

static void on_pointer_button(struct wls_server *srv, uint32_t time_msec,
                              uint32_t button, bool pressed) {
struct compositor *comp = srv->user_data;
if (pressed) {
double sx = 0, sy = 0;
struct wls_view *v = view_at(srv, srv->cursor_x, srv->cursor_y, &sx, &sy);
if (v && is_tiled_view(v)) {
focus_view(comp, v);
}
}
wls_seat_notify_button(&comp->seat, time_msec, button, pressed);
}

static void on_pointer_axis(struct wls_server *srv, uint32_t time_msec,
                            uint32_t axis, double value) {
struct compositor *comp = srv->user_data;
wls_seat_notify_axis(&comp->seat, time_msec, axis, value);
}

static void on_session_active(struct wls_server *srv, bool active) {
if (active) {
struct wls_output *out;
wl_list_for_each(out, &srv->outputs, link) {
on_output_frame(srv, out);
}
}
}

int main(void) {
signal(SIGCHLD, SIG_IGN);
signal(SIGPIPE, SIG_IGN);

struct compositor comp = {0};
const struct wls_callbacks cb = {
.output_frame   = on_output_frame,
.view_map       = on_view_map,
.view_unmap     = on_view_unmap,
.key_event      = on_key_event,
.pointer_motion = on_pointer_motion,
.pointer_button = on_pointer_button,
.pointer_axis   = on_pointer_axis,
.session_active = on_session_active,
};

if (!wls_server_init(&comp.srv, &cb, &comp)) return 1;
if (!wls_drm_init(&comp.srv)) return 1;
if (!wls_input_init(&comp.srv)) return 1;
if (!wls_renderer_init(&comp.srv, &comp.renderer)) return 1;
if (!wls_compositor_init(&comp.srv)) return 1;
if (!wls_seat_init(&comp.srv, &comp.seat)) return 1;
if (!wls_dmabuf_init(&comp.srv)) return 1;
if (!wls_clipboard_init(&comp.srv, &comp.seat, &comp.clipboard)) return 1;
if (!wls_xdg_shell_init(&comp.srv)) return 1;
if (!wls_layer_shell_init(&comp.srv)) return 1;
if (!wls_proto_init(&comp.srv, &comp.lock)) return 1;
wls_xwayland_init(&comp.srv, &comp.xwayland);

printf("wlsucks running on WAYLAND_DISPLAY=%s DISPLAY=%s\n",
comp.srv.socket_name, comp.xwayland.display_name);

struct wls_output *out;
wl_list_for_each(out, &comp.srv.outputs, link) {
on_output_frame(&comp.srv, out);
}

wls_server_run(&comp.srv);

wls_xwayland_finish(&comp.xwayland);
wls_seat_finish(&comp.seat);
wls_renderer_finish(&comp.srv, &comp.renderer);
wls_input_finish(&comp.srv);
wls_drm_finish(&comp.srv);
wls_server_finish(&comp.srv);
return 0;
}
