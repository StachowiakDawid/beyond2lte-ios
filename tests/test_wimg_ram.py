#!/usr/bin/env python3
"""Uncached pages of every owned RAM range must be normal memory, not device
memory. Compiles wimg_to_pte() out of the kernel tree and asks it about each
range of a real boot (boot 28). usage: test_wimg_ram.py XNU"""
import pathlib, re, subprocess, sys, tempfile
R = pathlib.Path(__file__).resolve().parents[1]
X = pathlib.Path(sys.argv[1])
s = (X / 'osfmk/arm/pmap/pmap.c').read_text()
i = s.index('MARK_AS_PMAP_TEXT static pt_entry_t\nwimg_to_pte(')
function = s[i:s.index('\n}\n', i) + 3]
macro = re.search(r'#define is_dram_addr\(addr\).*', (X / 'osfmk/mach/arm/vm_param.h').read_text()).group(0)
wimg = '\n'.join(line for name in ('osfmk/vm/memory_types.h', 'osfmk/arm/memory_types.h')
                 for line in re.findall(r'^#define[ \t]+VM_(?:WIMG|MEM)_\w+[ \t]+[^\n]*', (X / name).read_text(), re.M))
program = r'''
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include "b2l_ram_ranges.h"
#define B2L 1
#define MARK_AS_PMAP_TEXT
#define __improbable(x) (x)
#define panic(...) abort()
typedef uint64_t pt_entry_t, pmap_paddr_t;
static uint64_t gDramBase = 0x900000000ull, gDramSize = 0xfb800000ull;
static const struct b2l_ram_range owned[] = {
	{0x80004000, 0x6ffc000}, {0x87200000, 0xee00000}, {0xb4800000, 0x6300000}, {0xc0080000, 0x8f80000},
	{0xcc028000, 0x140000}, {0xcc17c000, 0x4000}, {0xcf050000, 0xfb0000}, {0xd1600000, 0xea00000},
	{0xe1900000, 0x9a08000}, {0xed210000, 0x2dec000}, {0x88ad00000, 0x75300000}, {0x900000000, 0xfb800000}};
#define OWNED (sizeof(owned) / sizeof(owned[0]))
static int b2l_managed_pa(unsigned long long pa) { return b2l_ram_contains_range(owned, OWNED, pa, 1); }
enum { CACHE_ATTRINDX_WRITEBACK, CACHE_ATTRINDX_WRITECOMB, CACHE_ATTRINDX_WRITETHRU, CACHE_ATTRINDX_DISABLE,
	CACHE_ATTRINDX_INNERWRITEBACK, CACHE_ATTRINDX_POSTED, CACHE_ATTRINDX_POSTED_REORDERED,
	CACHE_ATTRINDX_POSTED_COMBINED_REORDERED };
#define CACHE_ATTRINDX_RT CACHE_ATTRINDX_WRITECOMB
#define CACHE_ATTRINDX_DEFAULT CACHE_ATTRINDX_WRITEBACK
#define ARM_PTE_ATTRINDX(x) ((uint64_t)(x) << 2)
#define ARM_PTE_SH(x) 0
#define ARM_PTE_NX 0
#define ARM_PTE_PNX 0
static void pmap_wcrt_on_non_dram_count_increment_atomic(void) {}
@MACRO@
@WIMG@
@FUNCTION@
int main(void) {
	const uint64_t normal = ARM_PTE_ATTRINDX(CACHE_ATTRINDX_WRITECOMB), device = ARM_PTE_ATTRINDX(CACHE_ATTRINDX_POSTED_COMBINED_REORDERED);
	uint64_t low = 0, all = 0;
	for (unsigned i = 0; i < OWNED; i++) {
		uint64_t first = owned[i].base, last = first + owned[i].size - 16384;
		assert(wimg_to_pte(VM_WIMG_WCOMB, first) == normal && wimg_to_pte(VM_WIMG_WCOMB, last) == normal);
		assert(wimg_to_pte(VM_WIMG_DEFAULT, first) == ARM_PTE_ATTRINDX(CACHE_ATTRINDX_WRITEBACK));
		all += owned[i].size; low += is_dram_addr(first) ? 0 : owned[i].size;
	}
	/* What the kernel does not own keeps what it had: holes, the framebuffer's bank, registers. */
	assert(wimg_to_pte(VM_WIMG_WCOMB, 0xcc168000) == device);
	assert(wimg_to_pte(VM_WIMG_WCOMB, 0xf1000000) == device);
	assert(wimg_to_pte(VM_WIMG_IO, 0x18500000) == ARM_PTE_ATTRINDX(CACHE_ATTRINDX_DISABLE));
	assert(low > 0);
	printf("uncached RAM test passed: %llu of %llu MiB lie outside gDramBase..gDramSize\n",
	    (unsigned long long)low >> 20, (unsigned long long)all >> 20);
}
'''.replace('@MACRO@', macro).replace('@WIMG@', wimg).replace('@FUNCTION@', function)
with tempfile.TemporaryDirectory() as t:
    c = pathlib.Path(t) / 't.c'; c.write_text(program)
    subprocess.run(['cc', '-std=gnu11', '-w', '-I', str(R / 'common/memory'), '-o', t + '/t', str(c)], check=True)
    subprocess.run([t + '/t'], check=True)
