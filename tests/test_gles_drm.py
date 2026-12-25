#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause
"""The libdrm that Panfrost is built against (userspace/gles/b2l_drm.c), on the host.

Runs the real library against the stand-in for the kernel's buffer-object
client (b2l_drm_fake.c, which uses the kernel's own b2l_mali_bo.h): every
Panfrost ioctl, buffer mappings and their reference counts, which buffers are
cleaned in the CPU caches before a job, sync objects, IOSurface import by
"prime descriptor", and the errors each call must give.

Needs the headers of Mesa and libdrm that scripts/build-gles.py fetches
(--fetch-only is enough). Without them it says so and is skipped.
"""
from pathlib import Path
import os, subprocess, sys, tempfile
ROOT = Path(__file__).resolve().parents[1]
OUT = Path(os.environ.get('B2L_GLES_OUT', ROOT / 'out/gles'))
MESA = next(iter(sorted((OUT / 'src').glob('mesa-*'))), None) if (OUT / 'src').exists() else None
if MESA is None or not (OUT / 'prefix/include/xf86drm.h').exists():
    print(f'gles drm tests SKIPPED: no fetched sources in {OUT} (run scripts/build-gles.py --fetch-only)')
    sys.exit(0)
TEST = r'''
#include <assert.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>
#include <xf86drm.h>
#include "drm-uapi/panfrost_drm.h"
#include "b2l_drm.h"
#include "b2l_drm_fake.h"
#include "b2l_mali_bo.h"

static int fd;
static struct b2l_drm_fake_counts counts(void) { struct b2l_drm_fake_counts c; b2l_drm_fake_get_counts(&c); return c; }
static struct b2l_drm_stats stats(void) { struct b2l_drm_stats s; b2l_drm_get_stats(fd, &s); return s; }
static uint32_t create(uint64_t size, uint32_t flags, uint64_t *va) {
 struct drm_panfrost_create_bo req = { .size = (uint32_t)size, .flags = flags };
 assert(drmIoctl(fd, DRM_IOCTL_PANFROST_CREATE_BO, &req) == 0);
 if (va) *va = req.offset;
 return req.handle;
}
static void *map(uint32_t handle, size_t size) {
 struct drm_panfrost_mmap_bo req = { .handle = handle };
 assert(drmIoctl(fd, DRM_IOCTL_PANFROST_MMAP_BO, &req) == 0);
 return b2l_drm_mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, (long long)req.offset);
}
static uint32_t job_status = 1;
static uint32_t on_job(const struct b2l_drm_fake_job *job, const uint32_t *handles) { (void)job; (void)handles; return job_status; }

int main(void) {
 /* No device yet: every call fails cleanly, and log lines are kept. */
 uint32_t h = 0; int sync_fd = -1;
 struct drm_panfrost_get_param param = { .param = DRM_PANFROST_PARAM_GPU_PROD_ID };
 assert(drmIoctl(3, DRM_IOCTL_PANFROST_GET_PARAM, &param) == -1 && errno == EBADF);
 assert(drmGetVersion(3) == NULL && drmSyncobjCreate(3, 0, &h) == -1 && !b2l_drm_is_device(3) && !b2l_drm_info(3));
 b2l_drm_logf("early %d", 1);

 fd = b2l_drm_fake_open();
 assert(fd >= 0 && b2l_drm_is_device(fd) && !b2l_drm_is_device(fd + 1) && !b2l_drm_is_device(-1));
 assert(counts().log_lines == 1 && !strcmp(counts().last_log, "early 1"));
 assert(b2l_drm_fake_open() == -1 && errno == EBUSY);            /* one device per process */
 assert(b2l_drm_info(fd)->gpu_id == 0x72110000u && b2l_drm_info(fd)->abi == B2L_MALI_BO_ABI);

 /* What Panfrost reads to choose its code paths. */
 drmVersionPtr v = drmGetVersion(fd);
 assert(v && !strcmp(v->name, "panfrost") && v->version_major == 1 && v->version_minor == 2 && v->name_len == 8);
 drmFreeVersion(v); drmFreeVersion(NULL);
 assert(drmIoctl(fd, DRM_IOCTL_PANFROST_GET_PARAM, &param) == 0 && param.value == 0x7211);
 param.param = DRM_PANFROST_PARAM_GPU_REVISION; assert(!drmIoctl(fd, DRM_IOCTL_PANFROST_GET_PARAM, &param) && param.value == 0);
 param.param = DRM_PANFROST_PARAM_SHADER_PRESENT; assert(!drmIoctl(fd, DRM_IOCTL_PANFROST_GET_PARAM, &param) && param.value == 0x770077);
 param.param = DRM_PANFROST_PARAM_TILER_FEATURES; assert(!drmIoctl(fd, DRM_IOCTL_PANFROST_GET_PARAM, &param) && param.value == 0x809);
 param.param = DRM_PANFROST_PARAM_MMU_FEATURES; assert(!drmIoctl(fd, DRM_IOCTL_PANFROST_GET_PARAM, &param) && param.value == 0x2830);
 param.param = DRM_PANFROST_PARAM_TEXTURE_FEATURES3; assert(!drmIoctl(fd, DRM_IOCTL_PANFROST_GET_PARAM, &param) && param.value == 0xffffffffu);
 param.param = DRM_PANFROST_PARAM_JS_FEATURES15; assert(!drmIoctl(fd, DRM_IOCTL_PANFROST_GET_PARAM, &param) && param.value == 0);
 param.param = DRM_PANFROST_PARAM_SYSTEM_TIMESTAMP; assert(drmIoctl(fd, DRM_IOCTL_PANFROST_GET_PARAM, &param) == -1 && errno == EINVAL);
 assert(drmIoctl(fd, 0x12345678, &param) == -1 && errno == ENOTTY);
 assert(drmIoctl(fd, DRM_IOCTL_PANFROST_GET_PARAM, NULL) == -1);

 /* Buffers: sizes round up, flags translate, the heap is partly backed. */
 uint64_t va_a, va_b, va_heap;
 uint32_t a = create(100, PANFROST_BO_NOEXEC, &va_a), b = create(8192, 0, &va_b);
 uint32_t heap = create(128u << 20, PANFROST_BO_NOEXEC | PANFROST_BO_HEAP, &va_heap);
 assert(a && b && heap && va_a >= 0x44000000ull && va_b == va_a + 4096 && va_heap + (128ull << 20) <= 0xfe000000ull);
 assert(b2l_drm_fake_flags(a) == 0 && b2l_drm_fake_flags(b) == B2L_BO_EXEC && b2l_drm_fake_flags(heap) == B2L_BO_HEAP);
 assert(counts().live == 3 && counts().own_bytes == 4096 + 8192 + (32ull << 20));
 assert(stats().buffers == 3 && stats().mapped == 0 && stats().buffer_bytes == counts().own_bytes);
 struct drm_panfrost_create_bo bad = { .size = 4096, .flags = 4 };
 assert(drmIoctl(fd, DRM_IOCTL_PANFROST_CREATE_BO, &bad) == -1 && errno == EINVAL);
 bad.flags = 0; bad.size = 0; assert(drmIoctl(fd, DRM_IOCTL_PANFROST_CREATE_BO, &bad) == -1 && errno == EINVAL);
 b2l_drm_fake_fail_creates(1, ENOMEM); bad.size = 4096;
 assert(drmIoctl(fd, DRM_IOCTL_PANFROST_CREATE_BO, &bad) == -1 && errno == ENOMEM && counts().live == 3);
 struct drm_panfrost_get_bo_offset where = { .handle = b };
 assert(!drmIoctl(fd, DRM_IOCTL_PANFROST_GET_BO_OFFSET, &where) && where.offset == va_b);
 where.handle = 999; assert(drmIoctl(fd, DRM_IOCTL_PANFROST_GET_BO_OFFSET, &where) == -1 && errno == ENOENT);

 /* Mappings: one per buffer however often it is asked for, and the stand-in's
  * memory is what the GPU address resolves to. */
 uint8_t *pa = map(a, 4096), *pb = map(b, 8192);
 assert(pa != MAP_FAILED && pb != MAP_FAILED && pa == b2l_drm_fake_address(va_a) && pb == b2l_drm_fake_address(va_b));
 assert(map(a, 4096) == pa && counts().maps == 2 && stats().mapped == 2 && stats().mapped_bytes == 12288);
 memset(pa, 0x11, 4096); memset(pb, 0x22, 8192);
 assert(b2l_drm_munmap(pa, 4096) == 0 && counts().maps == 2);     /* still mapped once */
 assert(map(b, 8193) == MAP_FAILED && errno == EINVAL);
 struct drm_panfrost_mmap_bo no = { .handle = 999 };
 assert(drmIoctl(fd, DRM_IOCTL_PANFROST_MMAP_BO, &no) == -1 && errno == ENOENT);
 assert(b2l_drm_mmap(NULL, 4096, PROT_READ, MAP_SHARED, fd, 999ll << 12) == MAP_FAILED);
 /* What is not the device's is the system's. */
 void *anon = b2l_drm_mmap(NULL, 16384, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1, 0);
 assert(anon != MAP_FAILED); memset(anon, 1, 16384);
 assert(b2l_drm_munmap(anon, 16384) == 0);

 /* Jobs: the mapped buffers a job names are cleaned first, the others not. */
 b2l_drm_fake_on_job(on_job);
 uint32_t out_sync = 0, unsignaled = 0;
 assert(!drmSyncobjCreate(fd, 0, &out_sync) && !drmSyncobjCreate(fd, 0, &unsignaled) && out_sync && unsignaled != out_sync);
 assert(drmSyncobjWait(fd, &out_sync, 1, INT64_MAX, 0, NULL) == -1 && errno == ETIME);
 uint32_t list[3] = { a, b, heap };
 struct drm_panfrost_submit submit = { .jc = va_a + 64, .bo_handles = (uintptr_t)list, .bo_handle_count = 3, .out_sync = out_sync };
 assert(drmIoctl(fd, DRM_IOCTL_PANFROST_SUBMIT, &submit) == 0);
 assert(counts().jobs == 1 && counts().fragment_jobs == 0 && counts().flush_calls == 2 && counts().flush_bytes == 12288);
 assert(drmSyncobjWait(fd, &out_sync, 1, 0, DRM_SYNCOBJ_WAIT_FLAGS_WAIT_ALL, NULL) == 0);
 uint32_t both[2] = { unsignaled, out_sync }, first = 9;
 assert(drmSyncobjWait(fd, both, 2, 0, 0, &first) == 0 && first == 1);
 assert(drmSyncobjWait(fd, both, 2, 0, DRM_SYNCOBJ_WAIT_FLAGS_WAIT_ALL, NULL) == -1 && errno == ETIME);
 submit.requirements = PANFROST_JD_REQ_FS; submit.jc = va_b; submit.out_sync = 0;
 assert(drmIoctl(fd, DRM_IOCTL_PANFROST_SUBMIT, &submit) == 0 && counts().fragment_jobs == 1 && counts().flush_calls == 4);
 b2l_drm_set_flush_mode(fd, 1);
 assert(drmIoctl(fd, DRM_IOCTL_PANFROST_SUBMIT, &submit) == 0 && counts().flush_calls == 4);
 b2l_drm_set_flush_mode(fd, 0);
 assert(stats().submits == 3 && stats().failed == 0 && stats().flushed_bytes == 24576);
 /* The second job of a batch is marked: its buffers were cleaned for the first. The next batch cleans again. */
 submit.requirements = PANFROST_JD_REQ_FS | B2L_JD_REQ_CLEANED;
 assert(drmIoctl(fd, DRM_IOCTL_PANFROST_SUBMIT, &submit) == 0 && counts().flush_calls == 4 && counts().fragment_jobs == 3);
 assert(stats().flush_skipped == 1 && stats().flushed_bytes == 24576 && stats().submits == 4);
 submit.requirements = PANFROST_JD_REQ_FS;
 assert(drmIoctl(fd, DRM_IOCTL_PANFROST_SUBMIT, &submit) == 0 && counts().flush_calls == 6 && stats().flush_skipped == 1);
 /* A job the GPU faults on is logged, not an error; a submit the kernel
  * refuses is an error. */
 job_status = 0x58; unsigned lines = counts().log_lines;
 assert(drmIoctl(fd, DRM_IOCTL_PANFROST_SUBMIT, &submit) == 0 && stats().failed == 1 && counts().log_lines == lines + 1);
 assert(strstr(counts().last_log, "status 0x58") && strstr(counts().last_log, "fragment"));
 job_status = 1;
 submit.jc = va_heap + (64u << 20);                               /* in the heap's unbacked part */
 assert(drmIoctl(fd, DRM_IOCTL_PANFROST_SUBMIT, &submit) == -1 && errno == EINVAL && counts().refused == 1);
 submit.jc = va_a; submit.bo_handle_count = 2; list[1] = 999;
 assert(drmIoctl(fd, DRM_IOCTL_PANFROST_SUBMIT, &submit) == -1 && errno == ENOENT);
 list[1] = b; submit.out_sync = 200;
 assert(drmIoctl(fd, DRM_IOCTL_PANFROST_SUBMIT, &submit) == -1 && errno == ENOENT);
 submit.out_sync = 0;

 /* Nothing is ever still running, and nothing is ever purged. */
 struct drm_panfrost_wait_bo wait = { .handle = a, .timeout_ns = 0 };
 assert(drmIoctl(fd, DRM_IOCTL_PANFROST_WAIT_BO, &wait) == 0);
 wait.handle = 999; assert(drmIoctl(fd, DRM_IOCTL_PANFROST_WAIT_BO, &wait) == -1 && errno == ENOENT);
 struct drm_panfrost_madvise advice = { .handle = a, .madv = PANFROST_MADV_DONTNEED };
 assert(!drmIoctl(fd, DRM_IOCTL_PANFROST_MADVISE, &advice) && advice.retained == 1);

 /* Sync objects. */
 uint32_t signaled = 0, imported = 0;
 assert(!drmSyncobjCreate(fd, DRM_SYNCOBJ_CREATE_SIGNALED, &signaled) && !drmSyncobjWait(fd, &signaled, 1, 0, 0, NULL));
 assert(!drmSyncobjReset(fd, &signaled, 1) && drmSyncobjWait(fd, &signaled, 1, 0, 0, NULL) == -1);
 assert(!drmSyncobjExportSyncFile(fd, out_sync, &sync_fd) && sync_fd >= 0);
 assert(!drmSyncobjImportSyncFile(fd, signaled, sync_fd) && !drmSyncobjWait(fd, &signaled, 1, 0, 0, NULL));
 close(sync_fd);
 assert(!drmSyncobjTransfer(fd, unsignaled, 0, out_sync, 0, 0) && !drmSyncobjWait(fd, &unsignaled, 1, 0, 0, NULL));
 assert(!drmSyncobjFDToHandle(fd, 0, &imported) && !drmSyncobjWait(fd, &imported, 1, 0, 0, NULL));
 assert(!drmSyncobjTimelineWait(fd, &imported, NULL, 1, 0, 0, NULL));
 assert(stats().syncobjs == 4);
 assert(!drmSyncobjDestroy(fd, imported) && drmSyncobjDestroy(fd, imported) == -1 && errno == ENOENT);
 assert(drmSyncobjWait(fd, &imported, 1, 0, 0, NULL) == -1 && errno == ENOENT);
 assert(drmSyncobjExportSyncFile(fd, imported, &sync_fd) == -1 && drmSyncobjImportSyncFile(fd, 0, 0) == -1);
 uint32_t many[300]; unsigned made = 0;
 while (made < 300 && drmSyncobjCreate(fd, 0, &many[made]) == 0) made++;
 assert(made == 255 - 3 && errno == ENOMEM);
 for (unsigned i = 0; i < made; i++) assert(!drmSyncobjDestroy(fd, many[i]));

 /* Surfaces: a descriptor stands for a surface id, importing it gives a
  * handle, importing it again gives the same one. */
 assert(b2l_drm_fake_add_surface(77, 1440 * 4 * 32) == 0 && b2l_drm_fake_add_surface(78, 4096) == 0);
 int prime = b2l_drm_surface_fd(fd, 77), prime2 = b2l_drm_surface_fd(fd, 77), missing = b2l_drm_surface_fd(fd, 5);
 uint32_t s77 = 0, again = 0, none = 0;
 assert(prime >= 0 && prime2 >= 0 && prime != prime2 && missing >= 0);
 assert(b2l_drm_surface_fd(fd, 0) == -1 && b2l_drm_surface_fd(fd + 1, 77) == -1);
 assert(b2l_drm_prime_size(prime) == 0);                                          /* not imported yet */
 assert(!drmPrimeFDToHandle(fd, prime, &s77) && !drmPrimeFDToHandle(fd, prime2, &again) && s77 && again == s77);
 assert(b2l_drm_prime_size(prime) == 1440 * 4 * 32 && b2l_drm_prime_size(prime2) == 1440 * 4 * 32);
 assert(b2l_drm_prime_size(missing) == 0 && b2l_drm_prime_size(0) == 0 && b2l_drm_prime_size(-1) == 0);
 assert(drmPrimeFDToHandle(fd, missing, &none) == -1 && errno == ENOENT);          /* no such surface */
 assert(drmPrimeFDToHandle(fd, 0, &none) == -1 && errno == EBADF);                 /* not one of ours */
 b2l_drm_surface_fd_close(prime); b2l_drm_surface_fd_close(prime2); b2l_drm_surface_fd_close(missing);
 b2l_drm_surface_fd_close(-1); b2l_drm_surface_fd_close(prime);
 assert(drmPrimeFDToHandle(fd, prime, &none) == -1 && errno == EBADF);
 assert(counts().import_bytes == 1440 * 4 * 32 && stats().imports == 1 && stats().buffers == 3);
 assert(b2l_drm_fake_flags(s77) == B2L_BO_IMPORT);
 where.handle = s77; assert(!drmIoctl(fd, DRM_IOCTL_PANFROST_GET_BO_OFFSET, &where) && where.offset >= 0x44000000ull);
 assert(b2l_drm_fake_address(where.offset) == b2l_drm_fake_surface_memory(77));
 /* Imports are not ours to map, and are cleaned by the kernel, not here. */
 no.handle = s77; assert(drmIoctl(fd, DRM_IOCTL_PANFROST_MMAP_BO, &no) == -1 && errno == EINVAL);
 uint64_t flushed = counts().flush_bytes;
 uint32_t with_surface[2] = { a, s77 };
 submit.jc = va_a; submit.bo_handles = (uintptr_t)with_surface; submit.bo_handle_count = 2;
 assert(drmIoctl(fd, DRM_IOCTL_PANFROST_SUBMIT, &submit) == 0 && counts().flush_bytes == flushed + 4096);
 /* Render targets are marked for the kernel, once per change. */
 assert(b2l_drm_surface_set_target(fd, 77, 1) == 0 && b2l_drm_fake_flags(s77) == (B2L_BO_IMPORT | B2L_BO_TARGET));
 assert(b2l_drm_surface_set_target(fd, 77, 1) == 0 && b2l_drm_surface_set_target(fd, 78, 1) == ENOENT);
 assert(b2l_drm_surface_set_target(fd, 77, 0) == 0 && b2l_drm_fake_flags(s77) == B2L_BO_IMPORT);
 /* Freed, the surface can be imported afresh. */
 assert(drmCloseBufferHandle(fd, s77) == 0 && counts().import_bytes == 0 && b2l_drm_fake_flags(s77) == ~0u);
 assert(drmCloseBufferHandle(fd, s77) == -1 && errno == ENOENT);
 prime = b2l_drm_surface_fd(fd, 77);
 assert(!drmPrimeFDToHandle(fd, prime, &s77) && b2l_drm_fake_flags(s77) == B2L_BO_IMPORT);
 b2l_drm_surface_fd_close(prime);
 assert(drmPrimeHandleToFD(fd, a, 0, &sync_fd) == -1 && errno == ENOSYS);

 /* Closing a handle that is still mapped unmaps it. */
 assert(counts().maps == 2 && drmCloseBufferHandle(fd, b) == 0 && counts().maps == 1 && counts().live == 3);
 flushed = counts().flush_bytes;                                  /* the last unmap cleans: no later job can */
 assert(b2l_drm_munmap(pa, 4096) == 0 && counts().maps == 0 && counts().flush_bytes == flushed + 4096);
 assert(drmCloseBufferHandle(fd, a) == 0 && drmCloseBufferHandle(fd, heap) == 0 && drmCloseBufferHandle(fd, s77) == 0);
 assert(counts().live == 0 && counts().own_bytes == 0);
 assert(drmCloseBufferHandle(fd + 1, 1) == -1 && errno == EBADF);

 b2l_drm_close(fd + 1);                                           /* not the device: nothing */
 assert(b2l_drm_is_device(fd));
 b2l_drm_close(fd);
 assert(!b2l_drm_is_device(fd) && drmGetVersion(fd) == NULL);
 /* And it can be opened again. */
 fd = b2l_drm_fake_open(); assert(fd >= 0 && stats().submits == 0); b2l_drm_close(fd);
 /* A kernel that maps buffers uncached: nothing is cleaned, for a job or an unmap; the next device decides afresh. */
 for (int uncached = 1; uncached >= 0; uncached--) {
  b2l_drm_fake_set_kernel(uncached ? B2L_MALI_BO_KERNEL_UNCACHED : 0);
  fd = b2l_drm_fake_open(); assert(fd >= 0);
  uint32_t c = create(4096, PANFROST_BO_NOEXEC, &va_a); pa = map(c, 4096); assert(pa != MAP_FAILED);
  flushed = counts().flush_bytes;
  submit.jc = va_a; submit.requirements = 0; submit.bo_handles = (uintptr_t)&c; submit.bo_handle_count = 1;
  assert(drmIoctl(fd, DRM_IOCTL_PANFROST_SUBMIT, &submit) == 0);
  assert(b2l_drm_munmap(pa, 4096) == 0 && drmCloseBufferHandle(fd, c) == 0);
  assert(counts().flush_bytes == flushed + (uncached ? 0 : 8192));
  b2l_drm_close(fd);
 }
 puts("PASS");
 return 0;
}
'''
GLES = ROOT / 'userspace/gles'
with tempfile.TemporaryDirectory() as tmp:
    src = Path(tmp) / 'drm_test.c'
    src.write_text(TEST)
    exe = Path(tmp) / 'drm_test'
    subprocess.run(['clang', '-std=gnu11', '-g', '-Wall', '-Wextra', '-Werror', '-Wno-unused-parameter',
                    '-fsanitize=address,undefined',
                    '-I', str(GLES), '-I', str(ROOT / 'xnu-overlay/iokit/Kernel/arm'),
                    '-I', str(OUT / 'prefix/include'), '-I', str(OUT / 'prefix/include/libdrm'),
                    '-I', str(MESA / 'include'),
                    str(src), str(GLES / 'b2l_drm.c'), str(GLES / 'b2l_drm_fake.c'), '-o', str(exe)], check=True)
    run = subprocess.run([str(exe)], capture_output=True, text=True, timeout=120)
    assert run.returncode == 0 and run.stdout.strip() == 'PASS', run.stdout + run.stderr[-3000:]
print('gles drm tests passed')
