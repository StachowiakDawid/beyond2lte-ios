/*
 * Built-in IOSurface for B2L.
 *
 * Apple's IOSurface kext is closed. IOSurface.framework (iOS 26.6.2) finds
 * IOServiceNameMatching("IOCoreSurfaceRoot"), opens it with type 0 and
 * talks to the user client below:
 *
 *   sel 13  limits: struct out 0x28, u16 at +0x22 must be 1 (ABI version),
 *           +0 offset alignment mask, +4 bytes-per-row alignment mask,
 *           +8 max bytes-per-row, +0x10 max width, +0x18 max height (u64)
 *   sel 0   create: scalar [parent id], struct in = serialized property
 *           dictionary (binary or XML), struct out = lock result (0xc68)
 *   sel 4   lookup by id: scalar [id], struct out = lock result
 *   sel 34  lookup by mach port: scalar [port name], struct out = lock result
 *   sel 35  create mach port: scalars [id, options], scalar out [port name]
 *   traps   0/1 use count +/- (id, category), 2 lock / 3 unlock
 *           (id, options, &seed), 4/5 release (id), 8 remove what CoreVideo
 *           keeps (id, &property seed), 9 remove bulk attachments (id, mask)
 *
 * The lock result tells the library where the surface lives in the
 * caller's address space: +0 pixels, +8 shared state page (registry id,
 * seed at +0xc), +0x10 timestamps, then id, sizes and geometry (layout in
 * b2l_surface_fill_result). Every surface is wired kernel memory mapped
 * into each task that creates or looks it up; mappings are counted per
 * client and dropped on release or close.
 *
 * Selectors 5, 9, 10, 11 and 27 implement matrix, nonbulk property and bulk
 * attachment updates/readback/removal. Selector 20 (SetPurgeable) records the
 * requested state and reports the previous one; wired surfaces are never
 * reclaimed (b2l_surface_purgeable.h). Selector 54 is the list of property
 * names CoreVideo manages, sent once by a process; trap 8 removes those.
 * b2l_surf_remove=0 refuses every removal, as before 2026-12-24. Unsupported notification, accelerator and
 * shared-event selectors return kIOReturnUnsupported (logged once).
 */
#include "B2LSurface.h"
#include "b2l_surface_purgeable.h"
#include "b2l_surface_use.h"
#include "b2l_surface_notify.h"
#include "b2l_scanout.h"

#if defined(B2L)
#include <IOKit/IOService.h>
#include <arm64/b2l_diag.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/IOKitKeys.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOSubMemoryDescriptor.h>
#include <IOKit/system.h>
#include <kern/clock.h>
#include <pexpert/pexpert.h>
#include <libkern/c++/OSArray.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSString.h>
#include <libkern/c++/OSSerialize.h>
#include <libkern/c++/OSUnserialize.h>
#include <sys/proc.h>
#include <mach/vm_param.h>

#include "B2LMemoryIO.h"

extern "C" void flush_dcache64(addr64_t addr, unsigned count, int phys);

enum {
	kB2LSurfaceCreate             = 0,
	kB2LSurfaceLookup             = 4,
	kB2LSurfaceSetYCbCrMatrix     = 5,
	kB2LSurfaceSetValue           = 9,
	kB2LSurfaceCopyValues         = 10,
	kB2LSurfaceRemoveValue        = 11,
	kB2LSurfaceSetBulkAttachments = 27,
	kB2LSurfaceSetPurgeable       = 20,
	kB2LSurfaceSetNotify          = 17,
	kB2LSurfaceRemoveNotify       = 18,
	kB2LSurfaceSetOwnership       = 21,
	kB2LSurfaceAddListener        = 40,
	kB2LSurfaceRemoveListener     = 41,
	kB2LSurfaceSetDetachCode      = 43,
	kB2LSurfaceLimits             = 13,
	kB2LSurfaceLookupFromPort     = 34,
	kB2LSurfaceCreatePort         = 35,
	kB2LSurfaceSetBridgedKeys     = 54,
	kB2LSurfaceQueryTransactions  = 58,
};

enum {
	kB2LSurfaceTrapIncrementUse   = 0,
	kB2LSurfaceTrapDecrementUse   = 1,
	kB2LSurfaceTrapLock           = 2,
	kB2LSurfaceTrapUnlock         = 3,
	kB2LSurfaceTrapRelease        = 4,
	kB2LSurfaceTrapReleaseFailed  = 5,
	kB2LSurfaceTrapRemoveBridged  = 8,
	kB2LSurfaceTrapRemoveBulk     = 9,
};

#define B2L_SURFACE_RESULT_SIZE       0xc68
#define B2L_SURFACE_MAX_ID            4096
#define B2L_SURFACE_MAX_DIM           16384
#define B2L_SURFACE_MAX_ALLOC         (256u << 20)
#define B2L_SURFACE_MAX_PROPS         (64u << 10)
#define B2L_SURFACE_ROW_ALIGN         64
#define B2L_SURFACE_TIMESTAMPS        0x800   /* offset in the state page */
#define B2L_SURFACE_STATE_SEED        0xc     /* u32 in the state page */
#define B2L_SURFACE_STATE_USE         0x18    /* int[2] in the state page: b2l_surface_use.h */
#define kIOSurfaceLockReadOnly          0x1

static IOLock       *b2l_surface_lock;
/* Clients with a notifier, and every client's list of them. Taken before a
 * client's own lock, never while holding one. */
static IOLock       *b2l_surface_notify_lock;
class IOSurfaceRootUserClient;
static IOSurfaceRootUserClient *b2l_surface_notified;
static B2LSurface *b2l_surface_table[B2L_SURFACE_MAX_ID];
static uint32_t      b2l_surface_users[B2L_SURFACE_MAX_ID];
static uint32_t      b2l_surface_next_id = 1;
static uint32_t      b2l_surface_creates_logged;
static uint64_t      b2l_surface_wired;       /* bytes of buffer surfaces */
static uint64_t      b2l_surface_wired_seen;  /* the highest 128 MiB step reported */
static uint32_t      b2l_surface_refused;

/*
 * All surfaces together: a quarter of the memory, 1 GiB at least. The wallpaper
 * gallery keeps several processes with three or more screens of 17 MB each and
 * went past the 512 MiB allowed until 2026-12-24 (1762 refusals in boot 44).
 */
static uint64_t
b2l_surface_wired_max(void)
{
	return MAX(max_mem / 4, 1ull << 30);
}

OSDefineMetaClassAndStructors(B2LSurface, OSObject);

/*
 * Memory the display can read: contiguous and under 4 GiB, which only an early
 * boot has in pieces of 18 MB. The blocks are made once and never given back;
 * a backboardd that starts again finds the ones its predecessor left. In front
 * of the pixels lie the black rows beside the camera, so that the display
 * reads one picture of the panel's full height.
 */
#define B2L_SCANOUT_BLOCKS            3       /* on screen, next, and one spare */
#define B2L_SCANOUT_ROW_SPARE         256     /* rows may be this much longer than the panel's */

static struct {
	IOBufferMemoryDescriptor *memory;
	volatile UInt32 taken;
} b2l_scanout_block[B2L_SCANOUT_BLOCKS];
static uint32_t b2l_scanout_width, b2l_scanout_height, b2l_scanout_inset;
static uint32_t b2l_scanout_lead, b2l_scanout_bytes;    /* before the pixels; for them */

void
b2l_surface_scanout_reserve(uint32_t width, uint32_t height, uint32_t inset)
{
	const uint32_t row = width * 4 + B2L_SCANOUT_ROW_SPARE;
	unsigned made = 0;

	b2l_scanout_lead = (uint32_t)round_page((uint64_t)row * inset);
	b2l_scanout_bytes = (uint32_t)round_page((uint64_t)row * height);
	for (unsigned i = 0; i < B2L_SCANOUT_BLOCKS; i++) {
		IOBufferMemoryDescriptor *m = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(kernel_task,
		    kIODirectionInOut | kIOMemoryKernelUserShared | kIOMemoryPhysicallyContiguous,
		    (mach_vm_size_t)b2l_scanout_lead + b2l_scanout_bytes, 0x00000000FFFFF000ULL);
		if (m == NULL) {
			break;
		}
		uint32_t *black = (uint32_t *)m->getBytesNoCopy();
		for (uint32_t n = 0; n < b2l_scanout_lead / 4; n++) {
			black[n] = 0xff000000u;
		}
		flush_dcache64((addr64_t)(uintptr_t)black, b2l_scanout_lead, FALSE);
		b2l_scanout_block[i].memory = m;
		made++;
	}
	b2l_scanout_width = width;
	b2l_scanout_inset = inset;
	__atomic_store_n(&b2l_scanout_height, height, __ATOMIC_RELEASE);        /* from here on, blocks are given out */
	IOLog("B2L SURF: %u of %u blocks of %u KiB set aside for the display\n", made, B2L_SCANOUT_BLOCKS,
	    (b2l_scanout_lead + b2l_scanout_bytes) >> 10);
}

/* Give s a block, if it is a picture of the whole screen by backboardd. */
static bool
b2l_surface_take_block(B2LSurface *s)
{
	const uint32_t height = __atomic_load_n(&b2l_scanout_height, __ATOMIC_ACQUIRE);
	char name[32];

	if (height == 0 || s->width != b2l_scanout_width || s->height != height || s->pixelFormat != 0x42475241 /* 'BGRA' */ ||
	    s->bytesPerElement != 4 || s->elementWidth != 1 || s->elementHeight != 1 || s->planeCount != 0 || s->offset != 0 ||
	    s->allocSize > b2l_scanout_bytes) {
		return false;
	}
	proc_selfname(name, sizeof(name));
	if (strncmp(name, "backboardd", sizeof(name)) != 0) {
		return false;
	}
	for (unsigned i = 0; i < B2L_SCANOUT_BLOCKS; i++) {
		IOBufferMemoryDescriptor *m = b2l_scanout_block[i].memory;
		if (m == NULL || !OSCompareAndSwap(0, 1, &b2l_scanout_block[i].taken)) {
			continue;
		}
		const uint32_t bytes = (uint32_t)round_page(s->allocSize);
		IOByteCount run = 0;
		addr64_t pa = m->getPhysicalSegment(b2l_scanout_lead, &run, kIOMemoryMapperNone);
		uint32_t base = run >= bytes ? b2l_scanout_base(pa, s->bytesPerRow, height, b2l_scanout_inset, b2l_scanout_lead) : 0;
		IOSubMemoryDescriptor *part = NULL;
		if (base != 0) {
			part = IOSubMemoryDescriptor::withSubRange(m, b2l_scanout_lead, bytes, kIODirectionInOut);
		}
		if (part == NULL) {
			b2l_scanout_block[i].taken = 0;
			return false;
		}
		s->memory = part;
		s->block = (int)i + 1;
		s->blockPixels = (uintptr_t)m->getBytesNoCopy() + b2l_scanout_lead;
		s->scanoutBase = base;
		return true;
	}
	return false;
}

void
b2l_surface_gpu_begin(B2LSurface *s)
{
	OSIncrementAtomic(&s->gpuJobs);
}

void
b2l_surface_gpu_end(B2LSurface *s)
{
	if (OSDecrementAtomic(&s->gpuJobs) == 1 && __atomic_load_n(&s->gpuWaiters, __ATOMIC_SEQ_CST) != 0) {
		IOLockLock(b2l_surface_lock);
		IOLockWakeup(b2l_surface_lock, (void *)&s->gpuJobs, false);
		IOLockUnlock(b2l_surface_lock);
	}
}

/*
 * A job runs to its end inside its process's call, so only somebody else can
 * meet a surface half drawn: another process, or another thread.
 */
bool
b2l_surface_gpu_wait(B2LSurface *s, uint32_t ms)
{
	if (__atomic_load_n(&s->gpuJobs, __ATOMIC_SEQ_CST) == 0) {
		return true;
	}
	AbsoluteTime deadline;
	clock_interval_to_deadline(ms, kMillisecondScale, &deadline);
	bool done = true;
	IOLockLock(b2l_surface_lock);
	OSIncrementAtomic(&s->gpuWaiters);
	while (__atomic_load_n(&s->gpuJobs, __ATOMIC_SEQ_CST) != 0) {
		if (IOLockSleepDeadline(b2l_surface_lock, (void *)&s->gpuJobs, deadline, THREAD_UNINT) == THREAD_TIMED_OUT) {
			done = __atomic_load_n(&s->gpuJobs, __ATOMIC_SEQ_CST) == 0;
			break;
		}
	}
	OSDecrementAtomic(&s->gpuWaiters);
	IOLockUnlock(b2l_surface_lock);
	static volatile SInt32 waits, late;
	SInt32 n = OSIncrementAtomic(&waits);
	if (!done && OSIncrementAtomic(&late) < 16) {
		b2l_diag_record("B2L SURF: surface %u still has a GPU job after %u ms; going on\n", s->id, ms);
	} else if (n < 4 || n % 1000 == 0) {
		b2l_diag_record("B2L SURF: waited for a GPU job on surface %u (%d such waits)\n", s->id, n + 1);
	}
	return done;
}

void
B2LSurface::free()
{
	if (block != 0) {
		OSSafeReleaseNULL(memory);      /* its mappings are gone; the block itself stays */
		__atomic_store_n(&b2l_scanout_block[block - 1].taken, 0, __ATOMIC_RELEASE);
		block = 0;
	}
	if (OSDynamicCast(IOBufferMemoryDescriptor, memory) != NULL) {
		OSAddAtomic64(-(SInt64)allocSize, (volatile SInt64 *)&b2l_surface_wired);
	}
	OSSafeReleaseNULL(properties);
	OSSafeReleaseNULL(serializedProperties);
	OSSafeReleaseNULL(kernelMap);
	OSSafeReleaseNULL(memory);
	OSSafeReleaseNULL(state);
	OSObject::free();
}

uintptr_t
B2LSurface::kernelAddress()
{
	if (block != 0) {
		return blockPixels;
	}
	IOBufferMemoryDescriptor *buffer = OSDynamicCast(IOBufferMemoryDescriptor, memory);
	if (buffer != NULL) {
		return (uintptr_t)buffer->getBytesNoCopy();
	}
	IOLockLock(b2l_surface_lock);
	if (kernelMap == NULL && memory != NULL) {
		kernelMap = memory->map(kIOMapWriteCombineCache);
	}
	IOLockUnlock(b2l_surface_lock);
	return kernelMap != NULL ? (uintptr_t)kernelMap->getVirtualAddress() : 0;
}

/* What the surfaces take: at each new 128 MiB, and now and then when one is refused. */
static void
b2l_surface_report_wired(bool refused)
{
	uint64_t wired = __atomic_load_n(&b2l_surface_wired, __ATOMIC_RELAXED);
	uint64_t step = wired >> 27, seen = __atomic_load_n(&b2l_surface_wired_seen, __ATOMIC_RELAXED);
	uint32_t live = 0;

	if (refused) {
		uint32_t n = __atomic_add_fetch(&b2l_surface_refused, 1, __ATOMIC_RELAXED);
		if (n > 4 && n % 256 != 0) {
			return;
		}
	} else if (step <= seen ||
	    !__atomic_compare_exchange_n(&b2l_surface_wired_seen, &seen, step, false, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
		return;
	}
	IOLockLock(b2l_surface_lock);
	for (uint32_t id = 1; id < B2L_SURFACE_MAX_ID; id++) {
		live += b2l_surface_table[id] != NULL;
	}
	IOLockUnlock(b2l_surface_lock);
	IOLog("B2L SURF: %llu of %llu MiB in %u surfaces, %u refused\n", wired >> 20,
	    b2l_surface_wired_max() >> 20, live, __atomic_load_n(&b2l_surface_refused, __ATOMIC_RELAXED));
}

/* By maker, the largest first: what a closed app leaves behind shows here. */
size_t
b2l_surface_list(char *out, size_t cap)
{
	struct entry { int pid; uint32_t count; uint64_t bytes; char name[24]; };
	const uint32_t most = 64;
	uint32_t used = 0, live = 0, rest = 0;
	size_t at = 0;

	if (cap == 0) {
		return 0;
	}
	out[0] = 0;
	struct entry *by = (struct entry *)IOMallocData(most * sizeof(*by));
	if (by == NULL) {
		return 0;
	}
	bzero(by, most * sizeof(*by));
	IOLockLock(b2l_surface_lock);
	for (uint32_t id = 1; id < B2L_SURFACE_MAX_ID; id++) {
		const B2LSurface *s = b2l_surface_table[id];
		uint32_t i = 0;
		if (s == NULL) {
			continue;
		}
		live++;
		while (i < used && by[i].pid != s->ownerPid) {
			i++;
		}
		if (i == most) {
			rest++;
			continue;
		}
		if (i == used) {
			used++;
			by[i].pid = s->ownerPid;
			strlcpy(by[i].name, s->ownerName, sizeof(by[i].name));
		}
		by[i].count++;
		by[i].bytes += s->allocSize;
	}
	IOLockUnlock(b2l_surface_lock);
	int n = snprintf(out, cap, "%u surfaces, %llu MiB of buffers, limit %llu MiB\n", live,
	    __atomic_load_n(&b2l_surface_wired, __ATOMIC_RELAXED) >> 20, b2l_surface_wired_max() >> 20);
	for (;;) {
		if (n < 0 || (size_t)n >= cap - at) {
			out[at] = 0;    /* no half lines */
			break;
		}
		at += (size_t)n;
		uint32_t top = 0;
		for (uint32_t i = 1; i < used; i++) {
			top = by[i].bytes > by[top].bytes || (by[i].bytes == by[top].bytes && by[i].count > by[top].count) ? i : top;
		}
		if (used == 0 || by[top].count == 0) {
			if (rest != 0 && (n = snprintf(out + at, cap - at, "%u more\n", rest)) > 0 && (size_t)n < cap - at) {
				at += (size_t)n;
			}
			break;
		}
		n = snprintf(out + at, cap - at, "%s[%d]: %u, %llu KiB\n", by[top].name[0] ? by[top].name : "?", by[top].pid,
		    by[top].count, by[top].bytes >> 10);
		by[top].count = 0;
		by[top].bytes = 0;
	}
	IOFreeData(by, most * sizeof(*by));
	return at;
}

static uint32_t *
b2l_surface_seed(B2LSurface *s)
{
	return (uint32_t *)((uint8_t *)s->state->getBytesNoCopy() + B2L_SURFACE_STATE_SEED);
}

/*
 * Give the surface an id and a table slot; the table holds one retain and a
 * user count (creators, client mappings, kernel holders). Lock held.
 */
static bool
b2l_surface_insert_locked(B2LSurface *s)
{
	for (uint32_t n = 0; n < B2L_SURFACE_MAX_ID - 1; n++) {
		uint32_t id = b2l_surface_next_id;
		b2l_surface_next_id = id + 1 < B2L_SURFACE_MAX_ID ? id + 1 : 1;
		if (b2l_surface_table[id] == NULL) {
			s->id = id;
			s->retain();
			b2l_surface_table[id] = s;
			b2l_surface_users[id] = 1;
			*(uint64_t *)s->state->getBytesNoCopy() = id;   /* registry id */
			return true;
		}
	}
	return false;
}

/* Add a user to a surface that may have left the table (port lookups). */
static bool
b2l_surface_get(B2LSurface *s)
{
	bool ok = true;
	IOLockLock(b2l_surface_lock);
	if (b2l_surface_table[s->id] == s) {
		b2l_surface_users[s->id]++;
	} else if (b2l_surface_table[s->id] == NULL) {
		s->retain();
		b2l_surface_table[s->id] = s;
		b2l_surface_users[s->id] = 1;
	} else {
		ok = false;
	}
	IOLockUnlock(b2l_surface_lock);
	return ok;
}

/* Drop a user; the last one removes the surface from the table. */
static void
b2l_surface_put(B2LSurface *s)
{
	bool drop = false;
	IOLockLock(b2l_surface_lock);
	if (b2l_surface_table[s->id] == s && --b2l_surface_users[s->id] == 0) {
		b2l_surface_table[s->id] = NULL;
		drop = true;
	}
	IOLockUnlock(b2l_surface_lock);
	if (drop) {
		s->release();
	}
}

B2LSurface *
b2l_surface_copy(uint32_t id)
{
	B2LSurface *s = NULL;
	if (id == 0 || id >= B2L_SURFACE_MAX_ID || b2l_surface_lock == NULL) {
		return NULL;
	}
	IOLockLock(b2l_surface_lock);
	s = b2l_surface_table[id];
	if (s != NULL) {
		s->retain();
	}
	IOLockUnlock(b2l_surface_lock);
	return s;
}

uint32_t
b2l_surface_current_seed(B2LSurface *s)
{
	return *b2l_surface_seed(s);
}

/* The table lock; the framebuffer may publish a surface before the root starts. */
static void
b2l_surface_init_lock(void)
{
	if (b2l_surface_notify_lock == NULL) {  /* first: nobody gets here without the other */
		IOLock *lock = IOLockAlloc();
		if (!OSCompareAndSwapPtr(NULL, lock, &b2l_surface_notify_lock)) {
			IOLockFree(lock);
		}
	}
	if (b2l_surface_lock == NULL) {
		IOLock *lock = IOLockAlloc();
		if (!OSCompareAndSwapPtr(NULL, lock, &b2l_surface_lock)) {
			IOLockFree(lock);
		}
	}
}

static B2LSurface *
b2l_surface_alloc(void)
{
	b2l_surface_init_lock();
	B2LSurface *s = OSTypeAlloc(B2LSurface);
	if (s == NULL || !s->init()) {
		OSSafeReleaseNULL(s);
		return NULL;
	}
	s->state = IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task,
	    kIODirectionInOut | kIOMemoryKernelUserShared, page_size, page_size);
	if (s->state == NULL) {
		s->release();
		return NULL;
	}
	bzero(s->state->getBytesNoCopy(), page_size);
	return s;
}

static bool
b2l_surface_publish(B2LSurface *s)
{
	bool ok;
	IOLockLock(b2l_surface_lock);
	ok = b2l_surface_insert_locked(s);
	IOLockUnlock(b2l_surface_lock);
	return ok;
}

B2LSurface *
b2l_surface_create_physical(uint64_t phys, uint32_t width, uint32_t height,
    uint32_t bytesPerRow, uint32_t pixelFormat)
{
	B2LSurface *s = b2l_surface_alloc();
	if (s == NULL) {
		return NULL;
	}
	s->width = width;
	s->height = height;
	s->bytesPerRow = bytesPerRow;
	s->bytesPerElement = 4;
	s->elementWidth = s->elementHeight = 1;
	s->pixelFormat = pixelFormat;
	s->allocSize = (uint32_t)round_page(bytesPerRow * height);
	s->memory = IOMemoryDescriptor::withPhysicalAddress(phys, s->allocSize, kIODirectionInOut);
	s->mapCache = kIOMapWriteCombineCache;
	if (s->memory == NULL || !b2l_surface_publish(s)) {
		s->release();
		return NULL;
	}
	return s;
}

mach_port_name_t
b2l_surface_port_in_task(B2LSurface *s, task_t task)
{
	mach_port_name_t name = 0;
	IOUserClient::copyPortNameForObjectInTask(task, s, &name);
	return name;
}

static uint32_t
b2l_dict_u32(OSDictionary *dict, const char *key, uint32_t def)
{
	OSNumber *n = OSDynamicCast(OSNumber, dict->getObject(key));
	return n != NULL ? n->unsigned32BitValue() : def;
}

static uint32_t
b2l_div_up(uint32_t a, uint32_t b)
{
	return b > 1 ? (a + b - 1) / b : a;
}

static uint32_t
b2l_row_bytes(uint32_t width, uint32_t ew, uint32_t bpe)
{
	uint64_t row = (uint64_t)b2l_div_up(width, ew) * bpe;
	return (uint32_t)((row + B2L_SURFACE_ROW_ALIGN - 1) & ~(uint64_t)(B2L_SURFACE_ROW_ALIGN - 1));
}

static bool
b2l_surf_xr(void)
{
	static int wanted = -1;
	if (wanted < 0) {
		int on = 1;
		PE_parse_boot_argn("b2l_surf_xr", &on, sizeof(on));
		wanted = on != 0;
	}
	return wanted != 0;
}

/* Geometry from the creation properties (IOSurface.h keys). */
/* CoreVideo names the edges it adds to a picture when the surface is made, and
 * asks the surface for them in every process. Without them a decoder sees a
 * buffer smaller than its coded picture and refuses it. */
static void
b2l_surface_extended(uint32_t *edge, OSDictionary *props)
{
	edge[0] = b2l_dict_u32(props, "IOSurfacePlaneExtendedPixelsOnRight", 0);
	edge[1] = b2l_dict_u32(props, "IOSurfacePlaneExtendedPixelsOnBottom", 0);
	edge[2] = b2l_dict_u32(props, "IOSurfacePlaneExtendedPixelsOnLeft", 0);
	edge[3] = b2l_dict_u32(props, "IOSurfacePlaneExtendedPixelsOnTop", 0);
}

static IOReturn
b2l_surface_layout(B2LSurface *s, OSDictionary *props)
{
	uint64_t end;

	s->width = b2l_dict_u32(props, "IOSurfaceWidth", 0);
	s->height = b2l_dict_u32(props, "IOSurfaceHeight", 0);
	s->bytesPerElement = (uint16_t)b2l_dict_u32(props, "IOSurfaceBytesPerElement", 4);
	s->elementWidth = (uint8_t)b2l_dict_u32(props, "IOSurfaceElementWidth", 1);
	s->elementHeight = (uint8_t)b2l_dict_u32(props, "IOSurfaceElementHeight", 1);
	s->pixelFormat = b2l_dict_u32(props, "IOSurfacePixelFormat", 0);
	s->cacheMode = b2l_dict_u32(props, "IOSurfaceCacheMode", 0);
	s->offset = b2l_dict_u32(props, "IOSurfaceOffset", 0);
	if (s->width > B2L_SURFACE_MAX_DIM || s->height > B2L_SURFACE_MAX_DIM ||
	    s->bytesPerElement > 64 || s->elementWidth == 0 || s->elementHeight == 0) {
		return kIOReturnBadArgument;
	}
	s->bytesPerRow = b2l_dict_u32(props, "IOSurfaceBytesPerRow",
	    b2l_row_bytes(s->width, s->elementWidth, s->bytesPerElement));
	if (s->bytesPerRow < (uint64_t)b2l_div_up(s->width, s->elementWidth) * s->bytesPerElement) {
		return kIOReturnBadArgument;
	}
	end = (uint64_t)s->offset + (uint64_t)s->bytesPerRow * b2l_div_up(s->height, s->elementHeight);

	OSArray *planes = OSDynamicCast(OSArray, props->getObject("IOSurfacePlaneInfo"));
	s->planeCount = 0;
	bzero(s->extended, sizeof(s->extended));
	b2l_surface_extended(s->extended[0], props);
	if (planes != NULL) {
		uint64_t next = s->offset;
		if (planes->getCount() > B2L_SURFACE_MAX_PLANES) {
			return kIOReturnBadArgument;
		}
		for (unsigned int i = 0; i < planes->getCount(); i++) {
			OSDictionary *pd = OSDynamicCast(OSDictionary, planes->getObject(i));
			struct b2l_surface_plane *p = &s->planes[i];
			if (pd == NULL) {
				return kIOReturnBadArgument;
			}
			b2l_surface_extended(s->extended[i], pd);
			p->width = b2l_dict_u32(pd, "IOSurfacePlaneWidth", s->width);
			p->height = b2l_dict_u32(pd, "IOSurfacePlaneHeight", s->height);
			p->bytesPerElement = (uint16_t)b2l_dict_u32(pd, "IOSurfacePlaneBytesPerElement", 1);
			p->elementWidth = (uint8_t)b2l_dict_u32(pd, "IOSurfacePlaneElementWidth", 1);
			p->elementHeight = (uint8_t)b2l_dict_u32(pd, "IOSurfacePlaneElementHeight", 1);
			if (p->width > B2L_SURFACE_MAX_DIM || p->height > B2L_SURFACE_MAX_DIM ||
			    p->bytesPerElement > 64 || p->elementWidth == 0 || p->elementHeight == 0) {
				return kIOReturnBadArgument;
			}
			p->bytesPerRow = b2l_dict_u32(pd, "IOSurfacePlaneBytesPerRow",
			    b2l_row_bytes(p->width, p->elementWidth, p->bytesPerElement));
			p->offset = b2l_dict_u32(pd, "IOSurfacePlaneOffset", (uint32_t)next);
			p->size = b2l_dict_u32(pd, "IOSurfacePlaneSize",
			    p->bytesPerRow * b2l_div_up(p->height, p->elementHeight));
			next = round_page((uint64_t)p->offset + p->size);
			if ((uint64_t)p->offset + p->size > end) {
				end = (uint64_t)p->offset + p->size;
			}
		}
		s->planeCount = planes->getCount();
	}

	uint64_t alloc = b2l_dict_u32(props, "IOSurfaceAllocSize", 0);
	if (alloc < end) {
		alloc = end;
	}
	alloc = round_page(alloc);
	if (alloc == 0 || alloc > B2L_SURFACE_MAX_ALLOC) {
		return kIOReturnNoMemory;
	}
	s->allocSize = (uint32_t)alloc;

	/*
	 * CAMetalLayer makes 'w40a' and 'w30r' surfaces for the extended-range pixel formats 552-555. The window
	 * server has no format for either on a GPU of this family and would draw nothing, and this panel shows
	 * eight bits of the standard range: they are kept as BGRA, in the rows the client asked for (only the GPU
	 * driver writes and reads them, as BGRA8 too). b2l_surf_xr=0 keeps the client's format.
	 */
	if (s->planeCount == 0 && s->elementWidth == 1 && s->elementHeight == 1 && b2l_surf_xr() &&
	    ((s->pixelFormat == 0x77343061 /* 'w40a' */ && s->bytesPerElement == 8) ||
	    (s->pixelFormat == 0x77333072 /* 'w30r' */ && s->bytesPerElement == 4))) {
		s->pixelFormat = 0x42475241 /* 'BGRA' */;
		s->bytesPerElement = 4;
	}
	return kIOReturnSuccess;
}

/* Per-client mapping of one surface. */
class B2LSurfaceRef : public OSObject {
	OSDeclareDefaultStructors(B2LSurfaceRef);

public:
	B2LSurface *surface;
	IOMemoryMap  *data;
	IOMemoryMap  *state;
	uint32_t      count;
	struct b2l_surface_use use;     /* guarded by the client's lock */

	bool init() APPLE_KEXT_OVERRIDE { return OSObject::init(); }
	void free() APPLE_KEXT_OVERRIDE;
};

OSDefineMetaClassAndStructors(B2LSurfaceRef, OSObject);

static volatile int32_t *
b2l_surface_use_page(B2LSurface *s)
{
	return (volatile int32_t *)((uint8_t *)s->state->getBytesNoCopy() + B2L_SURFACE_STATE_USE);
}

void
B2LSurfaceRef::free()
{
	OSSafeReleaseNULL(data);
	OSSafeReleaseNULL(state);
	if (surface != NULL) {
		b2l_surface_use_drop(&use, b2l_surface_use_page(surface));
		b2l_surface_put(surface);
		surface->release();
		surface = NULL;
	}
	OSObject::free();
}

class IOCoreSurfaceRoot : public IOService {
	OSDeclareDefaultStructors(IOCoreSurfaceRoot);

public:
	bool start(IOService *provider) APPLE_KEXT_OVERRIDE;
};

OSDefineMetaClassAndStructors(IOCoreSurfaceRoot, IOService);

bool
IOCoreSurfaceRoot::start(IOService *provider)
{
	if (!IOService::start(provider)) {
		return false;
	}
	b2l_surface_init_lock();
	setProperty(kIOUserClientClassKey, "IOSurfaceRootUserClient");
	registerService();
	IOLog("B2L SURF: IOCoreSurfaceRoot registered\n");
	return true;
}

class IOSurfaceRootUserClient : public IOUserClient {
	OSDeclareDefaultStructors(IOSurfaceRootUserClient);

	task_t   fTask;
	IOLock  *fLock;
	OSArray *fRefs;
	OSArray *fBridged;      /* names from selector 54, or NULL; fLock */
	struct b2l_surface_asyncs fAsyncs;              /* b2l_surface_notify_lock */
	IOSurfaceRootUserClient  *fNextNotified;        /* same */
	bool     fIsNotified;                           /* same: in the list */
	bool     fClosed;                               /* same: takes no more */

	B2LSurfaceRef *findRef(uint32_t id, unsigned int *index);
	IOReturn addRef(B2LSurface *s, B2LSurfaceRef **refOut, bool cachedLookup, bool *counted);
	IOReturn returnSurface(B2LSurface *s, IOExternalMethodArguments *args, bool cachedLookup = false);
	IOReturn create(IOExternalMethodArguments *args);
	IOReturn metadata(uint32_t selector, IOExternalMethodArguments *args);
	IOReturn setBridgedKeys(IOExternalMethodArguments *args);
	IOReturn addAsync(uint32_t kind, IOExternalMethodArguments *args);
	IOReturn removeAsync(uint32_t kind, uint64_t object);
	void dropAsyncs(void);
	static void surfaceUnused(uint32_t id);

public:
	bool initWithTask(task_t owningTask, void *securityID, UInt32 type) APPLE_KEXT_OVERRIDE;
	void free() APPLE_KEXT_OVERRIDE;
	IOReturn clientClose(void) APPLE_KEXT_OVERRIDE;
	IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *args,
	    IOExternalMethodDispatch *dispatch, OSObject *target,
	    void *reference) APPLE_KEXT_OVERRIDE;
	IOExternalTrap *getTargetAndTrapForIndex(IOService **targetP, UInt32 index) APPLE_KEXT_OVERRIDE;

	IOReturn trapUseCount(void *id, void *category, void *, void *, void *, void *);
	IOReturn trapUseCountDown(void *id, void *category, void *, void *, void *, void *);
	IOReturn changeUse(uint32_t id, uint64_t category, int32_t by);
	IOReturn trapLock(void *id, void *options, void *seedOut, void *, void *, void *);
	IOReturn trapUnlock(void *id, void *options, void *seedOut, void *, void *, void *);
	IOReturn trapRelease(void *id, void *, void *, void *, void *, void *);
	IOReturn trapRemoveBridged(void *id, void *seedOut, void *, void *, void *, void *);
	IOReturn trapRemoveBulk(void *id, void *mask, void *, void *, void *, void *);
};

OSDefineMetaClassAndStructors(IOSurfaceRootUserClient, IOUserClient);

static uint64_t b2l_surf_logged;      /* selectors / traps already logged (< 64) */

static void
b2l_surf_log_once(const char *what, uint32_t n)
{
	uint32_t bit = (what[0] == 't' ? 48 : 0) + n;
	if (bit >= 64 || (b2l_surf_logged & (1ULL << bit))) {
		return;
	}
	b2l_surf_logged |= 1ULL << bit;
	char name[32];
	proc_selfname(name, sizeof(name));
	IOLog("B2L SURF: %s %s %u\n", name, what, n);
}

bool
IOSurfaceRootUserClient::initWithTask(task_t owningTask, void *securityID, UInt32 type)
{
    b2l_diag_record("B2L SURF OPEN: pid=%d type=%u\n",proc_selfpid(),type);
	if (!IOUserClient::initWithTask(owningTask, securityID, type)) {
		return false;
	}
	setProperty(kIOUserClientDefaultLockingKey,kOSBooleanTrue);
	fTask = owningTask;
	bzero(&fAsyncs, sizeof(fAsyncs));
	fNextNotified = NULL;
	fIsNotified = fClosed = false;
	fLock = IOLockAlloc();
	fRefs = OSArray::withCapacity(16);
	return fLock != NULL && fRefs != NULL;
}

void
IOSurfaceRootUserClient::free()
{
	dropAsyncs();
	OSSafeReleaseNULL(fRefs);
	OSSafeReleaseNULL(fBridged);
	if (fLock != NULL) {
		IOLockFree(fLock);
		fLock = NULL;
	}
	IOUserClient::free();
}

IOReturn
IOSurfaceRootUserClient::clientClose(void)
{
	dropAsyncs();
	IOLockLock(fLock);
	fRefs->flushCollection();
	IOLockUnlock(fLock);
	terminate();
	return kIOReturnSuccess;
}

/* b2l_surf_notify=0: calls 17, 18, 40 and 41 are refused, as before. */
static bool
b2l_surface_notify_wanted(void)
{
	static int wanted = -1;
	if (wanted < 0) {
		int on = 1;
		PE_parse_boot_argn("b2l_surf_notify", &on, sizeof(on));
		wanted = on != 0;
	}
	return wanted;
}

/* When this answers success, the send right in the reference is ours. */
IOReturn
IOSurfaceRootUserClient::addAsync(uint32_t kind, IOExternalMethodArguments *args)
{
	if (args->asyncWakePort == MACH_PORT_NULL || args->asyncReference == NULL) {
		return kIOReturnBadArgument;
	}
	struct b2l_surface_async *n = IOMallocType(struct b2l_surface_async);
	IOLockLock(b2l_surface_notify_lock);
	bool kept = !fClosed && b2l_surface_async_add(&fAsyncs, n, kind, args->asyncReference, args->asyncReferenceCount);
	if (kept && kind == kB2LSurfaceNotifyUnused && !fIsNotified) {
		fNextNotified = b2l_surface_notified;
		b2l_surface_notified = this;
		fIsNotified = true;
	}
	IOLockUnlock(b2l_surface_notify_lock);
	if (!kept) {
		IOFreeType(n, struct b2l_surface_async);
		return kIOReturnBadArgument;
	}
	return kIOReturnSuccess;
}

IOReturn
IOSurfaceRootUserClient::removeAsync(uint32_t kind, uint64_t object)
{
	IOLockLock(b2l_surface_notify_lock);
	struct b2l_surface_async *n = b2l_surface_async_take(&fAsyncs, kind, object);
	IOLockUnlock(b2l_surface_notify_lock);
	if (n == NULL) {
		return kIOReturnNotFound;
	}
	releaseAsyncReference64(n->ref);
	IOFreeType(n, struct b2l_surface_async);
	return kIOReturnSuccess;
}

void
IOSurfaceRootUserClient::dropAsyncs(void)
{
	struct b2l_surface_async *n;

	IOLockLock(b2l_surface_notify_lock);
	fClosed = true;
	if (fIsNotified) {
		IOSurfaceRootUserClient **p = &b2l_surface_notified;
		while (*p != this) {
			p = &(*p)->fNextNotified;
		}
		*p = fNextNotified;
		fIsNotified = false;
	}
	struct b2l_surface_asyncs all = fAsyncs;
	bzero(&fAsyncs, sizeof(fAsyncs));
	IOLockUnlock(b2l_surface_notify_lock);
	while ((n = b2l_surface_async_take(&all, 0, 0)) != NULL) {
		releaseAsyncReference64(n->ref);
		IOFreeType(n, struct b2l_surface_async);
	}
}

/*
 * Tell the clients that hold the surface and asked. The message is dropped if
 * their port is full; it only says "look again", and the next one says it too.
 */
void
IOSurfaceRootUserClient::surfaceUnused(uint32_t id)
{
	static uint32_t sent;

	if (__atomic_load_n(&b2l_surface_notified, __ATOMIC_RELAXED) == NULL) {
		return;
	}
	IOLockLock(b2l_surface_notify_lock);
	for (IOSurfaceRootUserClient *c = b2l_surface_notified; c != NULL; c = c->fNextNotified) {
		IOLockLock(c->fLock);
		bool holds = c->findRef(id, NULL) != NULL;
		IOLockUnlock(c->fLock);
		for (struct b2l_surface_async *n = c->fAsyncs.first; holds && n != NULL; n = n->next) {
			if (n->kind == kB2LSurfaceNotifyUnused) {
				io_user_reference_t say[2] = { 0, id };         /* the library passes on the second */
				IOReturn ret = sendAsyncResult64WithOptions(n->ref, kIOReturnSuccess, say, 2,
				    kIOUserNotifyOptionCanDrop);
				uint32_t k = __atomic_add_fetch(&sent, 1, __ATOMIC_RELAXED);
				if (k <= 4 || k % 4096 == 0) {
					b2l_diag_record("B2L SURF: surface %u is free, notice %u -> 0x%x\n", id, k, ret);
				}
			}
		}
	}
	IOLockUnlock(b2l_surface_notify_lock);
}

/* Lock held. */
B2LSurfaceRef *
IOSurfaceRootUserClient::findRef(uint32_t id, unsigned int *index)
{
	for (unsigned int i = 0; i < fRefs->getCount(); i++) {
		B2LSurfaceRef *ref = (B2LSurfaceRef *)fRefs->getObject(i);
		if (ref->surface->id == id) {
			if (index != NULL) {
				*index = i;
			}
			return ref;
		}
	}
	return NULL;
}

/*
 * Count one more create/lookup of s by this client, mapping it into the
 * task the first time. Takes over the caller's user count on s.
 */
IOReturn
IOSurfaceRootUserClient::addRef(B2LSurface *s, B2LSurfaceRef **refOut, bool cachedLookup, bool *counted)
{
	*counted = false;
	IOLockLock(fLock);
	B2LSurfaceRef *ref = findRef(s->id, NULL);
	if (ref != NULL && ref->surface == s) {
		if (!cachedLookup) { ref->count++; *counted = true; }
		ref->retain(); /* protect it before dropping the client lock */
		IOLockUnlock(fLock);
		b2l_surface_put(s);
		*refOut = ref;
		return kIOReturnSuccess;
	}
	IOLockUnlock(fLock);

	ref = OSTypeAlloc(B2LSurfaceRef);
	if (ref == NULL || !ref->init()) {
		OSSafeReleaseNULL(ref);
		b2l_surface_put(s);
		return kIOReturnNoMemory;
	}
	s->retain();
	ref->surface = s;
	ref->count = 1;
	ref->data = s->memory->createMappingInTask(fTask, 0, kIOMapAnywhere | s->mapCache);
	ref->state = s->state->createMappingInTask(fTask, 0, kIOMapAnywhere | kIOMapReadOnly);
	if (ref->data == NULL || ref->state == NULL) {
		ref->release();
		return kIOReturnVMError;
	}
	IOLockLock(fLock);
	B2LSurfaceRef *raced = findRef(s->id, NULL);
	if (raced != NULL && raced->surface == s) {
		/* Another thread mapped it meanwhile: use its cached mapping. */
		if (!cachedLookup) { raced->count++; *counted = true; }
		raced->retain();
		IOLockUnlock(fLock);
		ref->release();
		*refOut = raced;
		return kIOReturnSuccess;
	}
	if (!fRefs->setObject(ref)) {
		IOLockUnlock(fLock);
		ref->release();
		return kIOReturnNoMemory;
	}
	*counted = true;
	IOLockUnlock(fLock);
	/* Transfer our retain to returnSurface; fRefs owns its own. */
	*refOut = ref;
	return kIOReturnSuccess;
}

static void
put32(uint8_t *p, uint32_t off, uint32_t v)
{
	memcpy(p + off, &v, 4);
}

static void
put64(uint8_t *p, uint32_t off, uint64_t v)
{
	memcpy(p + off, &v, 8);
}

/* IOSurface.framework's lock result (copied to IOSurfaceClient + 0x70). */
static void
b2l_surface_fill_result(B2LSurface *s, B2LSurfaceRef *ref, uint8_t *out)
{
    bzero(out, B2L_SURFACE_RESULT_SIZE);
    put64(out,0x00,ref->data->getAddress());
    put64(out,0x08,ref->state->getAddress());
    put64(out,0x10,ref->state->getAddress()+B2L_SURFACE_TIMESTAMPS);
    put32(out,0x18,s->id);
    put64(out,0x20,s->allocSize);put64(out,0x28,s->width);
    put64(out,0x30,s->height);put64(out,0x38,s->bytesPerRow);
    put64(out,0x40,s->offset);put32(out,0x48,s->pixelFormat);
    put64(out,0x50,s->allocSize);put32(out,0x58,s->planeCount);
    /* Plane i: 0x98 bytes at 0x88 + i*0x98 (IOSurface.framework 23G90 reads the
     * copied result at +0x70: width +0, height +8, offset +0x18, bytes per row
     * +0x20, size +0x28, bytes per element u16 +0x30, element w/h u8 +0x32/+0x33,
     * extended pixels right, bottom, left, top u32 +0x88; those of the first
     * entry are read for a surface without planes too).
     * 0x88 + 20 * 0x98 is exactly B2L_SURFACE_RESULT_SIZE. */
    for(uint32_t i=0;i<s->planeCount&&i<B2L_SURFACE_MAX_PLANES;i++){
        const struct b2l_surface_plane *pl=&s->planes[i];
        size_t at=0x88+(size_t)i*0x98;
        put64(out,at+0x00,pl->width);put64(out,at+0x08,pl->height);
        put64(out,at+0x18,pl->offset);put64(out,at+0x20,pl->bytesPerRow);
        put64(out,at+0x28,pl->size);
        memcpy(out+at+0x30,&pl->bytesPerElement,2);out[at+0x32]=pl->elementWidth;out[at+0x33]=pl->elementHeight;
    }
    for(uint32_t i=0;i<(s->planeCount?s->planeCount:1)&&i<B2L_SURFACE_MAX_PLANES;i++)
        memcpy(out+0x88+(size_t)i*0x98+0x88,s->extended[i],sizeof(s->extended[i]));
    memcpy(out+0x60,&s->bytesPerElement,2);out[0x62]=s->elementWidth;out[0x63]=s->elementHeight;
    put32(out,0x64,s->cacheMode);put32(out,0x70,s->parentID);

}

static IOReturn
b2l_struct_out(IOExternalMethodArguments *args, const void *buf, uint32_t len)
{
	if (args->structureOutputDescriptor != NULL) {
		if (len > args->structureOutputDescriptor->getLength()) {
			return kIOReturnNoSpace;
		}
		if (b2l_descriptor_write(args->structureOutputDescriptor, 0, buf, len) != len) {
			return kIOReturnVMError;
		}
		args->structureOutputDescriptorSize = len;
		return kIOReturnSuccess;
	}
	if (args->structureOutput == NULL || len > args->structureOutputSize) {
		return kIOReturnNoSpace;
	}
	memcpy(args->structureOutput, buf, len);
	args->structureOutputSize = len;
	return kIOReturnSuccess;
}

/* Map s for this client and answer with its lock result. Takes s's user count. */
IOReturn
IOSurfaceRootUserClient::returnSurface(B2LSurface *s, IOExternalMethodArguments *args, bool cachedLookup)
{
	B2LSurfaceRef *ref = NULL;
	bool counted = false;
	IOReturn ret = addRef(s, &ref, cachedLookup, &counted);
	if (ret != kIOReturnSuccess) {
		return ret;
	}
	uint8_t *out = (uint8_t *)IOMallocZeroData(B2L_SURFACE_RESULT_SIZE);
	if (out == NULL) {
		ret = kIOReturnNoMemory;
	} else {
		b2l_surface_fill_result(s, ref, out);
		/* Selector 34 tells the framework to reuse its cached client object.
		 * Its userspace retain does not require another kernel mapping count. */
		if (cachedLookup && !counted) put64(out, 0, UINT64_MAX);
		ret = b2l_struct_out(args, out, B2L_SURFACE_RESULT_SIZE);
		IOFreeData(out, B2L_SURFACE_RESULT_SIZE);
	}
	ref->release();
	if (ret != kIOReturnSuccess && counted) {
		/* Undo only the count added by this request, never a cached mapping. */
		trapRelease((void *)(uintptr_t)s->id, NULL, NULL, NULL, NULL, NULL);
	}
	return ret;
}

IOReturn
IOSurfaceRootUserClient::create(IOExternalMethodArguments *args)
{
	const char *buf = (const char *)args->structureInput;
	uint32_t len = args->structureInputSize;
	char *copy = NULL;
	IOReturn ret;

	if (args->structureInputDescriptor != NULL) {
		len = (uint32_t)args->structureInputDescriptor->getLength();
		if (len == 0 || len > B2L_SURFACE_MAX_PROPS) {
			return kIOReturnBadArgument;
		}
		copy = (char *)IOMallocData(len);
		if (copy == NULL) {
			return kIOReturnNoMemory;
		}
		if(b2l_descriptor_read(args->structureInputDescriptor, 0,copy,len)!=len){IOFreeData(copy,len);return kIOReturnNoSpace;}
		buf = copy;
	}
	OSObject *obj = (buf != NULL && len > 0 && len <= B2L_SURFACE_MAX_PROPS) ? OSUnserializeXML(buf, len) : NULL;
	if (copy != NULL) {
		IOFreeData(copy, len);
	}
	OSDictionary *props = OSDynamicCast(OSDictionary, obj);
	if (props == NULL) {
		OSSafeReleaseNULL(obj);
		IOLog("B2L SURF: create: bad property dictionary (%u bytes)\n", len);
		return kIOReturnBadArgument;
	}

	B2LSurface *s = b2l_surface_alloc();
	if (s == NULL) {
		props->release();
		return kIOReturnNoMemory;
	}
	s->parentID = args->scalarInputCount > 0 ? (uint32_t)args->scalarInput[0] : 0;
	s->ownerPid = proc_selfpid();
	proc_selfname(s->ownerName, sizeof(s->ownerName));
	ret = b2l_surface_layout(s, props);
	if (ret == kIOReturnSuccess) {
		if (b2l_surface_take_block(s)) {
			bzero((void *)s->blockPixels, s->allocSize);
			s->mapCache = kIOMapDefaultCache;
			if (!b2l_surface_publish(s)) {
				ret = kIOReturnNoResources;
			}
		} else {
			IOBufferMemoryDescriptor *mem = NULL;
			if ((uint64_t)OSAddAtomic64(s->allocSize, (volatile SInt64 *)&b2l_surface_wired) +
			    s->allocSize <= b2l_surface_wired_max()) {
				mem = IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task,
				    kIODirectionInOut | kIOMemoryKernelUserShared, s->allocSize, page_size);
			}
			if (mem == NULL) {
				OSAddAtomic64(-(SInt64)s->allocSize, (volatile SInt64 *)&b2l_surface_wired);
				ret = kIOReturnNoMemory;
				b2l_surface_report_wired(true);
			} else {
				bzero(mem->getBytesNoCopy(), s->allocSize);
				s->memory = mem;
				s->mapCache = kIOMapDefaultCache;
				if (!b2l_surface_publish(s)) {
					ret = kIOReturnNoResources;
				}
				b2l_surface_report_wired(false);
			}
		}
	}
	if (b2l_surface_creates_logged < 64 || (ret != kIOReturnSuccess && b2l_surface_creates_logged < 256)) {
		char name[32];
		proc_selfname(name, sizeof(name));
		b2l_surface_creates_logged++;
		IOLog("B2L SURF: %s create id %u %ux%u fmt 0x%x bpe %u bpr %u planes %u size %u keys %u -> 0x%x\n",
		    name, s->id, s->width, s->height, s->pixelFormat, s->bytesPerElement,
		    s->bytesPerRow, s->planeCount, s->allocSize, props->getCount(), ret);
	}
	props->release();
	if (ret != kIOReturnSuccess) {
		s->release();
		return ret;
	}
	ret = returnSurface(s, args);   /* takes the creator's user count */
	s->release();
	return ret;
}

/* b2l_surf_remove=0: what was once attached to a surface stays, as before. */
static bool
b2l_surface_remove_wanted(void)
{
	static int wanted = -1;
	if (wanted < 0) {
		int on = 1;
		PE_parse_boot_argn("b2l_surf_remove", &on, sizeof(on));
		wanted = on != 0;
	}
	return wanted;
}

IOReturn
IOSurfaceRootUserClient::externalMethod(uint32_t selector, IOExternalMethodArguments *args,
    __unused IOExternalMethodDispatch *dispatch, __unused OSObject *target,
    __unused void *reference)
{
    static unsigned samples;
    if(__atomic_fetch_add(&samples,1,__ATOMIC_RELAXED)<64)
        b2l_diag_record("B2L SURF CALL: pid=%d selector=%u scalar_in=%u struct_in=%llu struct_out=%llu\n",
            proc_selfpid(),selector,args?args->scalarInputCount:0,
            args?(uint64_t)args->structureInputSize:0,args?(uint64_t)args->structureOutputSize:0);

	if(!args || (args->scalarInputCount && !args->scalarInput))return kIOReturnBadArgument;
    uint64_t arg0 = args->scalarInputCount > 0 ? args->scalarInput[0] : 0;

	switch (selector) {
	case kB2LSurfaceLimits: {
		if (args->scalarInputCount != 0 || args->scalarOutputCount != 0 ||
		    args->structureInputSize != 0 || args->structureInputDescriptor != NULL) {
			return kIOReturnBadArgument;
		}
		uint8_t limits[0x28] = { 0 };
		put32(limits, 0x0, B2L_SURFACE_ROW_ALIGN - 1);
		put32(limits, 0x4, B2L_SURFACE_ROW_ALIGN - 1);
		/* iOS 26 IOSurfaceClientGetPropertyMaximum reads these u64 fields.
		 * CI::SWContext caches the width as its input/output/texture limit;
		 * zero rejects every nonempty image. Keep the advertised dimensions
		 * tied to layout validation, with the existing per-allocation ceiling
		 * as the largest possible single row. Aggregate wiring is unchanged. */
		put64(limits, 0x08, B2L_SURFACE_MAX_ALLOC);
		put64(limits, 0x10, B2L_SURFACE_MAX_DIM);
		put64(limits, 0x18, B2L_SURFACE_MAX_DIM);
		limits[0x22] = 1;
		IOReturn result = b2l_struct_out(args, limits, sizeof(limits));
		static unsigned logged;
		if (result == kIOReturnSuccess &&
		    __atomic_fetch_add(&logged, 1, __ATOMIC_RELAXED) == 0) {
			b2l_diag_record("B2L SURF LIMITS: width=%u height=%u row=%u abi=1\n",
			    B2L_SURFACE_MAX_DIM, B2L_SURFACE_MAX_DIM, B2L_SURFACE_MAX_ALLOC);
		}
		return result;
	}
	case kB2LSurfaceSetYCbCrMatrix:
	case kB2LSurfaceSetValue:
	case kB2LSurfaceCopyValues:
	case kB2LSurfaceSetBulkAttachments:
		return metadata(selector, args);
	case kB2LSurfaceRemoveValue:
		if (!b2l_surface_remove_wanted()) {
			b2l_surf_log_once("unsupported", selector);
			return kIOReturnUnsupported;
		}
		return metadata(selector, args);
	case kB2LSurfaceCreate:
		return create(args);
	case kB2LSurfaceLookup: {
		B2LSurface *s = b2l_surface_copy((uint32_t)arg0);
		IOReturn ret = kIOReturnNotFound;
		if (s != NULL) {
			ret = b2l_surface_get(s) ? returnSurface(s, args) : kIOReturnNotFound;
			s->release();
		}
		b2l_surf_log_once("sel", selector);
		return ret;
	}
	case kB2LSurfaceLookupFromPort: {
		OSObject *obj = NULL;
		IOReturn ret = IOUserClient::copyObjectForPortNameInTask(fTask, (mach_port_name_t)arg0, &obj);
		B2LSurface *s = OSDynamicCast(B2LSurface, obj);
		if (ret == kIOReturnSuccess) {
			ret = (s != NULL && b2l_surface_get(s)) ? returnSurface(s, args, true) : kIOReturnBadArgument;
		}
		OSSafeReleaseNULL(obj);
		b2l_surf_log_once("sel", selector);
		return ret;
	}
	case kB2LSurfaceSetPurgeable: {
		/* IOSurfaceClientSetPurgeable: in [id, new state], out [old state]. */
		if (args->scalarInputCount != 2 || args->scalarOutputCount < 1) return kIOReturnBadArgument;
		B2LSurface *s = b2l_surface_copy((uint32_t)arg0);
		if (s == NULL) return kIOReturnNotFound;
		uint64_t old = 0;
		IOReturn ret = b2l_surface_purgeable(&s->purgeState, args->scalarInput[1], &old) == 0 ?
		    kIOReturnSuccess : kIOReturnBadArgument;
		if (ret == kIOReturnSuccess) {
			args->scalarOutput[0] = old;
			args->scalarOutputCount = 1;
		}
		s->release();
		b2l_surf_log_once("sel", selector);
		return ret;
	}
	case kB2LSurfaceCreatePort: {
		B2LSurface *s = b2l_surface_copy((uint32_t)arg0);
		if (s == NULL || args->scalarOutputCount < 1) {
			OSSafeReleaseNULL(s);
			return kIOReturnNotFound;
		}
		args->scalarOutput[0] = b2l_surface_port_in_task(s, fTask);
		args->scalarOutputCount = 1;
		s->release();
		b2l_surf_log_once("sel", selector);
		return kIOReturnSuccess;
	}
	case kB2LSurfaceSetNotify:
	case kB2LSurfaceAddListener: {
		if (!b2l_surface_notify_wanted()) {
			b2l_surf_log_once("unsupported", selector);
			return kIOReturnUnsupported;
		}
		IOReturn ret = addAsync(selector == kB2LSurfaceSetNotify ? kB2LSurfaceNotifyUnused : kB2LSurfaceNotifyEvent, args);
		b2l_surf_log_once(ret == kIOReturnSuccess ? "sel" : "refused", selector);
		return ret;
	}
	case kB2LSurfaceRemoveNotify: {
		/* in: { 0, the notifier, 0 } */
		uint64_t in[3];
		if (args->structureInput == NULL || args->structureInputSize != sizeof(in)) return kIOReturnBadArgument;
		memcpy(in, args->structureInput, sizeof(in));
		return removeAsync(kB2LSurfaceNotifyUnused, in[1]);
	}
	case kB2LSurfaceRemoveListener:
		if (args->scalarInputCount != 1) return kIOReturnBadArgument;
		return removeAsync(kB2LSurfaceNotifyEvent, arg0);
	case kB2LSurfaceSetOwnership: {
		/* in: [id, task, ledger, options]: whose footprint the pages count
		 * for. Surfaces are the kernel's own wired memory here and count for
		 * nobody, before the call and after it. */
		if (args->scalarInputCount != 4) return kIOReturnBadArgument;
		B2LSurface *s = b2l_surface_copy((uint32_t)arg0);
		if (s == NULL) return kIOReturnNotFound;
		s->release();
		b2l_surf_log_once("sel", selector);
		return kIOReturnSuccess;
	}
	case kB2LSurfaceSetDetachCode: {
		/* in: [id, mask, value, time or 0]. QuartzCore notes why a layer was
		 * not given to the display by itself; the library reads the word
		 * from the shared page. */
		if (args->scalarInputCount != 4) return kIOReturnBadArgument;
		B2LSurface *s = b2l_surface_copy((uint32_t)arg0);
		if (s == NULL) return kIOReturnNotFound;
		uint64_t *page = (uint64_t *)((uint8_t *)s->state->getBytesNoCopy() + B2L_SURFACE_TIMESTAMPS);
		IOLockLock(b2l_surface_lock);
		page[5] = b2l_surface_detach_code(page[5], args->scalarInput[1], args->scalarInput[2]);
		if (args->scalarInput[3] != 0) page[2] = args->scalarInput[3];
		IOLockUnlock(b2l_surface_lock);
		s->release();
		b2l_surf_log_once("sel", selector);
		return kIOReturnSuccess;
	}
	case kB2LSurfaceQueryTransactions: {
		/* IOSurfaceQueryTransactionList: in [id, buffer, entries, two filters],
		 * out [written, in the list, selected]. Shared events are never put on
		 * a surface here (that call is refused), so every list is empty and
		 * the buffer stays untouched. QuartzCore asks for each surface it
		 * draws; an error was a fault message in the log every time. */
		if (args->scalarInputCount != 5 || args->scalarOutputCount < 3 ||
		    args->scalarOutput == NULL) return kIOReturnBadArgument;
		B2LSurface *s = b2l_surface_copy((uint32_t)arg0);
		if (s == NULL) return kIOReturnNotFound;
		s->release();
		bzero(args->scalarOutput, 3 * sizeof(args->scalarOutput[0]));
		args->scalarOutputCount = 3;
		b2l_surf_log_once("sel", selector);
		return kIOReturnSuccess;
	}
	case kB2LSurfaceSetBridgedKeys: {
		/* A 12-byte header followed by serialized key names. Any output the
		 * caller asked for is returned zeroed, never uninitialized. */
		uint64_t size = args->structureInputDescriptor != NULL ?
		    args->structureInputDescriptor->getLength() : args->structureInputSize;
		if (size < 12) {
			return kIOReturnBadArgument;
		}
		IOReturn kept = setBridgedKeys(args);
		if (args->scalarOutput != NULL) {
			bzero(args->scalarOutput, args->scalarOutputCount * sizeof(args->scalarOutput[0]));
		}
		if (args->structureOutputDescriptor == NULL && args->structureOutput != NULL) {
			bzero(args->structureOutput, args->structureOutputSize);
		}
		static unsigned logged;
		if (__atomic_fetch_add(&logged, 1, __ATOMIC_RELAXED) < 8) {
			b2l_diag_record("B2L SURF BRIDGED KEYS: pid=%d bytes=%llu scalars=%u out=%u/%llu kept=0x%x\n",
			    proc_selfpid(), size, args->scalarInputCount, args->scalarOutputCount,
			    (uint64_t)args->structureOutputSize, kept);
		}
		return kIOReturnSuccess;
	}
    default:
        b2l_surf_log_once("unsupported",selector);
        return kIOReturnUnsupported;
	}
}

/* b2l_surf_use=0: answer as before, and every surface looks free. */
IOReturn
IOSurfaceRootUserClient::changeUse(uint32_t id, uint64_t category, int32_t by)
{
	static int wanted = -1;
	if (wanted < 0) {
		int on = 1;
		PE_parse_boot_argn("b2l_surf_use", &on, sizeof(on));
		wanted = on != 0;
	}
	if (!wanted) {
		return kIOReturnSuccess;
	}
	IOLockLock(fLock);
	B2LSurfaceRef *ref = findRef(id, NULL);
	IOReturn ret = ref == NULL ? kIOReturnNotFound :
	    b2l_surface_use_change(&ref->use, b2l_surface_use_page(ref->surface), category, by) ?
	    kIOReturnSuccess : kIOReturnBadArgument;
	bool ended = ret == kIOReturnSuccess && b2l_surface_use_ended(b2l_surface_use_page(ref->surface), by);
	IOLockUnlock(fLock);
	if (ended) {
		surfaceUnused(id);
	}
	return ret;
}

IOReturn
IOSurfaceRootUserClient::trapUseCount(void *id, void *category, void *, void *, void *, void *)
{
	return changeUse((uint32_t)(uintptr_t)id, (uintptr_t)category, 1);
}

IOReturn
IOSurfaceRootUserClient::trapUseCountDown(void *id, void *category, void *, void *, void *, void *)
{
	return changeUse((uint32_t)(uintptr_t)id, (uintptr_t)category, -1);
}

static IOReturn
b2l_surface_seed_out(B2LSurface *s, void *seedOut, bool bump)
{
	uint32_t seed = bump ? OSIncrementAtomic((volatile SInt32 *)b2l_surface_seed(s)) + 1 :
	    *b2l_surface_seed(s);
	if (seedOut != NULL && copyout(&seed, (user_addr_t)seedOut, sizeof(seed)) != 0) {
		return kIOReturnBadArgument;
	}
	return kIOReturnSuccess;
}

/* Retained surface this client created or looked up, or NULL. */
static B2LSurface *
b2l_surface_held(IOLock *lock, OSArray *refs, uint32_t id)
{
	B2LSurface *s = NULL;
	IOLockLock(lock);
	for (unsigned int i = 0; i < refs->getCount(); i++) {
		B2LSurfaceRef *ref = (B2LSurfaceRef *)refs->getObject(i);
		if (ref->surface->id == id) {
			s = ref->surface;
			s->retain();
			break;
		}
	}
	IOLockUnlock(lock);
	return s;
}

/* BEGIN B2L SURFACE METADATA: shipped IOSurface.framework selectors 5/9/10/11/27/54, traps 8/9. */
/* Bound the native deserializer and forbid references to collections: those
 * can form retain cycles. Leaf references from IOCFSerialize remain valid. */
static bool
b2l_surface_serialization_valid(const uint8_t *p, uint32_t size)
{
	if (size < 4 || size > B2L_SURFACE_MAX_PROPS) return false;
	uint32_t signature;
	memcpy(&signature, p, 4);
	if (signature != 0xd3) {
		/* Indexed binary is not emitted by the shipped IOCFSerialize(..., 1). */
		if (p[0] == 0xd4 || p[size - 1] != 0) return false;
		const char *text = (const char *)p;
		if (strnstr(text, "ID=", size) || strnstr(text, "IDREF=", size) ||
		    strnstr(text, "<!DOCTYPE", size) || strnstr(text, "<!ENTITY", size)) return false;
		uint32_t depth = 0;
		for (uint32_t i = 0; i + 1 < size; i++) {
			if (p[i] != '<' || p[i + 1] == '?' || p[i + 1] == '!') continue;
			if (p[i + 1] == '/') { if (depth == 0) return false; depth--; }
			else {
				if (++depth > 32) return false;
				uint32_t j = i + 1;
				while (j < size && p[j] != '>') j++;
				if (j == size) return false;
				/* IDs with whitespace around '=' are references too. */
				for (uint32_t k = i + 1; k + 2 < j; k++) {
					if ((p[k] == ' ' || p[k] == '\t' || p[k] == '\r' || p[k] == '\n') &&
					    p[k + 1] == 'I' && p[k + 2] == 'D') return false;
				}
				if (j > i && p[j - 1] == '/') depth--;
			}
		}
		return depth == 0;
	}
	/* One byte per object, bounded before allocation by the input size. */
	uint8_t *types = (uint8_t *)IOMallocZeroData(size / 4);
	if (types == NULL) return false;
	uint32_t count = 0, pos = 4;
	bool valid = true;
	while (pos < size && valid) {
		if (size - pos < 4 || count >= 4096) { valid = false; break; }
		uint32_t token;
		memcpy(&token, p + pos, 4); pos += 4;
		uint32_t type = (token >> 24) & 0x7f, length = token & 0xffffff;
		uint32_t bytes = 0;
		if (type == 12) { /* reference: never allow a collection target */
			if (length >= count || types[length] <= 3) valid = false;
			continue;
		}
		types[count++] = (uint8_t)type;
		switch (type) {
		case 1: case 2: case 3:
			if (length > 4096) valid = false;
			break;
		case 4:
			if (length != 8 && length != 16 && length != 32 && length != 64 &&
			    length != 31 && length != 63) valid = false;
			bytes = 8; break;
		case 8: case 9: case 10:
			bytes = (length + 3) & ~3u; break;
		case 11:
			if (length > 1) valid = false;
			break;
		default: valid = false; break;
		}
		if (bytes > size - pos) valid = false;
		else pos += bytes;
	}
	IOFreeData(types, size / 4);
	return valid && pos == size;
}

/* Read the descriptor length before narrowing; one owned snapshot is used for
 * validation and parsing, including the direct IOKit input case. */
static IOReturn
b2l_surface_metadata_input(IOExternalMethodArguments *args, uint8_t **copy,
    uint32_t *length)
{
	uint64_t n = args->structureInputDescriptor ?
	    args->structureInputDescriptor->getLength() : args->structureInputSize;
	if (n == 0 || n > B2L_SURFACE_MAX_PROPS + 12) return kIOReturnBadArgument;
	*copy = (uint8_t *)IOMallocData((size_t)n);
	if (*copy == NULL) return kIOReturnNoMemory;
	*length = (uint32_t)n;
	if (args->structureInputDescriptor) {
		if (b2l_descriptor_read(args->structureInputDescriptor, 0, *copy, n) == n) return kIOReturnSuccess;
	} else if (args->structureInput) {
		memcpy(*copy, args->structureInput, n);
		return kIOReturnSuccess;
	}
	IOFreeData(*copy, n); *copy = NULL;
	return kIOReturnBadArgument;
}

struct b2l_surface_attachment_span { uint8_t offset, length; };
static const struct b2l_surface_attachment_span b2l_surface_attachment_spans[] = {
	{0x00,32},{0x20,16},{0x30,8},
	{0x38,1},{0x39,1},{0x3a,1},{0x3b,1},{0x3c,1},{0x3d,1},{0x3e,1},{0x3f,1},
	{0x40,24},{0x58,4},{0x5c,8},{0x64,1},{0x68,8},{0x70,4},
	{0x65,1},{0x66,1},{0x74,12},{0x80,2},{0x82,2}
};

/* Caller holds the surface lock. Zero means "not attached" in every field. */
static void
b2l_surface_clear_bulk(B2LSurface *s, uint64_t mask)
{
	uint8_t *state = (uint8_t *)s->state->getBytesNoCopy() + 0x34;
	for (unsigned int i = 0; i < 22; i++) {
		const struct b2l_surface_attachment_span *span = &b2l_surface_attachment_spans[i];
		if (mask & (1ULL << i)) bzero(state + span->offset, span->length);
	}
}

/* Caller holds the surface lock. Validate the whole update before writing. */
static IOReturn
b2l_surface_set_bulk(B2LSurface *s, const uint8_t *input, uint32_t size)
{
	if (size != 160) return kIOReturnBadArgument;
	uint64_t length, mask;
	memcpy(&length, input + 0x88, 8);
	memcpy(&mask, input + 0x90, 8);
	if (length > 132 || (mask & ~0x3fffffULL)) return kIOReturnBadArgument;
	for (unsigned int i = 0; i < 22; i++) {
		const struct b2l_surface_attachment_span *span = &b2l_surface_attachment_spans[i];
		if ((mask & (1ULL << i)) && span->offset + span->length > length)
			return kIOReturnBadArgument;
	}
	uint8_t *state = (uint8_t *)s->state->getBytesNoCopy() + 0x34;
	for (unsigned int i = 0; i < 22; i++) {
		const struct b2l_surface_attachment_span *span = &b2l_surface_attachment_spans[i];
		if (mask & (1ULL << i)) memcpy(state + span->offset, input + span->offset, span->length);
	}
	return kIOReturnSuccess;
}

/* Caller holds the surface lock; next is taken over. Publish only after every
 * allocation and the seed reply (args, if any) succeeds. A short output copy
 * leaves dictionary and seed intact. */
static IOReturn
b2l_surface_publish_values(B2LSurface *s, OSDictionary *next, IOExternalMethodArguments *args)
{
	OSSerialize *serialized = OSSerialize::binaryWithCapacity(256);
	IOReturn ret = kIOReturnNoMemory;
	if (serialized && next->serialize(serialized)) {
		if (serialized->getLength() > B2L_SURFACE_MAX_PROPS) ret = kIOReturnNoSpace;
		else {
			uint8_t *state = (uint8_t *)s->state->getBytesNoCopy();
			uint32_t seed;
			memcpy(&seed, state + 0x20, 4);
			seed = (seed | 1u) + 2u;
			ret = args ? b2l_struct_out(args, &seed, sizeof(seed)) : kIOReturnSuccess;
			if (ret == kIOReturnSuccess) {
				OSSafeReleaseNULL(s->properties);
				OSSafeReleaseNULL(s->serializedProperties);
				s->properties = next; next = NULL;
				s->serializedProperties = serialized; serialized = NULL;
				uint32_t bytes = s->serializedProperties->getLength();
				memcpy(state + 0x28, &bytes, 4);
				__atomic_store_n((uint32_t *)(state + 0x20), seed, __ATOMIC_RELEASE);
			}
		}
	}
	OSSafeReleaseNULL(serialized);
	OSSafeReleaseNULL(next);
	return ret;
}

/* Caller holds the surface lock. */
static IOReturn
b2l_surface_set_values(B2LSurface *s, OSArray *array, IOExternalMethodArguments *args)
{
	uint32_t count = array->getCount();
	OSDictionary *updates = count == 1 ? OSDynamicCast(OSDictionary, array->getObject(0)) : NULL;
	OSString *key = count == 2 ? OSDynamicCast(OSString, array->getObject(1)) : NULL;
	if ((count != 1 || updates == NULL) && (count != 2 || key == NULL))
		return kIOReturnBadArgument;
	OSDictionary *next = s->properties ? OSDictionary::withDictionary(s->properties) :
	    OSDictionary::withCapacity(updates ? updates->getCount() : 1);
	if (next == NULL) return kIOReturnNoMemory;
	bool ok = updates ? next->merge(updates) : next->setObject(key, array->getObject(0));
	if (!ok) { next->release(); return kIOReturnNoMemory; }
	return b2l_surface_publish_values(s, next, args);
}

/* Caller holds the surface lock. An empty name means all but the two the
 * framework itself keeps (_removeAllButNameAndCreation). */
static IOReturn
b2l_surface_remove_value(B2LSurface *s, const char *name, IOExternalMethodArguments *args)
{
	static const char *const kept[] = { "IOSurfaceName", "CreationProperties" };
	OSDictionary *next;
	if (name[0] != 0) {
		if (!strcmp(name, kept[1])) return kIOReturnBadArgument;
		next = s->properties ? OSDictionary::withDictionary(s->properties) : OSDictionary::withCapacity(1);
		if (next == NULL) return kIOReturnNoMemory;
		next->removeObject(name);
	} else {
		next = OSDictionary::withCapacity(2);
		if (next == NULL) return kIOReturnNoMemory;
		for (unsigned int i = 0; s->properties && i < 2; i++) {
			OSObject *value = s->properties->getObject(kept[i]);
			if (value && !next->setObject(kept[i], value)) { next->release(); return kIOReturnNoMemory; }
		}
	}
	return b2l_surface_publish_values(s, next, args);
}

static IOReturn
b2l_surface_copy_values(B2LSurface *s, IOExternalMethodArguments *args)
{
	OSSerialize *serialized = s->serializedProperties;
	if (serialized == NULL) return kIOReturnNotFound;
	uint32_t size = serialized->getLength() + 12;
	uint8_t *out = (uint8_t *)IOMallocZeroData(size);
	if (out == NULL) return kIOReturnNoMemory;
	put32(out, 4, *(uint32_t *)((uint8_t *)s->state->getBytesNoCopy() + 0x20));
	memcpy(out + 12, serialized->text(), size - 12);
	IOReturn ret = b2l_struct_out(args, out, size);
	IOFreeData(out, size);
	return ret;
}

IOReturn
IOSurfaceRootUserClient::metadata(uint32_t selector, IOExternalMethodArguments *args)
{
	uint8_t *input = NULL;
	uint32_t size = 0, id = 0;
	IOReturn ret;
	if (selector == kB2LSurfaceSetYCbCrMatrix) {
		if (args->scalarInputCount != 2 || args->scalarInput[0] > UINT32_MAX ||
		    args->scalarInput[1] > UINT8_MAX) return kIOReturnBadArgument;
		id = (uint32_t)args->scalarInput[0];
	} else {
		ret = b2l_surface_metadata_input(args, &input, &size);
		if (ret != kIOReturnSuccess) return ret;
		if ((selector == kB2LSurfaceSetBulkAttachments && size != 160) ||
		    (selector == kB2LSurfaceCopyValues && size != 13) ||
		    (selector == kB2LSurfaceRemoveValue && (size < 13 || input[size - 1] != 0)) ||
		    (selector == kB2LSurfaceSetValue && size <= 12)) {
			IOFreeData(input, size); return kIOReturnBadArgument;
		}
		memcpy(&id, input + (selector == kB2LSurfaceSetBulkAttachments ? 0x98 : 0), 4);
	}
	B2LSurface *s = b2l_surface_held(fLock, fRefs, id);
	if (s == NULL) { if (input) IOFreeData(input, size); return kIOReturnNotFound; }
	OSObject *object = NULL;
	OSArray *array = NULL;
	if (selector == kB2LSurfaceSetValue) {
		if (b2l_surface_serialization_valid(input + 12, size - 12))
			object = OSUnserializeXML((const char *)input + 12, size - 12);
		array = OSDynamicCast(OSArray, object);
		if (array == NULL) {
			OSSafeReleaseNULL(object); s->release(); IOFreeData(input, size);
			return kIOReturnBadArgument;
		}
	}
	IOLockLock(b2l_surface_lock);
	switch (selector) {
	case kB2LSurfaceSetYCbCrMatrix:
		((uint8_t *)s->state->getBytesNoCopy())[0x6e] = (uint8_t)args->scalarInput[1];
		ret = kIOReturnSuccess; break;
	case kB2LSurfaceSetBulkAttachments:
		ret = b2l_surface_set_bulk(s, input, size); break;
	case kB2LSurfaceSetValue:
		ret = b2l_surface_set_values(s, array, args); break;
	case kB2LSurfaceCopyValues:
		ret = b2l_surface_copy_values(s, args); break;
	case kB2LSurfaceRemoveValue:
		ret = b2l_surface_remove_value(s, (const char *)input + 12, args); break;
	default: ret = kIOReturnUnsupported; break;
	}
	IOLockUnlock(b2l_surface_lock);
	OSSafeReleaseNULL(object);
	s->release();
	if (input) IOFreeData(input, size);
	return ret;
}

/* Selector 54: remember the names for trap 8. A list that cannot be read
 * replaces nothing; the call has always been answered with success. */
IOReturn
IOSurfaceRootUserClient::setBridgedKeys(IOExternalMethodArguments *args)
{
	uint8_t *input = NULL;
	uint32_t size = 0;
	IOReturn ret = b2l_surface_metadata_input(args, &input, &size);
	if (ret != kIOReturnSuccess) return ret;
	OSObject *object = size > 12 && b2l_surface_serialization_valid(input + 12, size - 12) ?
	    OSUnserializeXML((const char *)input + 12, size - 12) : NULL;
	IOFreeData(input, size);
	OSArray *names = OSDynamicCast(OSArray, object);
	if (names == NULL) {
		OSSafeReleaseNULL(object);
		return kIOReturnBadArgument;
	}
	IOLockLock(fLock);
	OSArray *old = fBridged;
	fBridged = names;
	IOLockUnlock(fLock);
	OSSafeReleaseNULL(old);
	return kIOReturnSuccess;
}

/* kIOSurfaceTrapRemoveBulkAttachments. CMPhoto may only set a clean area
 * inside the one a surface has, so one that stays makes a reused surface
 * refuse larger pictures (-16990). */
IOReturn
IOSurfaceRootUserClient::trapRemoveBulk(void *id, void *maskValue, void *, void *, void *, void *)
{
	uint64_t mask = (uint64_t)(uintptr_t)maskValue;
	if (mask & ~0x3fffffULL) return kIOReturnBadArgument;
	B2LSurface *s = b2l_surface_held(fLock, fRefs, (uint32_t)(uintptr_t)id);
	if (s == NULL) return kIOReturnNotFound;
	IOLockLock(b2l_surface_lock);
	b2l_surface_clear_bulk(s, mask);
	IOLockUnlock(b2l_surface_lock);
	s->release();
	return kIOReturnSuccess;
}

/* kIOSurfaceTrapRemoveCoreVideoBridgedValues: all bulk attachments, and the
 * values whose names came with selector 54. Answers the property seed. */
IOReturn
IOSurfaceRootUserClient::trapRemoveBridged(void *id, void *seedOut, void *, void *, void *, void *)
{
	B2LSurface *s = b2l_surface_held(fLock, fRefs, (uint32_t)(uintptr_t)id);
	if (s == NULL) return kIOReturnNotFound;
	IOLockLock(fLock);
	OSArray *names = fBridged;
	if (names) names->retain();
	IOLockUnlock(fLock);
	IOReturn ret = kIOReturnSuccess;
	uint32_t seed;
	IOLockLock(b2l_surface_lock);
	b2l_surface_clear_bulk(s, 0x3fffff);
	OSDictionary *next = names && s->properties ? OSDictionary::withDictionary(s->properties) : NULL;
	if (next) {
		for (unsigned int i = 0; i < names->getCount(); i++) {
			OSString *name = OSDynamicCast(OSString, names->getObject(i));
			if (name) next->removeObject(name);
		}
		if (next->getCount() == s->properties->getCount()) next->release();
		else ret = b2l_surface_publish_values(s, next, NULL);
	} else if (names && s->properties) {
		ret = kIOReturnNoMemory;
	}
	memcpy(&seed, (uint8_t *)s->state->getBytesNoCopy() + 0x20, 4);
	IOLockUnlock(b2l_surface_lock);
	OSSafeReleaseNULL(names);
	s->release();
	if (ret == kIOReturnSuccess && seedOut != NULL &&
	    copyout(&seed, (user_addr_t)seedOut, sizeof(seed)) != 0) ret = kIOReturnBadArgument;
	return ret;
}
/* END B2L SURFACE METADATA */

IOReturn
IOSurfaceRootUserClient::trapLock(void *id, void *options, void *seedOut,
    void *, void *, void *)
{
	B2LSurface *s = b2l_surface_held(fLock, fRefs, (uint32_t)(uintptr_t)id);
	if (s == NULL) {
		return kIOReturnNotFound;
	}
	b2l_surface_gpu_wait(s, 500);
	if (s->leaving && !((uintptr_t)options & kIOSurfaceLockReadOnly)) {
		b2l_fb_let_go(s);
	}
	IOReturn ret = b2l_surface_seed_out(s, seedOut, false);
	s->release();
	return ret;
}

IOReturn
IOSurfaceRootUserClient::trapUnlock(void *id, void *options, void *seedOut,
    void *, void *, void *)
{
	B2LSurface *s = b2l_surface_held(fLock, fRefs, (uint32_t)(uintptr_t)id);
	if (s == NULL) {
		return kIOReturnNotFound;
	}
	IOReturn ret = b2l_surface_seed_out(s, seedOut,
	    !((uintptr_t)options & kIOSurfaceLockReadOnly));
	s->release();
	return ret;
}

IOReturn
IOSurfaceRootUserClient::trapRelease(void *id, void *, void *, void *, void *, void *)
{
	unsigned int index;
	IOLockLock(fLock);
	B2LSurfaceRef *ref = findRef((uint32_t)(uintptr_t)id, &index);
	if (ref != NULL && --ref->count == 0) {
		fRefs->removeObject(index);     /* unmaps and drops the user count */
	}
	IOLockUnlock(fLock);
	return ref != NULL ? kIOReturnSuccess : kIOReturnNotFound;
}

static IOExternalTrap b2l_surface_traps[] = {
	[kB2LSurfaceTrapIncrementUse]  = { NULL, (IOTrap) & IOSurfaceRootUserClient::trapUseCount },
	[kB2LSurfaceTrapDecrementUse]  = { NULL, (IOTrap) & IOSurfaceRootUserClient::trapUseCountDown },
	[kB2LSurfaceTrapLock]          = { NULL, (IOTrap) & IOSurfaceRootUserClient::trapLock },
	[kB2LSurfaceTrapUnlock]        = { NULL, (IOTrap) & IOSurfaceRootUserClient::trapUnlock },
	[kB2LSurfaceTrapRelease]       = { NULL, (IOTrap) & IOSurfaceRootUserClient::trapRelease },
	[kB2LSurfaceTrapReleaseFailed] = { NULL, (IOTrap) & IOSurfaceRootUserClient::trapRelease },
	[6] = { NULL, NULL }, [7] = { NULL, NULL },
	[kB2LSurfaceTrapRemoveBridged] = { NULL, (IOTrap) & IOSurfaceRootUserClient::trapRemoveBridged },
	[kB2LSurfaceTrapRemoveBulk]    = { NULL, (IOTrap) & IOSurfaceRootUserClient::trapRemoveBulk },
};

IOExternalTrap *
IOSurfaceRootUserClient::getTargetAndTrapForIndex(IOService **targetP, UInt32 index)
{
	if (index >= sizeof(b2l_surface_traps) / sizeof(b2l_surface_traps[0]) ||
	    b2l_surface_traps[index].func == NULL ||
	    (index >= kB2LSurfaceTrapRemoveBridged && !b2l_surface_remove_wanted())) {
		b2l_surf_log_once("trap", index);
		return NULL;
	}
	b2l_surf_log_once("trap", index);
	*targetP = this;
	return &b2l_surface_traps[index];
}
#endif /* B2L */
