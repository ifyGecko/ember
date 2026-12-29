# uam-gfx-view: a stream of 3D calls (uam-run --gfx SINK) drawn with the host's GPU
# (docs/gfx-view.md). A program of its own: libuam links no host graphics interface. Built where EGL
# and the OpenGL headers are (-Dgfx_view: auto, enabled, disabled); SDL2 gives it a window.
gfx_view_egl = dependency('egl', required: get_option('gfx_view'))
gfx_view_ok = (gfx_view_egl.found()
  and cc.has_header('GL/glcorearb.h', dependencies: gfx_view_egl, required: get_option('gfx_view'))
  and cc.has_header('EGL/eglext.h', dependencies: gfx_view_egl, required: get_option('gfx_view')))
if gfx_view_ok
  gfx_view_sdl = dependency('sdl2', required: false)
  # what the viewer and its tests share
  gfx_view_dep = declare_dependency(
    link_with: static_library('gfx-view',
      'gl.c', 'glsl.c', 'glsl_lib.c', 'image.c', 'render.c',
      dependencies: [gfx_view_egl.partial_dependency(compile_args: true, includes: true)],
      include_directories: uam_inc),
    include_directories: include_directories('.'),
    dependencies: [gfx_view_egl, uam_dep])
  uam_gfx_view = executable('uam-gfx-view', 'main.c', 'window.c',
    c_args: gfx_view_sdl.found() ? ['-DGFX_VIEW_SDL'] : [],
    dependencies: [gfx_view_dep, gfx_view_sdl],
    install: true)
endif
