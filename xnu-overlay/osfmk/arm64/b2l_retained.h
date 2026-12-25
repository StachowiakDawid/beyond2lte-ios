/* SPDX-License-Identifier: BSD-2-Clause */
#ifndef _ARM64_B2L_RETAINED_H_
#define _ARM64_B2L_RETAINED_H_
/*
 * A flight recorder in memory that survives a reset.
 *
 * A machine that freezes, or panics where it cannot be scheduled any more,
 * writes nothing to the card. This keeps the end of the log, where each CPU was
 * last interrupted and which device register was being accessed, in the middle of
 * the 2 MiB buffer in which Samsung's kernel keeps its own log. The recovery
 * system copies that buffer to /proc/last_kmsg before it writes to it, and
 * scripts/b2l-retained.py finds the record there. The buffer is outside the
 * memory XNU owns. b2l_retained=0 in the boot arguments turns it off.
 */
#include <stdint.h>
#include <stddef.h>
#define B2L_RET_PA        0xfda10000ull       /* log_kernel 0xfd910000, 2 MiB */
#define B2L_RET_BYTES     0x40000u
#define B2L_RET_MAGIC     0x31305445524c3242ull /* "B2LRET01" */
/* in 64-bit words */
#define B2L_RET_FREQ      1u
#define B2L_RET_START     2u
#define B2L_RET_TEXT_NEXT 3u
#define B2L_RET_CPU       0x20u               /* 8 CPUs, 16 words each */
#define B2L_RET_DEV       0xc0u               /* 16 devices, 4 words each */
#define B2L_RET_TEXT      0x200u
#define B2L_RET_TEXT_BYTES (B2L_RET_BYTES - B2L_RET_TEXT * 8u)
enum {
	B2L_RET_GPU, B2L_RET_ACPM, B2L_RET_DISPLAY, B2L_RET_SD, B2L_RET_PCIE, B2L_RET_USB,
	B2L_RET_TOUCH, B2L_RET_BATTERY, B2L_RET_PMU, B2L_RET_WDT, B2L_RET_DEVICES
};
#ifdef __cplusplus
extern "C" {
#endif
extern volatile uint64_t *b2l_ret;
void b2l_retained_init(void);
void b2l_retained_char(uint8_t c);
#ifdef __cplusplus
}
#endif

static inline uint64_t
b2l_ret_now(void)
{
	return __builtin_arm_rsr64("CNTVCT_EL0");
}

/* Around one access to a device. The words go out in order and need no answer,
 * so the first pair is in memory even if the access itself never ends. */
static inline void
b2l_ret_enter(unsigned device, uint64_t what)
{
	volatile uint64_t *r = b2l_ret;
	if (r != NULL) {
		r += B2L_RET_DEV + device * 4;
		r[1] = what | (__builtin_arm_rsr64("MPIDR_EL1") & 0xffff) << 48;
		r[0] = b2l_ret_now();
	}
}
static inline void
b2l_ret_leave(unsigned device)
{
	volatile uint64_t *r = b2l_ret;
	if (r != NULL) {
		r[B2L_RET_DEV + device * 4 + 2] = b2l_ret_now();
	}
}

static inline void
b2l_ret_irq_enter(unsigned cpu, uint64_t pc, uint64_t lr, uint64_t sp, uint64_t cpsr, unsigned intid, uint64_t thread)
{
	volatile uint64_t *r = b2l_ret;
	if (r != NULL && cpu < 8) {
		r += B2L_RET_CPU + cpu * 16;
		r[1] = pc;
		r[2] = lr;
		r[3] = sp;
		r[4] = cpsr << 32 | intid;
		r[5] = thread;
		r[0] = b2l_ret_now();
	}
}
static inline void
b2l_ret_irq_leave(unsigned cpu)
{
	volatile uint64_t *r = b2l_ret;
	if (r != NULL && cpu < 8) {
		r[B2L_RET_CPU + cpu * 16 + 6] = b2l_ret_now();
	}
}
static inline void
b2l_ret_idle(unsigned cpu)
{
	volatile uint64_t *r = b2l_ret;
	if (r != NULL && cpu < 8) {
		r[B2L_RET_CPU + cpu * 16 + 7] = b2l_ret_now();
	}
}
#endif
