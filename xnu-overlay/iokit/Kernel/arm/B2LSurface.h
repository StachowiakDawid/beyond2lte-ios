/*
 * Built-in IOSurface for B2L (see B2LSurface.cpp).
 *
 * Shared with B2LFramebuffer.cpp: the framebuffer looks surfaces up by
 * id when a swap names them and publishes the panel memory itself as the
 * default framebuffer surface.
 */
#ifndef _B2L_SURFACE_H
#define _B2L_SURFACE_H

#include <pexpert/arm64/board_config.h>

#if defined(B2L)
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <libkern/c++/OSObject.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSSerialize.h>
#include <mach/mach_types.h>

#define B2L_SURFACE_MAX_PLANES        20

struct b2l_surface_plane {
	uint32_t width, height, bytesPerRow, offset, size;
	uint16_t bytesPerElement;
	uint8_t  elementWidth, elementHeight;
};

class B2LSurface : public OSObject {
	OSDeclareDefaultStructors(B2LSurface);

public:
	uint32_t id;
	uint32_t width, height, bytesPerRow, offset, pixelFormat, allocSize;
	uint16_t bytesPerElement;
	uint8_t  elementWidth, elementHeight;
	uint32_t cacheMode, planeCount, parentID;
	int      ownerPid;      /* who made it; 0: the kernel */
	char     ownerName[24];
	uint32_t purgeState;    /* last requested purgeable state; never reclaimed */
	struct b2l_surface_plane planes[B2L_SURFACE_MAX_PLANES];
	/* Rows and columns of memory around the picture: right, bottom, left, top.
	 * Without planes, those of the whole surface, in the first entry. */
	uint32_t extended[B2L_SURFACE_MAX_PLANES][4];

	IOMemoryDescriptor       *memory;       /* pixels (buffer or physical) */
	IOOptionBits              mapCache;     /* cache mode for user mappings */
	IOBufferMemoryDescriptor *state;        /* shared state page, read-only for users */
	OSDictionary             *properties;   /* protected by the surface lock */
	OSSerialize              *serializedProperties; /* immutable readback snapshot */
	IOMemoryMap              *kernelMap;    /* lazily created for kernel copies */

	/* A picture the display can read where it lies (b2l_scanout.h): a block of
	 * the reserve, with black rows in front of the pixels. */
	int                       block;        /* 1 and up; 0: ordinary memory */
	uintptr_t                 blockPixels;  /* kernel address of the pixels */
	uint32_t                  scanoutBase;  /* where the display starts to read */
	bool                      displayClean; /* the CPU's caches hold nothing the display misses, */
	uint32_t                  displaySeed;  /* as long as the seed is still this */
	volatile uint32_t         leaving;      /* replaced on screen, but still being read */

	volatile SInt32           gpuJobs;      /* GPU jobs running now that name it */
	volatile SInt32           gpuWaiters;

	bool init() APPLE_KEXT_OVERRIDE { return OSObject::init(); }
	void free() APPLE_KEXT_OVERRIDE;

	/* Kernel address of the pixels (mapped on first use), or 0. */
	uintptr_t kernelAddress();
};

/* Retained surface for an id, or NULL. */
B2LSurface *b2l_surface_copy(uint32_t id);

/* Modification seed: changes each time a client unlocks after writing. */
uint32_t b2l_surface_current_seed(B2LSurface *s);

/* Who holds how much, as text (the ADB command `surfaces`). Returns its length. */
extern "C" size_t b2l_surface_list(char *out, size_t cap);

/* Bracket a GPU job that names s, and wait for such jobs; false: still running after ms. */
void b2l_surface_gpu_begin(B2LSurface *s);
void b2l_surface_gpu_end(B2LSurface *s);
bool b2l_surface_gpu_wait(B2LSurface *s, uint32_t ms);

/* Set aside memory for backboardd's pictures of width x height, shown inset rows down. */
void b2l_surface_scanout_reserve(uint32_t width, uint32_t height, uint32_t inset);

/* B2LFramebuffer.cpp: the surface being taken off the screen, for a cheap look
 * without locks, and the wait until the display no longer reads s. */
extern B2LSurface *volatile b2l_fb_leaving;
void b2l_fb_let_go(B2LSurface *s);

/*
 * Publish physical memory (the panel framebuffer) as a surface. Returns a
 * retained surface that stays in the id table until released by the caller
 * and every user.
 */
B2LSurface *b2l_surface_create_physical(uint64_t phys, uint32_t width,
    uint32_t height, uint32_t bytesPerRow, uint32_t pixelFormat);

/* Send right for the surface in task (IOSurfaceLookupFromMachPort). */
mach_port_name_t b2l_surface_port_in_task(B2LSurface *surface, task_t task);

#endif /* B2L */
#endif /* _B2L_SURFACE_H */
