/* SPDX-License-Identifier: BSD-2-Clause
 * The libdrm calls the Metal driver's Mesa library makes beyond those of
 * userspace/gles/b2l_drm.c, which it is linked with (docs/gpu-metal.md).
 *
 * ios-b1lte's Metal driver opens its GPU by the name of the Linux driver
 * (drmOpenWithType("panfrost")) and imports an IOSurface by handing its ID to
 * Mesa where Linux hands a dma-buf descriptor. Here the device is the B2LMali
 * buffer-object client, one per process, and a surface reaches Mesa through
 * one of b2l_drm.c's prime descriptors, made for the import and closed after
 * it (air/air_metal.c, marked beyond2lte).
 */
#include <errno.h>
#include <pthread.h>
#include <stdint.h>
#include <string.h>

#include "b2l_drm.h"
#ifndef B2L_BACKEND_IOKIT
#include <stdlib.h>
#include "b2l_drm_fake.h"
#endif

int drmOpenWithType(const char *name, const char *busid, int type);
int b2l_drm_metal_surface_fd(uint32_t surface);

static pthread_mutex_t metal_lock = PTHREAD_MUTEX_INITIALIZER;
static int metal_fd = -1;

/* The one device of this process; opened once, kept for the process's life
 * (a Metal device is never released). Only "panfrost": the Mali. */
int
drmOpenWithType(const char *name, const char *busid, int type)
{
	(void)busid;
	(void)type;
	if (name == NULL || strcmp(name, "panfrost") != 0) {
		errno = ENODEV;
		return -1;
	}
#ifdef B2L_BACKEND_IOKIT
	pthread_mutex_lock(&metal_lock);
	if (metal_fd < 0) {
		metal_fd = b2l_drm_open_iokit();
	}
	int fd = metal_fd;
	pthread_mutex_unlock(&metal_lock);
	if (fd < 0) {
		errno = ENODEV;
	}
	return fd;
#else
	/* Host builds have no Mali: the library's tests run on softpipe, unless
	 * B2L_METAL_FAKE=1 asks for b2l_drm_fake.c's model of B2LMali, which runs
	 * Panfrost's screen and buffer code as on the phone (no jobs execute). */
	const char *fake = getenv("B2L_METAL_FAKE");
	if (fake != NULL && strcmp(fake, "1") == 0) {
		pthread_mutex_lock(&metal_lock);
		if (metal_fd < 0) {
			metal_fd = b2l_drm_fake_open();
		}
		int fd = metal_fd;
		pthread_mutex_unlock(&metal_lock);
		return fd;
	}
	errno = ENODEV;
	return -1;
#endif
}

/* A prime descriptor for an IOSurface on this process's device, for one
 * import; -1 with errno set if the device is not open. Close it with
 * b2l_drm_surface_fd_close() once the import is done. */
int
b2l_drm_metal_surface_fd(uint32_t surface)
{
	pthread_mutex_lock(&metal_lock);
	int fd = metal_fd;
	pthread_mutex_unlock(&metal_lock);
	if (fd < 0) {
		errno = ENODEV;
		return -1;
	}
	return b2l_drm_surface_fd(fd, surface);
}
