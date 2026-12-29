.POSIX:
.SUFFIXES: .c .o .xml -protocol.h -protocol.c

CC              = cc
PKG_CONFIG      ?= pkg-config
WAYLAND_SCANNER ?= wayland-scanner
PREFIX          ?= /usr/local
BACKEND         ?= drm

DEFAULT_PKGCONFIGDIR != case "$$(uname -s)" in FreeBSD) echo "$(PREFIX)/libdata/pkgconfig";; *) echo "$(PREFIX)/lib/pkgconfig";; esac
PKGCONFIGDIR         ?= $(DEFAULT_PKGCONFIGDIR)

BASE_PKGS != case "$$(uname -s)" in \
	OpenBSD) echo "wayland-server xkbcommon pixman-1 libseat libinput xcb";; \
	*)       echo "wayland-server xkbcommon pixman-1 libseat libinput libudev xcb";; \
esac

BACKEND_PKGS != case "$(BACKEND)" in \
	fbdev) echo "";; \
	*)     echo "libdrm gbm egl glesv2";; \
esac

BACKEND_CFLAGS != case "$(BACKEND)" in \
	fbdev) echo "-DWLS_BACKEND_FBDEV";; \
	*)     echo "";; \
esac

PKGS       = $(BASE_PKGS) $(BACKEND_PKGS)
CFLAGS     ?= -O2 -pipe
WFLAGS      = -std=c11 -D_POSIX_C_SOURCE=200809L -fvisibility=hidden -Wall -Wextra -Wpedantic \
              -Wno-unused-parameter -DWLS_HAS_XWAYLAND -Ilibwls -Iprotocols $(BACKEND_CFLAGS)
PKG_CFLAGS != $(PKG_CONFIG) --cflags $(PKGS)
PKG_LIBS   != $(PKG_CONFIG) --libs $(PKGS)

PROTO_XMLS  = protocols/xdg-shell.xml \
              protocols/wlr-layer-shell-unstable-v1.xml \
              protocols/wlr-screencopy-unstable-v1.xml \
              protocols/wlr-data-control-unstable-v1.xml \
              protocols/ext-session-lock-v1.xml \
              protocols/linux-dmabuf-v1.xml \
              protocols/viewporter.xml \
              protocols/xdg-decoration-unstable-v1.xml \
              protocols/xdg-output-unstable-v1.xml \
              protocols/relative-pointer-unstable-v1.xml \
              protocols/pointer-constraints-unstable-v1.xml

PROTO_HDRS  = $(PROTO_XMLS:.xml=-protocol.h)
PROTO_SRCS  = $(PROTO_XMLS:.xml=-protocol.c)
PROTO_OBJS  = $(PROTO_SRCS:.c=.o)

LIB_SRCS    = libwls/wls.c \
              libwls/screen.c \
              libwls/surface.c \
              libwls/seat.c \
              libwls/input.c \
              libwls/data.c \
              libwls/dmabuf.c \
              libwls/render.c \
              libwls/xdg_shell.c \
              libwls/layer_shell.c \
              libwls/proto.c \
              libwls/xwm.c

LIB_OBJS    = $(LIB_SRCS:.c=.o)

all: libwlsucks.a

$(LIB_OBJS): $(PROTO_HDRS) libwls/wls.h libwls/util.h
$(PROTO_OBJS): $(PROTO_SRCS)

libwlsucks.a: $(LIB_OBJS) $(PROTO_OBJS)
	$(AR) rcs $@ $(LIB_OBJS) $(PROTO_OBJS)

.c.o:
	$(CC) $(CFLAGS) $(WFLAGS) $(PKG_CFLAGS) -c $< -o $@

.xml-protocol.h:
	$(WAYLAND_SCANNER) server-header $< $@

.xml-protocol.c:
	$(WAYLAND_SCANNER) private-code $< $@

install: all
	mkdir -p $(DESTDIR)$(PREFIX)/include $(DESTDIR)$(PREFIX)/lib $(DESTDIR)$(PKGCONFIGDIR)
	install -m 644 libwls/wls.h $(DESTDIR)$(PREFIX)/include/wls.h
	install -m 644 libwlsucks.a $(DESTDIR)$(PREFIX)/lib/libwlsucks.a
	printf 'prefix=%s\nincludedir=$${prefix}/include\nlibdir=$${prefix}/lib\n\nName: wlsucks\nDescription: Minimal Wayland compositor library\nVersion: 0.1\nRequires: $(PKGS)\nLibs: -L$${libdir} -lwlsucks\nCflags: -I$${includedir} -DWLS_HAS_XWAYLAND $(BACKEND_CFLAGS)\n' "$(PREFIX)" > $(DESTDIR)$(PKGCONFIGDIR)/wlsucks.pc

uninstall:
	rm -f $(DESTDIR)$(PREFIX)/include/wls.h $(DESTDIR)$(PREFIX)/lib/libwlsucks.a $(DESTDIR)$(PKGCONFIGDIR)/wlsucks.pc

clean:
	rm -f libwlsucks.a $(LIB_OBJS) $(PROTO_OBJS) $(PROTO_HDRS) $(PROTO_SRCS)

.PHONY: all install uninstall clean

