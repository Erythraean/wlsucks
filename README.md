# wlsucks

minimal suckless-ish wayland library in around 5.5k loc

## why??

i read wayland.fyi and i got obsessed with this "suckless wayland" idea. although the neulibs are cool and well designed, they are not the best for using daily (sorry not sorry shrub!).

i wanted something that doesnt break alot like wlroots and is still minimal like neulibs.

hence i made wlsucks

the name also reflects to the current state of wayland

## features

- it renders: drm/kms, gbm, egl, openGL es 2, linux-dmabuf v1 (v4 feedback).

    - software (lmao in 2027 upgrade): fbdev and pixman

- it can sit and listen: libseat, libinput, xkbcommon.

- it has shells and protocols: xdg-shell, xdg decor, xdg-output, wlr-layer-shell, wlr-screencopy, wlr-data-control, ext session lock v1 and more!!1!

- it has xwayland (ew) (rootless xwm)

## dependencies

-wayland-server and wayland-scanner
-libdrm, gbm, egl, glesv2
-libseat, libinput, libudev
-xkbcommon, pixman-1m, xcb.

## building and installing

standard build: (drm/gles2)

```sh
make
make examples
make install
```

software fb build:

```sh
make BACKEND=fbdev
make install
```

## examples (it could definetely be worse, it just would take some time.) 

tiny reference compositor in examples/compositor.c (wouldnt use it if i were you)
after make install compile it with pkg-config:

```sh
cc examples/compositor.c $(pkg-config --cflags --libs wlsucks) -o compositor
```

okii baii :33 mwwwaaaaaaaaaaaaaahh mwamwamwamwa :p
