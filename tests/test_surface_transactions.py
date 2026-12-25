#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause
"""IOSurfaceQueryTransactionList (call 58): an empty list for a surface that
exists, errors otherwise, and the caller's buffer untouched. The case is taken
from B2LSurface.cpp and run with small stand-ins for the kernel's types."""
import pathlib, subprocess, tempfile
ROOT = pathlib.Path(__file__).resolve().parents[1]
source = (ROOT / 'xnu-overlay/iokit/Kernel/arm/B2LSurface.cpp').read_text()
assert 'kB2LSurfaceQueryTransactions  = 58' in source, 'call 58 is not named'
case = source[source.index('case kB2LSurfaceQueryTransactions:'):source.index('case kB2LSurfaceSetBridgedKeys: {')]
PROGRAM = r'''
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <strings.h>
typedef int IOReturn;
enum { kIOReturnSuccess = 0, kIOReturnBadArgument = 1, kIOReturnNotFound = 2, kIOReturnUnsupported = 3 };
enum { kB2LSurfaceQueryTransactions = 58 };
struct B2LSurface { int refs; void release() { refs--; } } one = { 1 };
static B2LSurface *b2l_surface_copy(uint32_t id) { if (id != 7) return NULL; one.refs++; return &one; }
static void b2l_surf_log_once(const char *, uint32_t) {}
struct Args { const uint64_t *scalarInput; uint32_t scalarInputCount; uint64_t *scalarOutput; uint32_t scalarOutputCount; };
static IOReturn call(Args *args, uint32_t selector = 58) {
	uint64_t arg0 = args->scalarInputCount ? args->scalarInput[0] : 0;
	switch (selector) {
	''' + case + r'''
	default: return kIOReturnUnsupported;
	}
}
int main() {
	uint64_t entries[3] = { 5, 5, 5 }, out[4] = { 9, 9, 9, 9 };
	uint64_t in[5] = { 7, (uint64_t)(uintptr_t)entries, 1, 0, 1 };
	Args a = { in, 5, out, 3 };
	assert(call(&a) == kIOReturnSuccess && a.scalarOutputCount == 3);
	assert(!out[0] && !out[1] && !out[2] && out[3] == 9 && entries[0] == 5 && one.refs == 1);
	in[0] = 8; out[0] = 9;
	assert(call(&a) == kIOReturnNotFound && out[0] == 9);
	in[0] = 7;
	for (uint32_t n = 0; n < 5; n++) { Args b = { in, n, out, 3 }; assert(call(&b) == kIOReturnBadArgument); }
	for (uint32_t n = 0; n < 3; n++) { Args b = { in, 5, out, n }; assert(call(&b) == kIOReturnBadArgument); }
	Args b = { in, 5, NULL, 3 }; assert(call(&b) == kIOReturnBadArgument);
	assert(out[0] == 9 && one.refs == 1);
	puts("Surface transaction list: empty for a surface, errors otherwise PASS");
}
'''
with tempfile.TemporaryDirectory() as td:
    d = pathlib.Path(td)
    (d / 't.cpp').write_text(PROGRAM)
    subprocess.run(['clang++', '-std=c++17', '-Wall', '-Wextra', '-Werror', '-fsanitize=address,undefined',
                    str(d / 't.cpp'), '-o', str(d / 't')], check=True)
    subprocess.run([str(d / 't')], check=True)
