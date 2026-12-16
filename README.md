newwld
===
neuwld is a drawing library that targets Wayland. The [swc Wayland compositor
library](https://github.com/michaelforney/swc) uses wld.

backends
==========
drm: intel, nouveau, dumb, egl-gbm (libgbm, egl, gles2)
wl: wayland-drm, wayland-shm
software: pixman

Installing
==========
To build and install neuwld, simply use:

```Bash
muon setup build
ninja -C build
muon -C build install
```

to build with the egl-gbm drm driver (or with meson)

```Bash
meson setup build -Ddrivers=egl-gbm
ninja -C build
meson install -C build
```
