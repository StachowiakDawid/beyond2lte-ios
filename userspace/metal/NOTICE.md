# Where the files of userspace/metal come from

The Metal driver here is taken from the Galaxy S10 port
[ios-b1lte](https://github.com/malthiscode/ios-b1lte) at its commit `0dfd340`
(2026-12), which forked from this repository. That port carries it from HakiOS
and Scion. Files imported unchanged are byte-for-byte as there; our changes are
marked `beyond2lte:` in the file. See docs/gpu-metal.md.

| Here | There | Origin | Licence |
| --- | --- | --- | --- |
| `air/` | `gpu/mesa/air/` | The AIR (Metal shader) front end for Mesa, "Darwin on redwood contributors" (Scion/HakiOS), with ios-b1lte's changes marked `B2L` | MIT, in each file's header; `air_metal.h` has none and is of the same set |
| `scion/` | `gpu/metal/scion/` | Scion's Metal driver for HakiOS (Scion commit in `scion/SCION-COMMIT`), with ios-b1lte's changes marked `B2L` | MIT, `scion/LICENSE.scion-hakios` (copyright the HakiOS authors). ios-b1lte gives no upstream link for Scion yet |
| `plugin/b2l_metal_plugin.m`, `plugin/b2l_metal_test.m` | `gpu/metal/` | ios-b1lte's own | BSD-2-Clause (SPDX header) |
| `mesa/patches/1*.patch` | `gpu/mesa/patches/` | ios-b1lte's changes to Mesa 25.0.7, cut down to what panfrost and the AIR front end need (see each patch's head) | Mesa's licence for the files they change (MIT) |

Not taken from ios-b1lte, and written here instead:

- `gpu/mesa/hakios-drm/` (its libdrm stand-in): it carries no licence. The
  driver uses this repository's libdrm (`userspace/gles/b2l_drm.c`) and
  `b2l_drm_metal.c`, which supplies the few calls ios-b1lte's Mesa changes add.
- `gpu/kernel/` (its Mali kernel service and display): `b2l_mali_core.c` and
  `B2LFramebuffer.cpp` may be derived from GPL Linux code (ios-b1lte's own
  notice). The kernel side is this repository's `B2LMali.cpp`.

Everything else in this directory (`b2l_drm_metal.c`, `b2l_metal_say.c`,
`mesa/hakiosair/`, `mesa/patches/0*.patch`) is this repository's, BSD-2-Clause.
