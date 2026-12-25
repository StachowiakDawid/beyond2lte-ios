# SPDX-License-Identifier: BSD-2-Clause
# libhakiosair: the Metal driver's Mesa library (air/air_metal.h is its
# contract) and air_metal_test, its host test. Copied into
# src/gallium/targets/hakiosair by scripts/build-metal.py, with the libdrm of
# userspace/gles (b2l_drm.c and its backend) and b2l_drm_metal.c beside it.
# Built by name only. The layout follows ios-b1lte's target of the same name.

hakiosair_backend = get_option('b2l-backend')
# b2l_metal_say.c: the driver's kern.hakios.* sysctls, inside this library only.
hakiosair_sources = files('../../../compiler/air/air_metal.c',
                          '../../../compiler/air/air_reflect.c', 'b2l_drm.c', 'b2l_drm_metal.c', 'b2l_metal_say.c')
hakiosair_args = ['-Wno-unused-parameter', '-Wno-missing-field-initializers', '-Wno-unused-function',
                  '-Wno-unused-variable', '-Wno-sign-compare']
# dead_strip: functions nothing calls stay out of a library every graphics process maps
hakiosair_link_args = ['-framework', 'CoreFoundation', '-framework', 'IOKit', '-Wl,-dead_strip']
if hakiosair_backend == 'iokit'
  hakiosair_sources += files('b2l_drm_iokit.c')
  hakiosair_args += ['-DB2L_BACKEND_IOKIT']
  # (the install name is set by scripts/build-metal.py, which knows the set's directory)
  hakiosair_link_args += ['-framework', 'IOSurface']
else
  hakiosair_sources += files('b2l_drm_fake.c')
  hakiosair_args += ['-DB2L_BACKEND_FAKE']
endif

libhakiosair = shared_library(
  'hakiosair',
  hakiosair_sources,
  c_args : hakiosair_args,
  include_directories : [inc_include, inc_src, inc_mapi, inc_mesa, inc_gallium,
                         inc_gallium_aux, inc_gallium_winsys_sw, inc_gallium_winsys,
                         inc_gallium_drivers, include_directories('.')],
  dependencies : [dep_m, dep_thread, idep_air, idep_mesautil, idep_xmlconfig, driver_softpipe,
                  driver_panfrost, dep_libdrm],
  link_with : [libgallium, libgalliumvl_stub, libws_null],
  link_args : hakiosair_link_args,
  build_by_default : false,
  install : false,
)

air_metal_test = executable(
  'air_metal_test',
  files('../../../compiler/air/air_metal_test.c'),
  include_directories : include_directories('../../../compiler/air'),
  link_with : [libhakiosair],
  build_by_default : false,
  install : false,
)
