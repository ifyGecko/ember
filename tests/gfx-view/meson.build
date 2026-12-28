# uam-gfx-view (tools/gfx-view, docs/gfx-view.md) against the reference rasteriser, without a display;
# skipped where there is no OpenGL 4.5. The software driver, where the host has one: its results
# are those the tolerances were measured on.
gfx_view_std = std + {'env': ['LIBGL_ALWAYS_SOFTWARE=1'], 'suite': 'gfx-view'}
# Every operation of the shader programs, in both stages.
test('gfx-view-glsl', executable('test_gfx_view_glsl', 'test_glsl.c',
  dependencies: [gfx_view_dep, uam_dep, m_dep]), kwargs: gfx_view_std)
# Frames: scenes of every part of the state, a guest's own from a file and a pipe; bad streams.
test('gfx-view', sh, args: [files('view.sh'), uam_gfx_view, uam_gfx_replay,
    executable('gfx_view_scenes', 'scenes.c', dependencies: [uam_dep, m_dep]),
    executable('test_gfx_view_hostile', 'test_hostile.c', dependencies: [gfx_view_dep, uam_dep])]
    + (have_rv ? [uam_test_run, fw_rv['gfxtest']] : []), kwargs: gfx_view_std)
