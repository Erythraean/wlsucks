#ifndef WLS_H
#define WLS_H

#ifndef WLS_BACKEND_FBDEV
#include <EGL/egl.h>
#include <GLES2/gl2.h>
#include <gbm.h>
#endif
#include <pixman.h>
#include <stdbool.h>
#include <stdint.h>
#include <sys/types.h>
#include <wayland-server-core.h>
#include <wayland-server-protocol.h>
#ifdef WLS_HAS_XWAYLAND
#include <xcb/xcb.h>
#endif
#ifndef WLS_BACKEND_FBDEV
#include <xf86drmMode.h>
#endif
#include <xkbcommon/xkbcommon.h>

#ifdef __cplusplus
extern "C" {
#endif

#define WLS_DMABUF_MAX_PLANES 4
#define WLS_MAX_MIME_TYPES 32

struct libinput;
#ifndef __OpenBSD__
struct udev;
#endif
struct wls_output;
struct wls_pointer_constraint;
struct wls_seat;
struct wls_server;
struct wls_surface;
struct wls_texture;
struct wls_view;

enum wls_view_type {
	WLS_VIEW_XDG,
	WLS_VIEW_LAYER,
	WLS_VIEW_XWAYLAND,
};

enum wls_layer {
	WLS_LAYER_BACKGROUND = 0,
	WLS_LAYER_BOTTOM     = 1,
	WLS_LAYER_TOP        = 2,
	WLS_LAYER_OVERLAY    = 3,
};

enum wls_mod {
	WLS_MOD_SHIFT = 1 << 0,
	WLS_MOD_CTRL  = 1 << 1,
	WLS_MOD_ALT   = 1 << 2,
	WLS_MOD_LOGO  = 1 << 3,
};

struct wls_box {
	int32_t x, y;
	int32_t width, height;
};

struct wls_callbacks {
	void (*output_add)(struct wls_server *srv, struct wls_output *out);
	void (*output_remove)(struct wls_server *srv, struct wls_output *out);
	void (*output_frame)(struct wls_server *srv, struct wls_output *out);

	void (*view_map)(struct wls_server *srv, struct wls_view *v);
	void (*view_unmap)(struct wls_server *srv, struct wls_view *v);
	void (*view_destroy)(struct wls_server *srv, struct wls_view *v);
	void (*view_request_move)(struct wls_server *srv, struct wls_view *v, uint32_t ser);
	void (*view_request_resize)(struct wls_server *srv, struct wls_view *v,
				    uint32_t edges, uint32_t ser);
	void (*view_request_fullscreen)(struct wls_server *srv, struct wls_view *v, bool fullscreen);

	void (*key_event)(struct wls_server *srv, uint32_t ms, uint32_t kc,
			  xkb_keysym_t sym, uint32_t mods, bool dn);
	void (*pointer_motion)(struct wls_server *srv, uint32_t ms, double dx, double dy);
	void (*pointer_relative_motion)(struct wls_server *srv, uint64_t usec,
					double dx, double dy, double udx, double udy);
	void (*pointer_button)(struct wls_server *srv, uint32_t ms, uint32_t btn, bool dn);
	void (*pointer_axis)(struct wls_server *srv, uint32_t ms, uint32_t ax, double val);

	void (*session_active)(struct wls_server *srv, bool active);
};

struct wls_server {
	struct wl_display *display;
	struct wl_event_loop *loop;
	const char *socket_name;

	struct libseat *seat;
	struct wls_seat *seat_obj;
	struct wl_event_source *seat_event;
	bool session_active;

#ifdef WLS_BACKEND_FBDEV
	int fb_fd;
	int fb_dev_id;
#else
	int drm_fd;
	int drm_dev_id;
	struct wl_event_source *drm_event;
	struct gbm_device *gbm;
	EGLDisplay egl_dpy;
	EGLConfig egl_cfg;
	EGLContext egl_ctx;
#endif

#ifndef __OpenBSD__
	struct udev *udev;
#endif
	struct libinput *libinput;
	struct wl_event_source *input_event;
	struct xkb_context *xkb_ctx;
	struct xkb_keymap *xkb_keymap;
	struct xkb_state *xkb_state;
	double cursor_x, cursor_y;

	struct wl_list outputs;
	struct wl_list views;

	struct wls_callbacks cb;
	void *user_data;
};

bool wls_server_init(struct wls_server *srv, const struct wls_callbacks *cb, void *ud);
void wls_server_run(struct wls_server *srv);
void wls_server_terminate(struct wls_server *srv);
void wls_server_finish(struct wls_server *srv);
bool wls_server_switch_vt(struct wls_server *srv, int vt);

struct wls_output {
	struct wl_list link;
	struct wls_server *srv;
	struct wl_global *global;

#ifdef WLS_BACKEND_FBDEV
	uint8_t *fb_mem;
	size_t fb_size;
	uint32_t fb_stride;
	uint32_t fb_bpp;
	pixman_image_t *fb_img;
	pixman_image_t *back_img;
	struct wl_event_source *frame_timer;
#else
	uint32_t connector_id;
	uint32_t crtc_id;
	drmModeModeInfo mode;
	drmModeCrtc *saved_crtc;
#endif

	char name[32];
	int32_t x, y;
	int32_t width, height;
	int32_t refresh_mhz;
	int32_t scale;

#ifndef WLS_BACKEND_FBDEV
	struct gbm_surface *gbm_surf;
	EGLSurface egl_surf;
	struct gbm_bo *current_bo;
	struct gbm_bo *next_bo;
#endif
	bool pageflip_pending;
	bool damage;
	struct wl_event_source *idle_source;
};

bool wls_drm_init(struct wls_server *srv);
void wls_drm_finish(struct wls_server *srv);
void wls_drm_resume(struct wls_server *srv);
bool wls_output_commit(struct wls_output *out);
void wls_output_damage(struct wls_output *out);

bool wls_input_init(struct wls_server *srv);
void wls_input_suspend(struct wls_server *srv);
void wls_input_resume(struct wls_server *srv);
void wls_input_finish(struct wls_server *srv);

struct wls_texture {
#ifdef WLS_BACKEND_FBDEV
	pixman_image_t *img;
	uint32_t *pixels;
#else
	GLuint id;
#endif
	int32_t width, height;
	bool has_alpha;
	bool external;
};

struct wls_renderer {
#ifdef WLS_BACKEND_FBDEV
	struct wls_output *target;
	pixman_region32_t clip;
	bool has_clip;
#else
	GLuint prog;
	GLint attr_pos;
	GLint attr_uv;
	GLint unif_proj;
	GLint unif_tex;
	GLint unif_color;
	GLint unif_mode;
#endif
};

bool wls_renderer_init(struct wls_server *srv, struct wls_renderer *r);
void wls_renderer_finish(struct wls_server *srv, struct wls_renderer *r);

void wls_render_begin(struct wls_renderer *r, struct wls_output *out);
void wls_render_clear(float cr, float cg, float cb, float ca);
void wls_render_rect(struct wls_renderer *r, struct wls_box box, const float rgba[4]);
void wls_render_texture(struct wls_renderer *r, struct wls_texture *tex,
			struct wls_box dst, float alpha);
void wls_render_scissor(struct wls_output *out, const struct wls_box *box);

bool wls_texture_from_shm(struct wls_texture *tex, struct wl_shm_buffer *shm);
void wls_texture_destroy(struct wls_texture *tex);

/* Wayland surface & subsurface state */
struct wls_surface_state {
	struct wl_resource *buffer;
	int32_t dx, dy;
	bool buffer_attached;
	bool input_region_set;
	bool has_input_region;
	pixman_region32_t input_region;
	pixman_region32_t damage;
	struct wl_list frame_callbacks;
};

struct wls_surface {
	struct wls_server *srv;
	struct wl_resource *resource;

	struct wls_texture tex;
	bool has_buffer;
	int32_t width, height;
	bool has_input_region;
	pixman_region32_t input_region;

	struct wls_surface *parent;
	struct wl_list subsurfaces;
	struct wl_list sub_link;
	int32_t sub_x, sub_y;

	struct wls_view *view;
	void (*commit_notify)(struct wls_surface *s);

	struct wls_surface_state current;
	struct wls_surface_state pending;
};

bool wls_compositor_init(struct wls_server *srv);
void wls_surface_send_frame_done(struct wls_surface *s, uint32_t ms);
bool wls_surface_accepts_input(struct wls_surface *s, double sx, double sy);

struct wls_seat {
	struct wls_server *srv;
	struct wl_global *global;
	struct wl_global *rel_ptr_global;
	struct wl_global *constraints_global;

	struct wl_list keyboards;
	struct wl_list pointers;
	struct wl_list rel_pointers;
	struct wl_list pointer_constraints;

	struct wls_surface *keyboard_focus;
	struct wls_surface *pointer_focus;
	double focus_sx, focus_sy;

	struct wls_surface *cursor_surface;
	int32_t cursor_hot_x, cursor_hot_y;

	struct wls_pointer_constraint *active_constraint;
};

bool wls_seat_init(struct wls_server *srv, struct wls_seat *seat);
void wls_seat_finish(struct wls_seat *seat);

void wls_seat_set_keyboard_focus(struct wls_seat *seat, struct wls_surface *s);
void wls_seat_set_pointer_focus(struct wls_seat *seat, struct wls_surface *s,
				double sx, double sy);

void wls_seat_notify_key(struct wls_seat *seat, uint32_t ms, uint32_t kc, bool dn);
void wls_seat_notify_modifiers(struct wls_seat *seat);
void wls_seat_notify_motion(struct wls_seat *seat, uint32_t ms, double sx, double sy);
void wls_seat_notify_relative_motion(struct wls_seat *seat, uint64_t usec,
				     double dx, double dy, double udx, double udy);
void wls_seat_notify_button(struct wls_seat *seat, uint32_t ms, uint32_t btn, bool dn);
void wls_seat_notify_axis(struct wls_seat *seat, uint32_t ms, uint32_t ax, double v);

bool wls_seat_is_pointer_locked(struct wls_seat *seat);

struct wls_dmabuf {
	struct wl_resource *resource;
	int32_t width, height;
	uint32_t format;
	uint32_t flags;
	int num_planes;
	int fds[WLS_DMABUF_MAX_PLANES];
	uint32_t offsets[WLS_DMABUF_MAX_PLANES];
	uint32_t strides[WLS_DMABUF_MAX_PLANES];
	uint64_t modifiers[WLS_DMABUF_MAX_PLANES];
};

bool wls_dmabuf_init(struct wls_server *srv);
struct wls_dmabuf *wls_dmabuf_get(struct wl_resource *res);
bool wls_texture_from_dmabuf(struct wls_texture *tex, struct wls_server *srv,
			     struct wls_dmabuf *db);

/* clipboard and wlr-data-control */
struct wls_data_source {
	struct wl_resource *resource;
	struct wls_clipboard *clip;
	struct wl_list offers;
	bool is_control;
	char *mimes[WLS_MAX_MIME_TYPES];
	int num_mimes;
	void (*send_cb)(struct wls_data_source *src, const char *mime, int32_t fd);
	void (*cancel_cb)(struct wls_data_source *src);
};

struct wls_clipboard {
	struct wls_server *srv;
	struct wls_seat *seat;
	struct wls_data_source *current;
	struct wl_list devices;
	struct wl_list control_devices;
};

bool wls_clipboard_init(struct wls_server *srv, struct wls_seat *seat,
			struct wls_clipboard *clip);
void wls_clipboard_set_selection(struct wls_clipboard *clip, struct wls_data_source *src);

struct wls_view {
	struct wl_list link;
	struct wls_server *srv;
	struct wls_surface *surface;

	enum wls_view_type type;
	bool mapped;
	bool resizing;
	bool fullscreen;

	int32_t x, y;
	int32_t geo_x, geo_y, geo_w, geo_h;
	int32_t pending_geo_x, pending_geo_y, pending_geo_w, pending_geo_h;
	bool has_pending_geo;
	int32_t width, height;

	char *title;
	char *app_id;

	enum wls_layer layer;
	uint32_t anchor;
	int32_t exclusive_zone;
	int32_t margin_top, margin_right, margin_bottom, margin_left;
	uint32_t keyboard_interactive;
	struct wls_output *output;

	struct wl_resource *xdg_surface;
	struct wl_resource *xdg_toplevel;
	struct wl_resource *layer_surface;
	uint32_t pending_serial;
	uint32_t x11_window;

	void *user_data;
};

bool wls_xdg_shell_init(struct wls_server *srv);
bool wls_decoration_init(struct wls_server *srv);
bool wls_layer_shell_init(struct wls_server *srv);

void wls_view_configure(struct wls_view *v, int32_t w, int32_t h, bool active);
void wls_view_close(struct wls_view *v);

struct wls_session_lock {
	bool locked;
	struct wls_surface *lock_surface;
};

bool wls_proto_init(struct wls_server *srv, struct wls_session_lock *lock);
void wls_screencopy_capture_output(struct wls_output *out);

struct wls_xwayland {
	struct wls_server *srv;
	pid_t pid;
	int display_num;
	char display_name[16];

	int x_fd;
	int wm_fd;
	struct wl_event_source *x_event;
	struct wl_event_source *wm_event;

#ifdef WLS_HAS_XWAYLAND
	xcb_connection_t *conn;
	xcb_screen_t *screen;
	xcb_atom_t atom_wl_surface_id;
	xcb_atom_t atom_wm_protocols;
	xcb_atom_t atom_wm_delete_window;
	xcb_atom_t atom_net_wm_name;
	xcb_atom_t atom_utf8_string;
#endif
	struct wl_client *client;
	struct wl_list pending_xwins;
};

bool wls_xwayland_init(struct wls_server *srv, struct wls_xwayland *xw);
void wls_xwayland_finish(struct wls_xwayland *xw);

void wls_xwayland_configure(struct wls_xwayland *xw, struct wls_view *v,
			    int32_t x, int32_t y, int32_t w, int32_t h);
void wls_xwayland_close(struct wls_xwayland *xw, struct wls_view *v);

#ifdef __cplusplus
}
#endif

#endif /* WLS_H */

