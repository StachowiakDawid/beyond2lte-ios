# GPU compositor: Core Animation's OpenGL ES renderer on the Mali-G76

Status: host-side only. Written and host-tested on 2026-11-22.
**Nothing here has run on the phone.** It is off unless the
boot argument `b2l_gles=1` is set. See [Verification](#verification) for what
was and was not checked, and [Device test plan](#device-test-plan).

## Why a second GPU path

The [translation layer](gpu-translation-layer.md) hooks
`CA::OGL::SWContext::draw_elements` and moves the draws it has proven to the
GPU with this project's own shaders. Everything else stays on the CPU: blurs,
masks, vibrancy, and every draw kind nobody has written a shader for.

QuartzCore still ships a complete OpenGL ES renderer, `CA::OGL::GLESContext`.
It is what `CARenderer` uses for an `EAGLContext`. If the window server's
context is that class, every draw Core Animation knows becomes a GL call, and
a GL driver for the Mali does the rest. The driver exists: Mesa's Panfrost
supports the G76 (Bifrost, architecture 7). What is missing is everything
between the two, which is this document.

The translator stays. It is the default GPU path, and the fallback when this
one is off or fails.

## Layers

```
backboardd
  CA::WindowServer::Server::sw_renderer()      entry wrapped by libb2l-gles
    CA::OGL::GLESContext                        QuartzCore's own class, unchanged
      GL calls through a "macro context":       a table of function pointers
      EAGL calls: attachImage:toCoreSurface:,   on an Objective-C object
                  texImageIOSurface:...
  ---------------- libb2l-gles.dylib ----------------
    b2l_ca_hook.c      wraps three QuartzCore entries
    b2l_eagl.c         the object and the table Core Animation calls
    b2l_gl.c           contexts, IOSurface textures (Mesa frontend)
    Mesa 25.0.7        GL state tracker, GLSL compiler, Panfrost (Bifrost)
    b2l_drm.c          the libdrm calls Panfrost makes
    b2l_drm_iokit.c    ... carried out on the B2LMali buffer-object client
  ---------------- IOKit user client, type 1 ----------------
kernel
  B2LMali.cpp          buffer objects, IOSurface import, job chains
  b2l_mali_bo.h        address arena, handle table, job results
  b2l_mali_core.h      power, reset, MMU, job slots (unchanged)
Mali-G76 MP12
```

### Kernel: the buffer-object client

`B2LMali` gains a second user client, opened with type 1. It refuses to open
unless `b2l_gles=1`. It shares the runtime of the drawing client (page tables,
core power, idle timer, ACPM clock) and the two exclude each other: whichever
opens first owns the GPU until it closes.

What Panfrost needs from a kernel, and what it gets here
(`xnu-overlay/iokit/Kernel/arm/b2l_mali_uapi.h`):

| Panfrost (Linux DRM) | Here |
| --- | --- |
| `GET_PARAM` | `kB2LMaliBoInfo`: the identification registers, read once |
| `CREATE_BO`, `GET_BO_OFFSET` | `kB2LMaliBoCreate`: wired, zeroed memory at a GPU address the kernel picks |
| `MMAP_BO` + `mmap` | `IOConnectMapMemory64` with the handle as the memory type |
| GEM close | `kB2LMaliBoFree` |
| PRIME import of a dma-buf | `kB2LMaliBoImport`: an IOSurface by id, mapped whole, held until freed |
| `SUBMIT` | `kB2LMaliBoSubmit`: one job chain, run to completion |
| `WAIT_BO`, sync objects | `kB2LMaliBoWait` and the job number each submit returns |
| `MADVISE` | not needed: nothing is ever purged |

Decisions:

- **Addresses.** Buffer objects live in `0x44000000..0xC0000000` (1984 MiB),
  below 4 GiB as on Linux. That span needs 992 last-level tables, which fits
  the 1024 tables (4 MiB, contiguous) the runtime already allocates on the
  device. The arena is a bitmap, one bit per page, first fit from a moving
  hint so a freed address is not the next one handed out.
- **Jobs are synchronous.** `kB2LMaliBoSubmit` returns when the chain has
  finished, as the drawing client's submit does. Panfrost's two submits per
  frame (vertex/tiler, then fragment) therefore run in order with no
  scheduler. Each gets a job number; the last 64 results are kept, so a
  "fence" is a number and waiting on it returns at once. An asynchronous
  queue can be added behind the same interface.
- **Tiler heap.** Panfrost reserves a large growable heap and Linux backs it
  on page faults. Here its address range is reserved in full and the first
  `b2l_gles_heap_mb` (default 32, what the translator uses) are backed. A
  frame that needs more faults and is reported.
- **Page entries are shareable.** The d200p fork reported that a
  tiler job read stale vertex output until GPU pages were mapped shareable.
  Linux's io-pgtable gives Mali pages the outer-shareable encoding (2). This
  client uses 2 unless `b2l_gpu_pt_sh` says otherwise; the drawing client's
  default (0) is unchanged.
- **TLB.** The whole address space is flushed after every power-up and before
  the first job after any mapping changed. Region flushes are not relied on.
- **CPU caches.** `COHERENCY_FEATURES` is 0 on this GPU. Memory of our own is
  cleaned and invalidated by the userspace library before each job (it knows
  which buffers the CPU can reach). IOSurfaces are handled in the kernel:
  before a job, each import whose seed moved since it was last cleaned; after
  a fragment job, each import marked as a render target, so the CPU does not
  read lines it cached before the GPU wrote them.
- **Limits.** 4096 handles; `b2l_gles_bo_mb` (default 768) MiB of our own
  memory; imports count only against the address arena.

### Userspace: libdrm

Panfrost in Mesa 25.0 makes 17 distinct libdrm calls and 7 Panfrost ioctls
through `drmIoctl`. `userspace/gles/b2l_drm.c` implements exactly those on a
small backend interface (`struct b2l_drm_backend`): the IOKit backend on the
phone, an in-process stand-in built from the same `b2l_mali_bo.h` in the host
tests. Mesa is built against libdrm's own `xf86drm.h` (fetched, MIT) and a
pkg-config file that points at this implementation.

Sync objects live entirely in the library: a submit signals its `out_sync`
when the kernel returns. A "prime fd" for an IOSurface is a descriptor on
`/dev/null` that the library remembers the surface id for; `drmPrimeFDToHandle`
turns it into `kB2LMaliBoImport`.

Mesa maps buffers with `mmap` on the DRM descriptor. One two-line patch
redirects that call and its `munmap` to the library
(`userspace/gles/patches/`).

### Userspace: Mesa

Mesa 25.0.7 is the newest release whose Panfrost builds without an OpenCL C
compiler; later ones precompile shaders with LLVM. It is fetched at build time
(version and SHA-256 pinned in `scripts/build-gles.py`), unpacked into an
ignored directory and cross-built with meson: Gallium Panfrost, OpenGL ES 2/3,
no EGL, GLX, GBM, LLVM, zstd or shader cache. EGL is left out because Mesa's
EGL needs its DRI loader and a DRM device node; a small Gallium target of our
own (`userspace/gles/b2l_gl.c`, in the manner of Mesa's OSMesa frontend)
creates the Panfrost screen on the libdrm above and exposes what the EAGL
layer needs: contexts, making one current, the GL dispatch table, and binding
an IOSurface to a texture (`resource_from_handle` + `st_context_teximage`).

The result is one library, `libb2l-gles.dylib`, arm64e, built with the same
pointer-authentication switches as `b2l-gpu.dylib` and ad-hoc signed.

### Userspace: the EAGL layer

`GLESContext` asks its `EAGLContext` for four things (found by reading the
local 23G90 QuartzCore; nothing of it is in this repository):

- `-API`, which must answer 3;
- `-getMacroContextPrivate`: a structure whose first word is passed back as
  the first argument of every call, followed by the GL function table of
  Apple's `gliDispatch.h`. QuartzCore uses about 60 of its 975 entries;
- `-attachImage:toCoreSurface:invertedRender:`: give the texture bound to a
  target an IOSurface as its storage (display buffers);
- `-texImageIOSurface:target:internalFormat:width:height:format:type:plane:invert:`:
  the same for layer contents and render targets.

`userspace/gles/b2l_eagl.c` makes that object at run time with the Objective-C
runtime's C interface, so the library carries no compiled class. The table is
generated at build time by `scripts/gen-gles-tables.py` from the macOS SDK's
`gliDispatch.h` on the build machine: entry order from the header, our
functions where `b2l_eagl.c` has one, a logging stub everywhere else. The
generated header also declares each implemented entry with the SDK's own
prototype, so a wrong argument list fails to compile. Neither the header nor
anything generated from it is committed.

Differences between what Core Animation asks for and what Mesa offers are
absorbed in the entries: ARB shader-object names map to GLES 2 calls, BGRA
uploads, Apple-only enums.

### Userspace: pointing Core Animation at it

iOS 26's window server tries Metal and falls back to
`CA::WindowServer::Server::sw_renderer()`, which builds a `SWContext`. The
library wraps three QuartzCore functions, found by symbol name in the local
cache by `scripts/gen-gles-tables.py` (addresses, entry instructions and the
few structure offsets go into an ignored generated header, guarded by the
cache UUID and the entry bytes at run time):

1. `Server::sw_renderer()`. On the first call that creates the renderer, the
   wrapper lets the original build its software context and renderer, then
   makes a `GLESContext` with QuartzCore's own `gles_new_context` on our EAGL
   object and puts it in the software context's place. Any failure leaves the
   software context where it is.
2. `CA::OGL::Context::push_surface()`. The GLES path never lists its display
   surfaces on the context's surface list, and `push_surface` asserts that
   they are (the same assertion `scripts/patch-ca-software-surface.py` fixes
   for the software context). The wrapper lists an unlisted surface for the
   duration of the call. It is not left listed, because the GLES context
   frees display surfaces without unlisting them.
3. The block in `CA::IOMobileFramebuffer::swap_begin()`, which the translator
   already hooks for the same reason: everything drawn must have reached the
   GPU and finished before the framebuffer driver reads the surface.

## Switching it on, and falling back

| Argument | Default | Meaning |
| --- | --- | --- |
| `b2l_gles=1` | 0 | Load `libb2l-gles` into backboardd and let its type 1 client open |
| `b2l_gles_retry=1` | 0 | Try again after backboardd restarts in the same boot |
| `b2l_gles_heap_mb=N` | 32 | Backed part of the tiler heap |
| `b2l_gles_bo_mb=N` | 768 | Limit on buffer-object memory |
| `b2l_gles_flags=N` | 0 | Passed to the library: 1 no self-test, 2 no IOSurface import (upload instead), 4 log every GL error, 8 trace entries |

All are read when backboardd is started, so a test plan's `bootarg` step can
set them.

Fallback, in order:

- `b2l_gles` absent or 0: nothing of this is loaded; backboardd starts exactly
  as on `d200p-features`.
- The library is missing, the cache is not 23G90, an entry does not match, the
  GPU client does not open, Mesa does not start, or the self-test fails: the
  software context stays. The translator stands down whenever `libb2l-gles` is
  loaded, so this case is the plain CPU path.
- backboardd dies with the GLES context in use: the kernel gives the library
  to the first backboardd of a boot only. The restarted one gets the
  translator as before.
- `b2l_gpu_ui=0` turns off both GPU paths: neither library is loaded.

## Packaging

`scripts/build-gles.py` builds everything into `out/gles/` (ignored). The
library reaches the phone in one of two ways:

- **In BOOT** (what the unattended tests use): `--payload` writes
  `bsd/kern/b2l_gles_payload.h` into the XNU tree, and the kernel publishes
  it as `/usr/local/lib/libb2l-gles-<hash>.dylib` next to the translator's
  library. A kernel built without that header simply has no GLES library.
- **In the root image**: `scripts/prepare-ios-root.py --gles-library` copies
  it to `/usr/local/lib/libb2l-gles.dylib`. The kernel uses this copy when it
  carries no payload.

## Verification

See the end of this file; it is filled in by the commits that add each part.

## Device test plan

See the end of this file.
