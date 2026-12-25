# Metal on the Mali-G76: ios-b1lte's driver over B2LMali

Status: runs on the phone in backboardd (2026-12-21), with the root on the SD
card. Apps on the GPU, address spaces per process and uncached buffers first
ran on 2026-12-23 and crashed (see [Kernel side](#kernel-side)); with the fix,
boot 29 ran 10 minutes with 7468 jobs, no fault and no crash. It is off unless the boot argument
`b2l_metal=1` is set, and it needs the set installed in the root image. See
[Results on the phone](#results-on-the-phone) and [Verification](#verification).

## What it is

The Galaxy S10 port [ios-b1lte](https://github.com/malthiscode/ios-b1lte)
forked from this repository. It has the same SoC (Exynos 9820), the same GPU
(Mali-G76), the same XNU commit and the same Mesa 25.0.7. It added a Metal
driver: a Metal device that translates Metal shaders (AIR) to NIR and runs
them through Mesa's Panfrost. This port now carries that driver's userspace,
taken at ios-b1lte commit `0dfd340`. The kernel side is this repository's own
code.

The [GLES compositor](gpu-compositor.md) gives the window server an OpenGL ES
renderer. This path gives Metal itself a device instead, which QuartzCore and
apps use directly. The two are alternatives. Use one at a time.

## Layers

```
any process that asks Metal for a device
  Metal.framework                    reads IOAcceleratorES's MetalPluginName
  /System/Library/Extensions/B2LMetal.bundle
    B2LMetalUIDevice                 plugin/b2l_metal_plugin.m: who gets a device
  /usr/local/lib/b2l-metal/libhakiosmetal.dylib
    HakiosMetalDevice                scion/: MTLDevice, queues, drawables
  /usr/local/lib/b2l-metal/libhakiosair.dylib   (dlopened by the above)
    air/air_metal.c                  AIR to NIR, the rwa_* contract (air_metal.h)
    Mesa 25.0.7 Gallium + Panfrost   with ios-b1lte's patches (mesa/patches/1*)
    b2l_drm.c + b2l_drm_metal.c      the libdrm calls Panfrost and the driver make
    b2l_drm_iokit.c                  ... on the B2LMali buffer-object client
---------------------------------- kernel ----------------------------------
  IOAcceleratorES                    B2LMali.cpp: names the plug-in when b2l_metal=1
  B2LMaliBOClient (type 1)           one per process, each with its own GPU address space
```

The files and their origins are listed in
[userspace/metal/NOTICE.md](../userspace/metal/NOTICE.md).

### What changed in the imported code

Every change is marked `beyond2lte:` in the file.

- `air/air_metal.c`: ios-b1lte's kernel accepted an IOSurface ID in place of
  a Linux dma-buf descriptor. Ours does not. The import turns the ID into one
  of `b2l_drm.c`'s prime descriptors (`b2l_drm_metal_surface_fd`), hands that
  to Mesa, and closes it afterwards.
- `air/air_metal.c`: the Panfrost screen is made with `panfrost_create_screen`
  on the descriptor itself. The original call dups it first, and `b2l_drm.c`
  knows only the descriptor it handed out.
- `scion/hakiosdrawable.m`: it opened its own kernel connection to describe a
  surface. It now reads the size, row bytes, format and planes from the
  IOSurface (`rwd_surface_describe_ref`), and opens no connection.
- `scion/*.m`: the build rewrites `/redwood/lib/` to `/usr/local/lib/b2l-metal/`
  (`scripts/build-metal.py`, as ios-b1lte's build does).
- Mesa: ios-b1lte's `compiler.patch`, `panfrost.patch` and `gallium.patch` are
  applied after the [GLES patches](gpu-compositor.md). Hunks that duplicate
  ours (the kmod backend, three `pan_bo.c` hunks) were dropped, and only the
  Panfrost part of the Gallium patch was kept. `001-build-metal-targets.patch`
  adds the AIR front end and the `hakiosair` target to Mesa's build.

### Its logging: `kern.hakios.*`

The driver logs by writing lines to `kern.hakios.say`, a sysctl of
ios-b1lte's kernel. It also reads a few counters beside it
(`mali_failures`, `bind_cpu`, `pac_watch`, `zc_busy`). Our kernel has none of
these. `b2l_metal_say.c` is linked into each of the three images with hidden
visibility, so only their own `sysctlbyname()` calls go through it:

- `kern.hakios.say`: the line goes to the kernel log through the
  buffer-object client's log call (`B2L GLES: ...` lines in the diag log).
  That call does not start the GPU. At most 400 lines per process and image,
  then one "further lines not logged".
- `kern.hakios.say_kept`: the same with 200 lines of its own, for messages that must
  not be lost because a process has already said much: surfaces that were refused or
  have an unusual format. The window server uses up its 400 before any video starts.
- any other `kern.hakios.*` name: `ENOENT`, which the driver already handles.
- every other name: the system's `sysctlbyname()`.

Off the phone the lines are dropped, or written to standard error with
`B2L_METAL_SAY=stderr`.

## Kernel side

The driver needs three things from the kernel:

1. **A Metal plug-in name.** IOAcceleratorES was an empty service that ends
   QuartzCore's 30 s wait for a GPU (0183). With `b2l_metal=1` it also
   carries `MetalPluginName = B2LMetal` and
   `MetalPluginClassName = B2LMetalUIDevice`. With `b2l_accel_stub=0` there is
   no IOAcceleratorES, and so no Metal device either.
2. **A buffer-object client for every process.** The type 1 client was
   exclusive: one process, the GLES compositor. Now any number of processes
   can open it:
   - each client gets an owner id, and `b2l_mali_bo.h` records it on every
     buffer;
   - lookups, imports, flag changes, frees, memory mapping and submits see
     only the caller's own handles (`b2l_bo_*_owned`);
   - an import of a surface is deduplicated per client, so two processes
     importing the same surface get separate handles;
   - closing a client frees what it still holds;
   - each client has its own GPU address space (below); the GPU runtime
     starts with the first client and stops with the last;
   - jobs still run one at a time, under the runtime lock.
3. **No translator.** The translation layer in backboardd holds the drawing
   client (type 0), which shuts out every type 1 client. With `b2l_metal=1`
   the kernel loads neither the translator nor the GLES library into
   backboardd (`b2l_exec_gpu_ui.h`).

**Each client has its own GPU address space.** It has its own page tables, and
the same address in two clients is different memory. Before a job, the kernel
points the GPU's one hardware address space in use (AS0) at the caller's tables
and drops the old translations. A job chain can therefore only reach its own
process's buffers and the surfaces that process imported. Until 2026-12-23 all
clients shared one space and only the handles were separate.

**Buffers are mapped uncached** (write-combining), as Linux's panfrost does, so
there is nothing to clean before a job. The kernel says so in the info call
(`B2L_MALI_BO_KERNEL_UNCACHED`), and `b2l_drm.c` then skips its cleaning. An old
library on the new kernel cleans for nothing; a new library on an old kernel
cleans as before. `b2l_gpu_wc=0` brings cached buffers back.

The first boots with this (26 to 28) restarted by themselves: backboardd died of
alignment faults (`code=0x101`) until launchd gave up. XNU's `wimg_to_pte()` asks
`is_dram_addr()`, which knows only the largest RAM range. In the other ranges, 2.9
of 6.9 GiB, write-combining became device memory, where an unaligned access
faults. Patch 0081 has it ask for every RAM range the kernel owns.

**Failed jobs are described in the log.** `b2l_mali_fault.h` follows the failed
chain and prints the job that faulted, its descriptor and the first words of its
shaders (`B2L FAULT: ...`), at most 6 times per start of the GPU runtime.

**The GPU stage starts after 3 s**, not 30. Until it has run, the CPUs stay at
the boot clocks and no process gets a GPU. `b2l_gpu_delay_ms=30000` brings the
old delay back.

**Sandbox.** ios-b1lte reports that this kernel does not apply iOS's
sandbox profiles, so apps can open the client. That has not been checked
here.

## Who gets a device

`B2LMetalUIDevice` decides, per process, from the boot arguments:

| Arguments | Processes with a Metal device |
| --- | --- |
| `b2l_metal=1` | Every process |
| `... b2l_gpu_web=0` | not com.apple.WebKit.GPU |
| `b2l_metal=1 b2l_gpu_apps=0` | backboardd only |
| `... b2l_gpu_icons=0` | also not SpringBoard, chronod, iconservicesagent and WidgetRenderer_Default |
| `... b2l_gpu_all=1` | every process, whatever the others say |

The deny list came from ios-b1lte, from what drew wrong on their phone. A
process that gets no device has no Metal and uses QuartzCore's software
renderer. Four of the five got a device by default on 2026-12-24, because
refusing it broke things here (boots 48 to 50, repeated with the old plug-in in
boot 49 as the comparison):

- **SpringBoard:** ImageIO chooses the layout of saved pictures from the Metal
  device. Without one, SpringBoard rejected good wallpaper snapshots, and the
  card in the wallpaper switcher was black.
- **iconservicesagent, chronod:** the Calendar and Clock icons had empty faces.
  With a device they are drawn 5 to 10 s after unlocking.

No crash and no GPU fault with the four in those boots.

The fifth, **com.apple.WebKit.GPU**, was refused because Safari's pages came out white on
ios-b1lte's phone. It has a device since boot 100: google.com draws right, scrolled,
reloaded and after leaving Safari, without a fault. It is not faster on that page: scrolling
showed as many frames in boot 101 as in boot 102 with the old plug-in (529 and 537 in the
same 25 s), and the page was there after about 7 s in both. Only the very first start is
slower, about 20 s of white in boot 100, when all shaders had to be compiled again.
WebGL 1 and 2 and videos work since 2026-12-25 (below).

## Switching it on

| Argument | Default | Meaning |
| --- | --- | --- |
| `b2l_metal=1` | 0 | Name the plug-in on IOAcceleratorES, let any process open the type 1 client, and keep the translator out of backboardd |
| `b2l_gpu_apps=0` | 1 | Plug-in: the window server only |
| `b2l_gpu_poster=0` | 1 | Plug-in: no device for SBRendererService, as on ios-b1lte |
| `b2l_gpu_icons=0` | 1 | Plug-in: refuse the four processes above again |
| `b2l_gpu_web=0` | 1 | Plug-in: no device for com.apple.WebKit.GPU, which draws web pages (refused up to boot 99) |
| `b2l_gpu_all=1` | 0 | Plug-in: every process, whatever the other switches say |
| `b2l_gles_bo_mb`, `b2l_gles_heap_mb`, `b2l_gles_flags` | | As in [gpu-compositor.md](gpu-compositor.md#switching-it-on-and-falling-back); the sizes are per client |
| `b2l_gpu_wc=0` | 1 | Cached buffers, cleaned before every job |
| `b2l_gpu_total_mb=N` | 7/16 of the memory, 2048 to 3072 | Buffer memory of all clients together, in MiB (256 to 4096) |
| `b2l_gpu_delay_ms=N` | 3000 | Wait before the GPU stage starts (up to 60000) |

Do not combine `b2l_metal=1` with `b2l_gles=1`. The GLES library would not be
loaded anyway (point 3 above).

## Building and installing

```sh
scripts/build-metal.py --target host   # libhakiosair and air_metal_test, softpipe
scripts/build-metal.py                 # arm64e, out/metal/ios/b2l-metal
```

The build starts from `build-gles.py`'s patched Mesa and adds the Metal
patches on top, keeping its own stamp. It builds three images:

- `libhakiosair.dylib`
- `libhakiosmetal.dylib`
- `B2LMetal.bundle`

Each is stripped, has its authenticated stubs rewritten
(`b2l-precompile`, [arm64e-precompile.md](arm64e-precompile.md)), and is
signed ad hoc.

The set goes into the root image:

```sh
sudo scripts/prepare-ios-root.py /Volumes/<root> --metal out/metal/ios/b2l-metal
```

That writes `/System/Library/Extensions/B2LMetal.bundle/` and
`/usr/local/lib/b2l-metal/`. `--dry-run` and `--verify` work as for the rest
of the root. The set is not carried in BOOT.

## Results on the phone

Both boots used `b2l_metal=1 b2l_gpu_apps=0` (backboardd only), on 2026-12-21.

1. The plug-in loaded, but "panfrost made no screen": the dup described above.
   backboardd aborted repeatedly.
2. With that fixed, the device came up as "Mali-G76 (Panfrost)". In about
   11 minutes backboardd ran 4952 GPU jobs with 0 faults and presented 405
   frames at 1440x2904, and nothing crashed before the restart. Whether the
   picture was right has not been recorded.

backboardd compiled 400 shaders in that boot, 139 s in all and up to 30 s for
one, because the library was built without Mesa's shader cache.
`build-metal.py` now enables it, keyed by the library's `LC_UUID`, so a new
build starts an empty one, and so does a reflashed root.

3. With the cache on, in `/private/var/tmp`, two boots in a row each compiled
   the same first shader again (27.7 s and 29.2 s) and loaded none from the
   boot before: iOS's `dirs_cleaner` empties that directory at every boot.
   The later slow shaders were gone (28.3 s and 29.7 s of compiling in all).
   The picture was right. The first of the two boots had 2 failed GPU jobs of
   8988 (vertex/tiler, status 0x51, not yet explained), the second 0 of 5701.

The cache of `mobile`, which backboardd runs as, is now in
`/private/var/mobile/Library/Caches/b2l-mesa-cache-push`. Other users keep
`/private/var/tmp/b2l-mesa-cache-push-<uid>`, which lasts for one boot. (Since
boot 90 they have a lasting one too, see "Icons compiled again in every boot".)

4. With the cache there, the first boot after a flash compiled its first
   shader in 30.7 s as before (31.3 s in all). The next boot loaded that one
   from disk and compiled only 17 small shaders in 109 ms, with 483 found.
   The graphics start fell from about 34 s to 2 s.

Open: a few vertex/tiler jobs fail with status 0x51 (`INSTR_INVALID_ENC`, an
instruction the GPU cannot decode): 2 in the first boot of result 3, none in
its second, none in the first boot of result 4 and 2 in its second (jobs 2330
and 2610 of more than 12000; Settings was drawing at the first). No MMU fault
goes with them and backboardd carries on. The cause is not known. It happens
with an empty cache and with a filled one.

### CPU cache cleaning

The GPU does not see the CPU's caches, so `b2l_drm.c` cleans every mapped buffer
a job names, whole, before the job. That costs about as much as the jobs:

| Boot | Jobs | Cleaned | Cleaning | In the kernel, GPU included |
| --- | --- | --- | --- | --- |
| 20 | 24000 | 302 GiB | 32.9 s | 23.4 s |
| 22 | 18000 | 194 GiB | 19.4 s | 17.2 s |
| 23 | 12000 | 55 GiB | 6.8 s | 11.8 s |
| 24 | 4000 | 51 GiB | 6.6 s | 8.5 s |
| 25 | 10000 | 68 GiB | 8.8 s | 12.8 s |

A pass is two jobs (vertex/tiler, then fragment). Mesa writes both before it
submits the first, and they name the same buffers, so
`mesa/patches/104-clean-once-per-batch.patch` marks the second and nothing is
cleaned for it. The `drm:` log line now also says how much went to large buffers
and shader code, and how many jobs were skipped. Not measured on the phone yet.

Uncached buffers (above) are meant to remove the rest. The price is that the CPU
reads such memory slowly. Whether that is a net gain is not measured yet either:
compare the `drm:` line and the time in the kernel with the table. Boot 29,
uncached: 6000 jobs, nothing cleaned, 6.3 s in the kernel. The boots did not draw
the same things, so this is only a rough comparison.

### Boot 31 and the wallpaper

Boot 31 (2026-12-23) ran 62 minutes with 52664 jobs and no fault. The lock
screen had no wallpaper: MercuryPosterExtension got its device, then gave up
("couldn't set up coordinator") because the AIR front end refused its blur
shader, and submitted no job. With the shader files of the root image on the
Mac, three refusals stood between it and a picture, all fixed in `air/`:

- `VariableBlurrer::downsample` writes a mip level taken from a buffer. An image
  view is one level, so such a texture gets 15 more image slots, one a level
  (`air_resource.level_slots`), and the shader picks one. The size of a level
  was wrong too: panfrost answers for the level bound.
- `pro24MainVertex` calls `sincos`, whose cosine comes back through a pointer.
- `pro24MainFragment` has a `filter::bicubic` sampler. It is sampled as linear.

Boot 32 (2026-12-23) ran with that library: 0 faults, 0 failed submits, and
still no wallpaper. The blur shader passed, but the phone's wallpaper is the
`space` one, not `pro24Main` as assumed before the log was read. Its shaders
were refused next. Three more fixes in `air/`:

- `rasterizeArcFragment` and `rasterizeMeshVertex` use `llvm.smax.i16`. All of
  `smax`, `smin`, `umax`, `umin` and `abs` are translated now, and vector
  constants that LLVM 23 writes as one repeated element are read.
- `rasterizeCylinderFragment` asks whether a texture is bound
  (`air.is_null_texture_*`). An unbound one answers yes and reads as zeros.
- `rasterizeBackgroundFragment` picks a texture at run time, through nested
  selects, call arguments and phi nodes. Reads are done on each candidate and
  the result is selected; a write through such a choice is still refused.

On the Mac, 18 of 18 combinations (three pipelines, extra patterns off and on,
textures present, partly missing and missing) compile for the Mali. The library
was installed after boot 32; in boot 33 the owner confirms the wallpaper. `shippou`,
`Ajisai`, `Jurin` and `Flocon` are still refused, and compiling the `tori`
fragment shaders for the Mali on the Mac crashes.

SBRendererService now gets past the missing device and crashes later: CoreImage
asks a function compiled from source for its reflection, which this driver does
not have.

### Maps: GPU faults and constant tables

**Solved in boot 100: an empty sampler.** The kernel's fault report prints the memory
at the job's fault pointer since boot 99 (`b2l_mali_fault.h`): a sampler descriptor of
zeros in slot 0. Panfrost's compiler lets every texel fetch name sampler 0, and its
driver wrote zeros for slots nobody had filled, which the GPU answers with
`DATA_INVALID`. That happens to a shader that fetches from a texture and samples through a
later slot. `mesa/patches/112-panfrost-empty-slots.patch` writes the default sampler
there, for as many slots as the shader says it has. `tests/test_metal_empty_slots.py`
checks the samplers of every job on the Mali model (`B2L_DRM_FAKE_CHECK=1`). Panning and
zooming the map gave 159 faults in boot 99, none in boots 100 and 101.

What was tried before that, on 2026-12-23 (boot 39): **the faults did not
stop.** Maps had 17 in its first 4000 jobs (boot 34: 8, boot 35: 119 at that
point), backboardd none in 16,000. The owner saw nothing wrong in Maps.

The faults. Boots 33, 34 and 35 had GPU faults in Maps only: fragment jobs over
the full screen, four samples a pixel, status 0x58 or 0x5b, no MMU fault. In
all three, Maps drew `PatternedRibbon` (its patterned lines). That shader reads
the colour already in its render target and mixes it in itself. backboardd does the same with one
sample, and Maps draws other things with four; neither faults.

With four samples, such a shader has to run once per sample and name the
sample it reads. The driver ran it once per pixel and always asked for sample
0. `air/air_metal.c` now sets `uses_sample_shading` for it, and
`mesa/patches/105-bifrost-fetch-per-sample.patch` puts the sample's number into
`LD_TILE`. With one sample the code is unchanged. The mistake was real, but
boot 39 shows it was not the cause of the faults.

Constant tables, found on the way. A table in a shader (`constant float2
k[25] = ...`) was given scratch memory, and nothing wrote its values there. In
VectorKit that is the disk kernel of the four `postchain_blur` shaders. A table
of up to 1 KiB now becomes selects between its values, or just the value when
the index is known; a larger one is written to scratch memory when the shader
starts. Of 320 fragment shaders from VectorKit and QuartzCore, the generated
code changed in those four only.

### Maps: refused shaders

Three kinds of Maps shader were refused, so what they draw was missing. All
three now compile for the Mali. Installed on 2026-12-23 and run as boot 40: in
a live sample of a minute `Icon::shadow` drew, the elevated pipelines were made
and nothing was refused; `Glow` did not come up in it.

- **Clip distances** (`DaVinci::elevatedFill`, `elevatedStroke`; 434 refusals
  in boots 33 to 38). The Mali has no clip planes. The vertex stage's distances
  go to the fragment stage in an ordinary varying, and it discards the pixels
  below zero (`clip_in_fragment_stage`). In a multisample pass whole pixels are
  clipped, so such an edge is not smoothed.
- **`pack_float_to_unorm4x8`** (`Icon::shadow`; 288 refusals) is written out
  in plain operations.
- **The encoder's blend colour** (`Glow`). `setBlendColorRed:...` was dropped
  and the four factors that read it refused. It now travels with each draw, in
  a new last field of `struct rwa_draw`. **`libhakiosair.dylib` and
  `libhakiosmetal.dylib` must therefore be installed together**: a driver
  without the field makes the library read past its struct and crash.

Softpipe skipped every discard, so no host test had ever seen one work;
`mesa/patches/106-softpipe-demote.patch` corrects that. Both libraries are now
linked with `-dead_strip`, which takes 320 KB off `libhakiosair.dylib`.

### WebGL, and what it showed

Safari's GPU process died in the first WebGL page (boot 103): ANGLE sends
`setOwnerWithIdentity:` to a buffer, and only classes that already had the method
had been given an answer. The Mac's WebKit carries the same ANGLE, so
`tests/test_metal_webgl.py` runs it over this driver without the phone and compares
some 35 small pictures with Apple's Metal. Wrong until 2026-12-25, for every
program and not only for web pages:

- **Outputs and inputs were paired by order.** Metal pairs a vertex function's outputs
  with the fragment function's inputs by name. Here the n-th input read the n-th
  output, which is right only while the fragment function lists them all in the same
  order. `link_varyings` (`air_metal.c`) goes by the names; `B2L LINK` in the log names
  the first pipelines it changes, and an input that nothing writes.
- **State nobody recorded:** cull mode, front-facing winding, depth clip mode, depth
  bias, and `setScissorRects:` (the first one). `setTriangleFillMode:` lines is still
  not implemented and says so.
- **Occlusion queries** (`setVisibilityResultMode:offset:`) counted nothing.
- **Multisampled and depth textures** with the shader-write usage were refused, as was
  writing depth texels, which ANGLE does to clear them. An imported surface that the
  processor cannot map is read and written through a copy
  (`mesa/patches/113-panfrost-unmappable-memory.patch`).
- **Shader functions:** the 4x8 and 2x16 pack and unpack functions, the number of samples.

WebKit offers WebGL 2 only on a device of family Apple4. The driver says yes to Apple3
and Apple4 when libANGLE asks and to nobody else: at Apple3 QuartzCore would draw in
extended-range formats. Boot 106: a WebGL aquarium is drawn right at 19 to 20 frames
per second, without a fault.

### Videos

A video in Safari did not start (up to boot 106), then ran without a picture (boots 107
to 111). Boot 112 plays the test clip (H.264, 640x360) in the right colours at its own
30 frames per second. Four things were in the way:

1. **No audio device ran.** CoreAudio's real-time thread was refused, and a video waits
   for its sound clock, even with no sound hardware. Patch 0084, see
   [runtime-bringup.md](runtime-bringup.md).
2. **The film as a layer of its own.** QuartzCore takes a display with several layers and
   YUV planes for granted and gave us the film as a second layer, which `SwapEnd` cannot
   show. `B2LFramebuffer.cpp` now publishes `IOMFBNumLayers` with one layer, and
   everything is drawn into one picture on the GPU.
3. **Only plane 0 of a surface could be opened.** Each plane is now described by its own
   size, row length and offset; `R16Unorm` (20) and `RG16Unorm` (60) were added for
   10-bit films.
4. **A private format.** Told that the device is of family Apple1, QuartzCore opens the
   film's surface as one texture in format 500, which converts the colours while
   sampling. The driver has none of the formats 500 to 629. It now says no to Apple1
   when QuartzCore asks, and QuartzCore opens two textures, `R8Unorm` and `RG8Unorm`, and
   converts in its shader. In QuartzCore nothing else hangs on that answer except native
   16-bit floats (`supportsNativeHardwareFP16`, answered yes) and raster order groups
   (not offered before either).

A 10-bit film still goes through a private format, 505, because QuartzCore ties that one
to Apple2, which MPS needs. No such film has been tried.

### Core Image kernels: SBRendererService

SBRendererService crashed when it looked at the colours of a photo wallpaper
(`_PIParallaxColorAnalysisJob`, `+[CIKernel kernelsWithString:]`). Two causes
in a row, the second found before it could be met on the phone:

1. **No arguments.** Core Image asks a stitchable function for its
   `-arguments` and `-returnType`. Metal gets them from its compiler service,
   which is nil here; Core Image took nil for "none" and wrote through a null
   pointer. The answer is in the function's own metadata
   (`air.stitching_info`): `air/air_reflect.c` reads it and the driver puts it
   into objects of its own classes. Only functions of type 5 on our device
   are answered; for a `[[visible]]` function without that metadata Metal has
   no answer either.
2. **A struct with a texture in it, returned from a function.** Core Image
   builds such a struct for every kernel that takes a `sampler`, and the
   frontend refused it. Those builders are one block, so they are now
   translated where they are called (`call_in_place` in `air_to_nir.c`).

Of 266 different programs that the Mac's Core Image makes for its built-in
filters, 194 compiled for the Mali before and 261 do now. Refused: three
"uber" shaders with a function table (Core Image uses those from Apple6 up,
and this device says Apple2) and two with SIMD-group operations.

Installed on the card on 2026-12-23. Boot 41 ran with it (backboardd 25,389 jobs
and Maps 1,958 jobs, no faults, nothing refused), but the phone had no photos, so
nobody could pick a photo wallpaper and `SBRendererService` never started: not
yet seen working there.

### Wallpaper gallery: ten seconds to the first picture

In boot 41 the wallpaper gallery started four `MercuryPosterExtension` processes
at once, and FrontBoard killed two of them: "scene-create watchdog
transgression ... exhausted real (wall clock) time allowance of 10.00 seconds".
Both reports show RenderBox's encoder thread with 6 to 7 seconds of processor
time and the main thread waiting for it. The log's `B2L SHADERCACHE` lines give
the reason: one shader took 6.4 s to compile. It is `uber_fragment` of RenderBox
(SwiftUI's drawing) with the state in its name, `fa16jbmha4`; Safari spent 4.6 s
on it in boot 33. Every new driver library starts with an empty shader cache.

The time went into Mesa's register allocation for the Mali
(`src/panfrost/compiler/bi_ra.c`). It spills one value and starts again from
nothing, 19 times for this shader, and each time compares every instruction with
all 7,420 values. Mesa patch 107 keeps the interference graph between rounds,
adds only the new temporaries, skips values that are not live and finds a free
register in one pass over the neighbours. The machine code is the same, byte for
byte. On the Mac:

| Shader | Before | After |
| --- | --- | --- |
| RenderBox `uber_fragment` | 1.35 s | 0.2 s |
| QuartzCore `fixed_frag_lph_cph` (with a dump of the code) | 81.5 s | 8.3 s |
| QuartzCore `fixed_frag_lph_cpf` (with a dump of the code) | 70.5 s | 5.9 s |

A compile of 31 to 34 s in backboardd at the first start after an install is
probably one of the QuartzCore ones.

Two more gaps from the same log:

- `-dispatchThreads:` with a grid that does not divide into its threadgroups
  was dropped whole, in every boot since 33. The Space wallpaper lost the update
  of its mesh (3602 threads in groups of 32) and its blur
  (`VariableBlurrer::downsample`, groups of 8x32) that way. The library now
  rounds the grid up and lets the threads past its end return at once
  (`rwa_dispatch_threads`). A kernel that waits at a threadgroup barrier is
  still refused for such a grid. A compute pipeline now keeps up to 16 compiled
  states, one per group size and remainder, where it kept one.
- An IOSurface asked for as `R32Uint` (53) was refused; VideoToolbox reads a
  poster's picture that way.

Boot 42 ran this set: backboardd's longest compile took 11.05 s instead of 31 to
34 s, `MercuryPosterExtension`'s 0.65 s instead of 6.4 s, and the log has no
watchdog kill of the gallery.

It also brought a new crash: `MercuryPosterExtension`, SIGSEGV at 0x4e in
`panfrost_emit_images`, when VideoToolbox scaled a poster's picture
(`VTMTSComputeFunction1x1`). Only now, with `R32Uint` accepted, does that path
run. The fault is Mesa's: `panfrost_set_shader_images` without a list cleared
the bits of the slots being unbound but not of the "trailing" ones, so
`image_mask` still named an image that was gone. Mesa patch 108 clears both;
`tests/test_metal_images.py` crashes the same way without it.

Boot 43 ran patch 108: the scaler ran in two processes without that crash. What
it showed instead:

- **The scaler's job hung the GPU**, once in each of the two processes (job
  status 0, read translation fault at address 0). The picture stayed empty, and
  every process waited out the 1 s job timeout. Mesa reserved threadgroup memory
  for every group of the grid on every core: about 1.5 GiB for 2x1452 groups of
  16 KiB. The allocation failed and the job was sent with its thread storage
  descriptor at address 0. Mesa patch 109 reserves what a core can run at once,
  as upstream does now (`pan_calc_wls_instances`), gives a later job of the
  batch a larger block when it needs one, and drops a job that has no memory.
  `tests/test_metal_shared.py` checks values on softpipe and the built jobs
  against the model; it fails without the patch. Boot 44 ran
  it: the scaler worked in `MercuryPosterExtension`, no GPU fault in any process.
- **Three watchdog kills** of gallery processes (10 s to create a scene), at an
  uptime of about 140 s. Several of them started together and each compiled its
  shaders with an empty cache, 2.2 to 2.6 s for the longest. Probably only the
  first start after a driver change does this; boot 42 had none. Not fixed.

Boot 44 had no gallery kill and no GPU fault, but the gallery still missed
pictures. Three causes, all fixed on 2026-12-24, tested on the host and
installed since boot 45:

- **Surfaces refused.** `B2LSurface.cpp` allowed 512 MiB for all surfaces
  together. The gallery needs more (several processes, three or more screens of
  17 MB each): 1762 of the 1825 logged requests failed, most of them retries.
  The limit is now a quarter of the memory, 1 GiB at least. The log reports the
  use at every new 128 MiB: `B2L SURF: N of M MiB in K surfaces, R refused`.
- **Scaler jobs refused** in `CollectionsPoster` (72 times): "takes a
  threadgroup buffer ... none was given". VideoToolbox leaves the length out on
  purpose when its function constant 66 or 67 is off; that variant declares the
  buffer and never uses it. `air_metal.c` now looks at the compiled code and
  refuses only a kernel that does use it (`tests/test_metal_shared.py`).
- **The photo picker died at launch**, five times: "plugin has invalid sandbox
  or container". launchd starts it with `_OmitSandboxParameters`, so neither its
  entitlements nor the spawn attributes name a container; only `HOME` does.
  `b2l_sandbox_identity.h` now accepts a `HOME` below
  `/private/var/mobile/Containers/Data/` (`tests/test_sandbox_identity.py`).
  The Core Image fix (SBRendererService) stays unproven until a photo is picked.

With the plug-ins inside the apps registered (boot 54, see
[hfs-apfs-installation.md](hfs-apfs-installation.md)) the wallpapers that come
as apps ran for the first time. Emoji, Color, Kaleidoscope, Unity, Rhizome and
Pride drew correct previews. Two failed:

- **Unity 2025 crashed in the driver** (`objc_retain` of a freed texture). The
  encoders kept plain pointers, and only a recorded draw retained its objects.
  This wallpaper lets go of its multisample target between the start of the pass
  and the first draw. Render and compute encoders now own what they are given
  until the pass ends (`rw_hold`, `tests/test_metal_encoder_hold.py`).
- **Astronomy aborted** (`AegirPoster`): ClockKitUI sets one of the extended-range
  formats (`BGRA10_XR`, `BGR10_XR` and their sRGB forms, 552 to 555) without
  asking, and QuartzCore raised an exception because the device answered no to
  `supportsExtendedXR10Formats`. The formats are there since `boot-xr.img` and
  the xr set; its cards are right since boot 76 at the latest.

**PosterBoard crashed** when it worked out a wallpaper's average colour: the
switcher's card went black and "+" fell back to the lock screen. Core Image's
kernel waits with `air.simdgroup.barrier`, which the translator did not know. It
is a barrier of subgroup scope now (`air_intrinsics.c`,
`tests/test_metal_partial.py`). No crash since boot 57.

**Saved pictures of wallpapers were black**: the card in the switcher from the
second opening on, every card of the gallery, and the whole lock screen for a
moment after waking. The files were good, and so were the decoded pictures and
the textures (traced in boots 58 to 61). They are Display P3, so QuartzCore
draws them with a colour-matching shader, and only that shader failed:

- The shader enters one block from two places. Mesa's `nir_lower_goto_ifs` keeps
  a flag for that in a local variable.
- `b2l_drop_depth_writes` removes depth stores when a pass has no depth
  attachment. It knew them by `location == FRAG_RESULT_DEPTH`, which is 0. Every
  local variable has location 0 too, so the flags were removed.
- A branch on a missing flag is undefined, and the compiler deleted what was
  behind it. The whole shader became empty.

The check now also asks that the variable is a shader output
(`tests/test_metal_branches.py`). Any fragment shader with such a branch was
affected, not only this one.

Boots 63 to 65 show it fixed: the card on every opening, the lock screen after
sleep, and the gallery's Emoji, Kaleidoscope and Color cards and top icons.
The cards that were still empty then are the next section.

**One unexplained hang.** Boot 62, the first with this driver and so with an
empty shader cache, stopped at 134 s while the lock screen was pulled down. The
log ends without a panic or a GPU fault, and the boot loader reports a watchdog
reset (`/proc/reset_reason` in TWRP: `DPON`; a requested restart gives `RPON`).
The same steps went through in boots 63, 64 and 65.

### The last empty cards (boots 66 to 83, 2026-12-24)

**Stored previews outlive a fix.** A card can be wrong although the driver is
right, because two caches keep old pictures: PosterBoard's (`cache.db` under
`SnapshotCache.cachedb` of each descriptor) and the wallpaper's own (Weather:
`/private/var/mobile/Documents/snapshot-gallery.png`; Astronomy:
`Library/Caches/aegir-preview-*.png`). After a driver change that alters a
picture, both have to be made to miss, or the check looks at yesterday's image.

**One refused draw used to cancel the whole command buffer.** Every Weather
snapshot came out transparent, and iOS threw it away. The driver now leaves the
refused draw out, does the pass's clear, and runs the rest; the log still says
`the draw failed`. In boot 76 the snapshots were valid for the first time
(3 of 3). What was refused, and the rest of what VFX (Weather's renderer) needs:

- A buffer the shader names and does not read. `particle_quad_vert` declares the
  ribbon's neighbours (buffer 13) and looks at them for ribbons only. Metal lets
  the application leave it out. It reads as zeros now; a buffer the shader
  *writes* must still be there.
- The layout of an argument buffer, asked before the shader's helper functions
  are linked in (`newArgumentEncoderWithBufferIndex:`). The driver translated the
  module alone, stopped at the missing function and answered nil, so the
  background was never drawn. For a layout such a call may return anything
  (`layout_only`).
- Members of an argument buffer that are nil, buffers compared with null, the
  packed float formats 92 and 93, 1D array views, and pipelines without a
  fragment function (`tests/test_metal_unbound.py`).

**Unity's first look was black: out of memory.** The wallpaper makes a pair of
memoryless 4-sample targets (67 MB each) per look and keeps them all. Memoryless
means that no memory is behind them on Apple's GPUs; here each had its own, and
the process met its limit of 768 MB. Memoryless multisample textures of one shape
now share their memory, unless one pass uses two of them
(`tests/test_metal_driver.py`).

The third look stayed black for a similar reason one level up: in boot 77, 17
processes together met the limit of 2048 MB for all of them. That limit now
follows the memory size (`b2l_gpu_total_mb`), 3041 MB on this phone. In boot 78
the highest use was 1977 MB, nothing was refused, and every look was right.

**Result.** Weather's process was still stopped at the 10 s limit in boot 78, the
first with these shaders compiled, but it had stored its picture by then. Boot 79
(the same driver without the trace) showed all three Weather cards, Astronomy,
Unity and iOS 26, without a new crash report of Weather.

**Pride's first two cards** were not the graphics driver. PridePosterExtension
was killed while it made random numbers in `libcorecrypto`, whose pointer
authentication instructions trap on this processor. The library had been left
unconverted because a FIPS checksum covers its code; with the converted one
([arm64e-precompile.md](arm64e-precompile.md)) both cards are right in boot 80.

**Collections' pictures could not be decoded: a kernel bug.** Nothing attached to
an IOSurface was ever removed again, because `B2LSurface.cpp` lacked the calls
for it. A surface reused from a pool kept the clean aperture of the picture
before, and CMPhoto refuses one larger than the new picture (-16990, 345 times in
boot 80). Now in place: trap 8 (the values CoreVideo mirrors), trap 9 (the bulk
attachments, by mask), call 11 (one named value, or all but `IOSurfaceName` and
`CreationProperties`) and call 54, which names the mirrored values. No -16990
since boot 81 (`tests/test_surface_properties.py`; `b2l_surf_remove=0` undoes it).
"Error writing image data" from chronod is another matter:
there is no hardware HEVC encoder here.

**Then it was too slow.** VideoToolbox scales the pictures with Metal, tile by
tile, and sets up its scaler anew for each. CollectionsPoster was stopped at the
10 s limit in boots 81 and 82. Two causes in the driver:

- The same few kernels were translated 137 times in five seconds, 13 ms each. A
  compute pipeline now outlives its last user (16 unused ones are kept), and the
  same bitcode gets it back (`rwa_compute_create`, `tests/test_metal_kept.py`).
- 38 of 64 surface textures were refused, and each refusal sends the tile down a
  second path. The scaler writes four BGRA pixels at once through `RGBA32Uint`
  (123) over a quarter of the width; that is served now
  (`tests/test_metal_driver.py`). Format 540, both planes of a YCbCr picture as
  one texture, is still refused. Metal says yes to it for every Apple GPU without
  asking the driver, so the scaler tries it each time. A refusal costs nothing but a log
  line: VideoToolbox keeps a list (500, which converts the colours; 540, which gives the
  raw values of both planes; then one texture for each plane) and takes the next entry.

In boot 83 the process was not stopped, although the shader cache was empty after
the driver change, and the card shows its pictures. Every card of the gallery is
right in that boot.

**Shaders compiled again in every boot.** Metal throws its library cache away
after a restart, as its key holds the boot session. An iPhone hardly notices; here
backboardd and SpringBoard compiled 97 and 145 functions each time, and Weather
ran into the 10 s limit for creating a scene. The driver sets libCoreFSCache's own
switch `FS_CACHE_REUSE_ON_REBOOT=1`; both compile 2 now. `b2l_metal_keep=0` in the
boot arguments undoes it.

**Icons compiled again in every boot.** iconservicesagent runs as `_iconservices`
(276), so its Mali code went to `/private/var/tmp`, which iOS empties at every
start: 45 and 59 shaders again in boots 86 and 87 although the driver had not
changed, and meanwhile Calendar and Clock had empty faces. mobile's processes now
keep `b2l-mesa-cache-push-users` (open to all and sticky) in mobile's `Library`,
and every other user has a directory of its own in it. (`Library/Caches` is
0700, nobody else gets through it; tried in boots 88 and 89.) See
`b2l_cache_dir.h` and `tests/test_shader_cache_dir.py`. The temporary directory
stays as the way out.

**Calendar empty after every return home.** IconServices keeps no icon that changes, so
iconservicesagent draws Calendar and Clock again on each request, and RenderBox makes its
pipelines anew for it. The service gives Metal a cache folder of its own in the icon store
(`MTLSetShaderCachePath`) but never makes it; Metal makes only the level below, cannot
open the file, and had some 55 functions specialised again each time (5 of them 0.6 to
1.4 s long). An iPhone does not notice, as it finds them compiled for its own GPU. The
driver makes the folder for users without a home: the icon is there about 2 s after
the home gesture, not 5 to 6 s (boot 122; Clock was right at once).

**Health was killed in the background: command buffers without a commit.** Health asks
for a command buffer in every frame, before it looks whether there is anything to draw.
The driver holds a buffer that was never committed for 30 s, because QuartzCore may still
commit it late, and the buffer kept its place among the queue's 64 as well. After 64
such frames the main thread waited in `-commandBuffer` and FrontBoard stopped the app
after 10 s (0x8BADF00D). Now only the buffer is held; its place goes back when nobody
but the driver refers to it, and it can still be committed. `tests/test_metal_driver.py`
drops 200 (91 s before, no wait now). Boot 118: Health was opened six times and
survived, without a report.

**An hour of apps** (boots 116 and 117, then 11 min in boot 122): 211 openings of up to
39 apps, no GPU fault, no freeze. Calendar and Home were left out, they ask for permissions.
Still crashing, and not graphics: `axassetsd` (wants a peer signed by its own team),
`fileproviderd` (an assertion about the volume, probably because it is HFS); both come back
by themselves. **All icons can be late after a start**: in boot 123 none was there 23 s
after unlocking, and all were 12 s later; boots 124 and 125 had them at once.

**Filled paths were missing.** With Control Center's default layout back, seven of its
round buttons had no symbol, the volume slider had none, and the rotation lock was
only the body of a lock. All of them are `CAShapeLayer`s. QuartzCore turns a path into
horizontal spans and draws those as `MTLPrimitiveTypeLine`
(`CA::OGL::MetalContext::draw_lines`). Our rasterizer state left `line_width` at 0,
Panfrost writes it into the job as it is, and a line of width 0 covers no pixel. Lines
and points are 1 wide now, as in Metal. No test on the Mac had seen it because
softpipe does not look at the width; `tests/test_metal_lines.py` reads it from the job.

**A fault message for every surface.** QuartzCore asks for a surface's list of shared
events (`IOSurfaceQueryTransactionList`, call 58) whenever it draws one. Our kernel
refused the call, and each refusal was a fault with a state dump in iOS's log: 6031 in
the 150 s of boot 90. No event is ever put on a surface here, so the answer is an empty
list now (`tests/test_surface_transactions.py`); QuartzCore goes the same way for an
empty list as for none. Boot 93: no fault, and 2042 log lines from backboardd, not 13683.

**The other surface calls.** Refused as well until boot 94 were calls 17 and 18 (tell me
when this surface is free; take it back), 21, 40, 41 and 43. They are in
`b2l_surface_notify.h` now (`tests/test_surface_notify.py`; `b2l_surf_notify=0` undoes
it). In boot 95 the notices were sent and only two calls were still refused, both on
purpose: 32 is for Apple's own GPU driver, and iconservicesagent copes with the refusal;
36 attaches shared events to surfaces, which this kernel does not have. Not covered: no
notice is sent for a surface that became free because its user died.

**One HEIC picture never decoded: a kernel bug.** A coded picture is a multiple of the
coding block, so 240x312 pixels are decoded into 240x320 and the rest is hidden.
CoreVideo asks for such a buffer with `IOSurfacePlaneExtendedPixelsOnRight`, `Bottom`,
`Left` and `Top`, and reads them back from the kernel's description of the surface. Ours
always said 0, so VCPHEVC refused the buffer ("needs to be at least 240x320, but got
240x312"). `b2l_surface_extended` in `B2LSurface.cpp` reads the four values for the
surface and for each plane (`tests/test_graphics_boundaries.py`, `tests/test_xr_formats.py`).
Any HEIC with a size that is no multiple of the block was affected. Boot 97, with the
saved previews of Collections removed so that it had to decode again: the decoder served
it without an error (boots 80 to 82: four refusals each).

**The grey line under the battery** on the lock screen is iOS's own handle for
Control Center (`controlCenterGrabberView`). Its place comes from a table of
iPhone models, which this screen is not in. Nothing is drawn wrongly.

**The driver on the Mac.** `tests/test_metal_driver.py` builds the Objective-C
driver itself for macOS and runs it on softpipe and on the Mali model. What a
single program draws on the phone can be traced:
`scripts/build-metal.py --trace WeatherPoster` makes a driver that logs every
draw of that process with the middle pixel of its target. It is slow and not for
daily use.

**The interface restarted: no address for a buffer.** In boot 99 backboardd died in
`panfrost_draw_vbo`, writing to address 0. Most likely the kernel had refused a buffer (it
did not log that yet; boot 100 logged eight refusals on the same way), and nothing in
Panfrost looks whether its pool got any memory. Three changes: the kernel's search
for addresses, which was the cause ([gpu-compositor.md](gpu-compositor.md), Addresses);
1280 MiB for one client, not 768 (backboardd came to 796 in boot 101); and in patch 112
a batch that finds no memory is left out, and the log says `a pass left out`, instead of
taking the process down. The same test runs the driver out of memory after 0, 1, 2 ...
buffers. Boot 101, along the way that crashed in boot 99: nothing refused, no restart.

### Pictures without a copy, and waiting for the GPU

Written 2026-12-23, on the phone since boot 98 (2026-12-24). Boots 98 to 101 showed
every frame in place: 3193 in boot 101, no copy, one fallback. In boots 98 and 99 a frame
waited 2.5 ms on average for the panel, where a copy had cost 3.8 to 4.6 ms of a CPU's time.

**Scan-out from surfaces** (`b2l_scanout=1`, off by default, on this phone's card). In boots 33 to 41
every frame was copied into the panel memory, 3.3 ms on average and up to 20 ms.
With the switch on, `B2LSurface.cpp` sets three blocks of contiguous memory
under 4 GiB aside at start-up and gives them to backboardd's whole-screen
surfaces; a freed surface returns its block. `B2LFramebuffer.cpp` then points
the display controller at the surface (`b2l_scanout.h`):

- Build 0148 tried this and the panel never followed. It set one window's bit in
  `SHADOW_REG_UPDATE_REQ` (0x60) without the global bit 31.
- The flip does not wait. The surface that was replaced is still read until the
  next frame starts, so a GPU job or a CPU write lock that names it waits then.
- The first flip is made only if the display's registers are as the boot chain
  leaves them. If the display does not follow within 100 ms, the log says so
  with the raw registers and every later frame is copied as before.
- A frame that cannot be shown in place (several layers, part of the screen) is
  put together in the panel memory first, starting from the picture on screen,
  and the display changes over once it is complete.
- Blanking works in this mode. A panic points the display back at the panel
  memory, where its text is drawn.

It may not raise the frame rate: ios-b1lte measured waits of 6 to 9.5 ms for the
panel, more than our copy costs. The `PERF` line has `flips`, `fallbacks` and
`take_ms`.

**Waiting for the GPU.** Our driver runs a job to its end inside the submitting
call, so a process cannot meet its own surface half drawn, but another one could.
`IOSurfaceLock` (up to 500 ms) and the copy to the panel (up to 100 ms) now wait
for running jobs that name the surface.

**Use counts.** `IOSurfaceIsInUse()` reads two words at +0x18 of the surface's
shared page, and our kernel never wrote them: every surface looked free, and a
pool could hand out one that was still being shown elsewhere. The two use-count
traps now keep them, per process, so a process that dies gives its counts back
(`b2l_surface_use.h`). `b2l_surf_use=0` restores the old answer.

## Verification

Done on the host:

- `tests/test_metal_signature.py`: the arguments of stitchable functions
  against Metal's own answers (183 values), and the Core Image call that
  crashed, which must crash without the driver's answer and give the same
  kernels as an untouched Mac with it. Needs macOS.
- `tests/test_metal_webgl.py`: this Mac's ANGLE over the driver, pictures against
  Apple's Metal on softpipe (which has no `gl_FrontFacing` and `gl_PointCoord`), and
  the jobs on the Mali model. Needs macOS with a GPU.
- `tests/test_metal_empty_slots.py`: a texel fetch beside an empty sampler slot, pixels on
  softpipe and the descriptors on the Mali model; and the driver without memory.
- `tests/test_metal_ra.py`: a kernel that needs hundreds of spill rounds; with
  `B2L_RA_CHECK` the library builds every interference graph from nothing as
  well and tries the registers one by one, and nothing may differ. Besides, 369
  fragment shaders of RenderBox, QuartzCore, VectorKit, SpriteKit and the
  wallpapers went through the old and the new library: 295 compile and draw with
  both, and the output, code included, is the same for all.
- `tests/test_metal_partial.py`: 16 grids that do and do not divide into their
  threadgroups; the same threads run as on Metal, and each is told the same
  positions, sizes and index.
- `tests/test_metal_struct.py`: a kernel with textures and samplers inside
  returned structs, run by Metal and on softpipe: the same 256 floats. Needs
  macOS.
- `tests/test_metal_clip.py`: two clip distances and a packed colour, every
  pixel checked on softpipe; for the Mali, the discard and the interpolation.
- `tests/test_metal_kept.py`: the same bitcode gives the same compute pipeline,
  another function constant another one, and every value stays right while unused
  pipelines are thrown out.
- `tests/test_metal_blend.py`: 27 blend states against Metal's arithmetic, the
  blend colour's four factors included, and 8 that must be refused.
- `tests/test_metal_fetch.py`: a shader that reads its render target, compiled
  for the Mali with one sample and with four. Looks at the read and at the
  job's per-sample flag; nothing runs.
- `tests/test_metal_branches.py`: a fragment shader with a block entered from
  two places and a depth store, drawn without a depth attachment. Every pixel is
  checked on softpipe; the Mali compiler must keep both comparisons.
- `tests/test_metal_tables.py`: three constant tables at an index the compiler
  does not know, checked by value on softpipe (except the byte table: softpipe's
  translator misplaces 8-bit constants), and compiled for the Mali, where no
  access to scratch memory may be left. A table over 1 KiB has to be written
  before it is read.

- `tests/test_mali_bo.py`: the buffer bookkeeping with two clients. Each
  names only its own buffers. Submits that name another's buffer, or whose
  chain lies in another's buffer, are refused. Imports of one surface get one
  handle per client. A client's handles can be listed and freed. The old
  single-client calls are owner 0. It also checks the kernel source: every
  buffer call goes through the owner, the drawing client and the type 1
  clients still exclude each other, and the plug-in is named only with
  `b2l_metal=1`.
- `tests/test_shader_cache_dir.py`: which directory the Mali code of each user
  goes to, also when `Library` or `Library/Caches` is closed to it.
- `tests/test_wimg_ram.py XNU`: uncached pages of every RAM range of boot 28 are
  normal memory; fails on the kernel without patch 0081.
- `tests/test_mali_fault.py`: the report on a failed chain.
- `tests/test_metal_lines.py`: lines and points are one pixel wide in the job, and
  the spans of a filled path cover the right pixels.
- `tests/test_metal_levels.py`: a shader of this repository's own writes every mip
  level of a texture, the level taken at run time; every texel is checked on
  softpipe, and it is compiled for the Mali-G76.
- `tests/test_exec_gpu_ui.py`: `b2l_metal=1` leaves backboardd without the
  translator and the GLES library.
- `tests/test_metal.py`:
  - `b2l_metal_say.c`: lines taken, cut and capped; other names unchanged.
  - The root install, including dry run, verify and refusal of wrong images.
  - The names that must agree between the kernel, the build and the plug-in.
  - `air_metal_test` on the system's `default.metallib` through softpipe. It
    translates, compiles and dispatches a kernel and checks the texels it
    writes.
- The kernel builds (DEVELOPMENT, ARM64, B2L) with these changes. The arm64e
  set builds, and none of its images imports `sysctlbyname`.

Finding a refused or empty shader without the phone:

- `ninja -C BUILD/build-host src/compiler/air/air2nir`, then
  `air2nir --report X.metallib` lists what the translator refuses.
- `BIFROST_MESA_DEBUG=shaders` with `B2L_METAL_FAKE=1 RWA_SOFTWARE=0` prints the
  Mali code. `scripts/build-metal.py --target host --debug` into a directory of
  its own adds `NIR_DEBUG=print_fs`, the shader after every pass.
- softpipe draws nothing for a shader with a `half` output. Use `float` in tests
  that look at pixels.

Not done:

- Several processes on the GPU at once on real hardware.
- Most other metallibs fail on softpipe for known softpipe limits (16-bit
  conversions, `llvm.minnum.f16`, some texture types). That says nothing
  about Panfrost.

## Device test plan

1. Build the kernel and the set, and install the set into the root image
   (`--metal`).
2. Boot with `b2l_metal=1 b2l_gpu_apps=0`: backboardd only. Expect, in the
   diag log:
   - `IOAcceleratorES published, Metal plug-in B2LMetal`;
   - `buffer-object client 1 opened by pid <backboardd>`;
   - `b2l-plugin: backboardd (pid ...) asks for a device` and `device made`.
   - No `GPU UI: library selected` line.
3. If backboardd draws, boot with `b2l_metal=1` alone and watch the client
   count rise as apps open Metal.
4. Fallback: without `b2l_metal`, the boot must be exactly as before
   (translator in backboardd, no plug-in name).

## Open points

- **Licence of Scion.** ios-b1lte gives no upstream link for Scion. The MIT
  licence file says "the HakiOS authors".
- **Not taken from ios-b1lte:**
  - `hakios-drm`: it has no licence. Ours is `b2l_drm.c` plus
    `b2l_drm_metal.c`.
  - The Mali kernel files: `b2l_mali_core.c` and `B2LFramebuffer.cpp` may be
    GPL-derived, by ios-b1lte's own notice.
  - The kernel side here is written from the interface only.
- **The 0x51 faults.** Code that reached memory too late would explain them, and
  uncached buffers would then end them. That is a guess until a boot shows it.
- **SBRendererService** aborted at every boot without a device (NeutrinoCore's
  `NUDevice` insists on one). It is off the deny list since 2026-12-23. In
  boot 31 it got the device and crashed later, in CoreImage (see "Boot 31 and
