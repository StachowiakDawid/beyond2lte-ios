#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause
"""Surface notices: IOSurfaceNotifierCreate (calls 17, 18), listeners of shared
events (40, 41), ownership (21) and the detach code (43). The client's methods
and cases are taken from B2LSurface.cpp and run with small stand-ins for the
kernel's types, which count every send right, node and lock."""
import pathlib, subprocess, tempfile
ROOT = pathlib.Path(__file__).resolve().parents[1]
ARM = ROOT / 'xnu-overlay/iokit/Kernel/arm'
source = (ARM / 'B2LSurface.cpp').read_text()
for name, number in (('SetNotify', 17), ('RemoveNotify', 18), ('SetOwnership', 21), ('AddListener', 40),
                     ('RemoveListener', 41), ('SetDetachCode', 43)):
    assert any(line.split() == ['kB2LSurface' + name, '=', f'{number},'] for line in source.splitlines()), name


def between(first, last):
    start = source.index(first)
    return source[start:source.index(last, start)]


methods = between('/* When this answers success, the send right', '/* Lock held. */\nB2LSurfaceRef *')
cases = between('case kB2LSurfaceSetNotify:\n', 'case kB2LSurfaceQueryTransactions:')
PROGRAM = r'''
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <strings.h>
#include <map>
#include <vector>
#include "b2l_surface_notify.h"
typedef int IOReturn;
typedef uint64_t io_user_reference_t;
enum { kIOReturnSuccess = 0, kIOReturnBadArgument = 1, kIOReturnNotFound = 2, kIOReturnUnsupported = 3 };
enum { kB2LSurfaceSetNotify = 17, kB2LSurfaceRemoveNotify = 18, kB2LSurfaceSetOwnership = 21,
       kB2LSurfaceAddListener = 40, kB2LSurfaceRemoveListener = 41, kB2LSurfaceSetDetachCode = 43 };
#define MACH_PORT_NULL 0
#define B2L_SURFACE_TIMESTAMPS 0x800
#define kIOUserNotifyOptionCanDrop 1

struct IOLock { int held; };
static void IOLockLock(IOLock *l) { assert(!l->held); l->held = 1; }
static void IOLockUnlock(IOLock *l) { assert(l->held); l->held = 0; }
static IOLock table, notify, *b2l_surface_lock = &table, *b2l_surface_notify_lock = &notify;

static int nodes;
template <class T> static T *node_alloc() { nodes++; return (T *)calloc(1, sizeof(T)); }
#define IOMallocType(T) node_alloc<T>()
#define IOFreeType(p, T) (nodes--, free(p))

static std::map<uint64_t, int> rights;          /* by port, ref[0] */
static void releaseAsyncReference64(uint64_t *ref) { assert(!notify.held && rights[ref[0]] == 1); rights[ref[0]]--; }
struct Sent { uint64_t port, object, id; };
static std::vector<Sent> sent_to;
static IOReturn sendAsyncResult64WithOptions(uint64_t *ref, IOReturn, io_user_reference_t *say, uint32_t n, uint32_t o)
{
	assert(n == 2 && say[0] == 0 && o == kIOUserNotifyOptionCanDrop && rights[ref[0]] == 1);
	sent_to.push_back({ ref[0], ref[2], say[1] });
	return kIOReturnSuccess;
}

static uint64_t words[0x1000 / 8 + 1];
struct State { void *getBytesNoCopy() { return words; } } the_state;
struct B2LSurface { int refs; State *state; void release() { refs--; } } one = { 1, &the_state };
static B2LSurface *b2l_surface_copy(uint32_t id) { if (id != 7) return NULL; one.refs++; return &one; }
static void b2l_surf_log_once(const char *, uint32_t) {}
static void b2l_diag_record(const char *, ...) {}
static bool wanted = true;
static bool b2l_surface_notify_wanted(void) { return wanted; }

struct IOExternalMethodArguments {
	const uint64_t *scalarInput; uint32_t scalarInputCount;
	const void *structureInput; uint32_t structureInputSize;
	unsigned asyncWakePort; uint64_t *asyncReference; uint32_t asyncReferenceCount;
};
struct B2LSurfaceRef { uint32_t id; };
class IOSurfaceRootUserClient {
public:
	IOLock lock_, *fLock = &lock_;
	B2LSurfaceRef ref_;
	struct b2l_surface_asyncs fAsyncs;
	IOSurfaceRootUserClient *fNextNotified;
	bool fIsNotified, fClosed;
	IOSurfaceRootUserClient(uint32_t holds = 0) : lock_(), ref_{ holds }, fAsyncs(), fNextNotified(), fIsNotified(), fClosed() {}
	B2LSurfaceRef *findRef(uint32_t id, unsigned int *) { assert(fLock->held); return ref_.id == id ? &ref_ : NULL; }
	IOReturn addAsync(uint32_t kind, IOExternalMethodArguments *args);
	IOReturn removeAsync(uint32_t kind, uint64_t object);
	void dropAsyncs(void);
	static void surfaceUnused(uint32_t id);
	IOReturn call(uint32_t selector, IOExternalMethodArguments *args);
	IOReturn scalars(uint32_t selector, std::vector<uint64_t> in)
	{
		IOExternalMethodArguments a = {};
		a.scalarInput = in.data(); a.scalarInputCount = (uint32_t)in.size();
		return call(selector, &a);
	}
	/* What IOKit does around an async method: on success the right stays with the driver. */
	IOReturn async(uint32_t selector, uint64_t port, uint64_t object, uint32_t count = 3)
	{
		uint64_t ref[8] = { port, 0x1000, object, 4, 5, 6, 7, 8 };
		IOExternalMethodArguments a = {};
		a.asyncWakePort = (unsigned)port; a.asyncReference = ref; a.asyncReferenceCount = count;
		IOReturn r = call(selector, &a);
		if (r == kIOReturnSuccess) rights[port]++;
		return r;
	}
	IOReturn forget(uint64_t object, uint32_t size = 24)
	{
		uint64_t in[3] = { 0, object, 0 };
		IOExternalMethodArguments a = {};
		a.structureInput = in; a.structureInputSize = size;
		return call(18, &a);
	}
};
static IOSurfaceRootUserClient *b2l_surface_notified;
''' + methods + r'''
IOReturn IOSurfaceRootUserClient::call(uint32_t selector, IOExternalMethodArguments *args)
{
	uint64_t arg0 = args->scalarInputCount ? args->scalarInput[0] : 0;
	switch (selector) {
	''' + cases + r'''
	default: return kIOReturnUnsupported;
	}
}

static int held() { int n = 0; for (auto &r : rights) n += r.second; return n; }
int main()
{
	const IOReturn OK = kIOReturnSuccess, BAD = kIOReturnBadArgument, GONE = kIOReturnNotFound;
	{       /* registering, refusing, removing */
		IOSurfaceRootUserClient c(7);
		assert(c.async(17, 0, 0xa0) == BAD && c.async(17, 11, 0) == BAD && c.async(17, 11, 0xa0, 2) == BAD);
		assert(nodes == 0 && b2l_surface_notified == NULL);
		assert(c.async(17, 11, 0xa0) == OK && c.async(17, 12, 0xa0) == BAD);
		assert(c.async(40, 13, 0xa0) == OK);            /* the same object, another kind */
		assert(nodes == 2 && held() == 2 && c.fAsyncs.count == 2);
		IOSurfaceRootUserClient::surfaceUnused(8);
		assert(sent_to.empty());                        /* not a surface it holds */
		IOSurfaceRootUserClient::surfaceUnused(7);      /* a notifier hears it, a listener does not */
		assert(sent_to.size() == 1 && sent_to[0].port == 11 && sent_to[0].object == 0xa0 && sent_to[0].id == 7);
		assert(c.forget(0xa0, 16) == BAD && c.forget(0xb0) == GONE && c.forget(0xa0) == OK && c.forget(0xa0) == GONE);
		IOSurfaceRootUserClient::surfaceUnused(7);
		assert(sent_to.size() == 1);
		assert(c.scalars(41, {}) == BAD && c.scalars(41, { 0xb0 }) == GONE && c.scalars(41, { 0xa0 }) == OK);
		assert(nodes == 0 && held() == 0);
		c.dropAsyncs();
		assert(b2l_surface_notified == NULL && c.async(17, 14, 0xa0) == BAD && nodes == 0);  /* closed */
	}
	{       /* several clients; closing the middle, first and last one */
		IOSurfaceRootUserClient a(7), b(7), c(9);
		sent_to.clear();
		assert(a.async(17, 21, 1) == OK && b.async(17, 22, 1) == OK && c.async(17, 23, 1) == OK && b.async(17, 24, 2) == OK);
		IOSurfaceRootUserClient::surfaceUnused(7);
		assert(sent_to.size() == 3);
		b.dropAsyncs(); b.dropAsyncs();
		IOSurfaceRootUserClient::surfaceUnused(7);
		assert(sent_to.size() == 4 && sent_to[3].port == 21);
		c.dropAsyncs(); a.dropAsyncs();
		assert(b2l_surface_notified == NULL && nodes == 0 && held() == 0);
	}
	{       /* no more than the limit, and all of them given back */
		IOSurfaceRootUserClient c(7);
		for (uint64_t i = 1; i <= B2L_SURFACE_ASYNC_MAX; i++) assert(c.async(40, 100 + i, i) == OK);
		assert(c.async(40, 99, 9999) == BAD && nodes == B2L_SURFACE_ASYNC_MAX);
		c.dropAsyncs();
		assert(nodes == 0 && held() == 0);
		wanted = false;
		IOSurfaceRootUserClient d(7);
		assert(d.async(17, 31, 1) == kIOReturnUnsupported && d.async(40, 31, 1) == kIOReturnUnsupported && nodes == 0);
	}
	{       /* ownership and the detach code */
		IOSurfaceRootUserClient c(7);
		assert(c.scalars(21, { 7, 1, 2, 3 }) == OK && c.scalars(21, { 8, 1, 2, 3 }) == GONE && c.scalars(21, { 7 }) == BAD);
		uint64_t *page = words + 0x800 / 8;
		page[5] = 0xff00; page[2] = 77;
		assert(c.scalars(43, { 7, 0x0ff0, 0x1230, 0 }) == OK && page[5] == 0xf230 && page[2] == 77);
		assert(c.scalars(43, { 7, 0, 0xffff, 99 }) == OK && page[5] == 0xf230 && page[2] == 99);
		assert(c.scalars(43, { 8, 1, 1, 1 }) == GONE && c.scalars(43, { 7, 1, 1 }) == BAD && one.refs == 1);
		assert(page[0] == 0 && page[1] == 0 && page[3] == 0 && page[4] == 0 && page[6] == 0);
	}
	int32_t use[2] = { 0, 0 };
	assert(b2l_surface_use_ended(use, -1) && !b2l_surface_use_ended(use, 1));
	use[1] = 1; assert(!b2l_surface_use_ended(use, -1));
	use[0] = 1; use[1] = 0; assert(!b2l_surface_use_ended(use, -1));
	assert(!table.held && !notify.held);
	puts("Surface notices: kept, sent, removed and given back; ownership and detach code PASS");
}
'''
with tempfile.TemporaryDirectory() as td:
    d = pathlib.Path(td)
    (d / 't.cpp').write_text(PROGRAM)
    subprocess.run(['clang++', '-std=c++17', '-Wall', '-Wextra', '-Werror', '-I', str(ARM),
                    '-fsanitize=address,undefined', str(d / 't.cpp'), '-o', str(d / 't')], check=True)
    subprocess.run([str(d / 't')], check=True)
