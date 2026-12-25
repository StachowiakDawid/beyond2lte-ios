/* SPDX-License-Identifier: BSD-2-Clause */
#include <arm64/b2l_retained.h>
#include <arm64/b2l_early.h>
#include <machine/machine_routines.h>
#include <pexpert/pexpert.h>

volatile uint64_t *b2l_ret;
static uint64_t text_next;

/* Mapped as device memory: nothing stays in a cache, where a reset loses it. */
void
b2l_retained_init(void)
{
	uint32_t on = 1;

	if (b2l_ret != NULL || (PE_parse_boot_argn("b2l_retained", &on, sizeof(on)) && !on)) {
		return;
	}
	volatile uint64_t *r = (volatile uint64_t *)ml_io_map(B2L_RET_PA, B2L_RET_BYTES);
	if (r == NULL) {
		return;
	}
	r[0] = 0;
	for (unsigned i = 1; i < B2L_RET_BYTES / 8; ++i) {
		r[i] = 0;
	}
	r[B2L_RET_FREQ] = __builtin_arm_rsr64("CNTFRQ_EL0");
	r[B2L_RET_START] = b2l_ret_now();
	r[0] = B2L_RET_MAGIC;
	__builtin_arm_dsb(15);
	__atomic_store_n(&b2l_ret, r, __ATOMIC_RELEASE);
	b2l_early_trace("B2L RETAINED: %u KiB at 0x%llx\n", B2L_RET_BYTES / 1024, B2L_RET_PA);
}

void
b2l_retained_char(uint8_t c)
{
	volatile uint64_t *r = __atomic_load_n(&b2l_ret, __ATOMIC_ACQUIRE);

	if (r != NULL) {
		uint64_t at = __atomic_fetch_add(&text_next, 1, __ATOMIC_RELAXED);
		((volatile uint8_t *)(r + B2L_RET_TEXT))[at % B2L_RET_TEXT_BYTES] = c;
		r[B2L_RET_TEXT_NEXT] = at + 1;
	}
}
