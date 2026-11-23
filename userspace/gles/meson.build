# SPDX-License-Identifier: BSD-2-Clause
# libb2l-gles: this project's Gallium target (docs/gpu-compositor.md). Copied
# into src/gallium/targets/b2l of the Mesa tree by scripts/build-gles.py.

b2l_backend = get_option('b2l-backend')

b2l_sources = files('b2l_drm.c', 'b2l_gl.c', 'b2l_eagl.c', 'b2l_eagl_selftest.c')
b2l_args = ['-Wall', '-Wextra', '-Wno-unused-parameter', '-Wno-missing-field-initializers']
b2l_deps = []
b2l_link_args = ['-Wl,-install_name,/usr/local/lib/libb2l-gles.dylib']
if b2l_backend == 'iokit'
  b2l_sources += files('b2l_drm_iokit.c', 'b2l_ca_hook.c')
  b2l_args += ['-DB2L_BACKEND_IOKIT']
  b2l_link_args += ['-framework', 'CoreFoundation', '-framework', 'IOKit', '-framework', 'IOSurface', '-lobjc']
else
  b2l_sources += files('b2l_drm_fake.c')
  b2l_args += ['-DB2L_BACKEND_FAKE']
endif

libb2l_gles = shared_library(
  'b2l-gles',
  [b2l_sources, main_dispatch_h],
  c_args : b2l_args,
  include_directories : [
    inc_include, inc_src, inc_mapi, inc_mesa, inc_gallium, inc_gallium_aux,
    inc_gallium_drivers, inc_gallium_winsys, inc_util,
  ],
  gnu_symbol_visibility : 'hidden',
  link_args : [ld_args_gc_sections, b2l_link_args],
  link_with : [libmesa, libgallium, libglapi],
  dependencies : [
    dep_libdrm, dep_thread, idep_mesautil, idep_xmlconfig, driver_panfrost, b2l_deps,
  ],
  install : false,
)
