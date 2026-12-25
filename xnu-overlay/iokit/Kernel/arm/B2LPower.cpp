/* SPDX-License-Identifier: BSD-2-Clause
 * Real power-off and restart for B2L: without this XNU stops at "CPU halted"
 * with the phone still on. Panics are untouched and keep their halted screen.
 * Holding both volume buttons for 3 s syncs the disks and restarts into
 * recovery, so no key sequence has to be timed against the bootloader.
 *
 * When the loader armed the cluster-0 hardware watchdog (BOOT run control), a
 * thread feeds it every 5 s. A panic, a hard hang or a stuck orderly restart
 * stops the feeding, and the reset lands in recovery. A run limit restarts
 * into recovery on its own, so a boot can be tested without anyone present.
 */
#include <IOKit/IOLib.h>
#include <arm64/b2l_retained.h>
#include <IOKit/IOPlatformExpert.h>
#include <kern/thread.h>
#include <sys/reboot.h>
#include <arm64/b2l_diag.h>
#include "b2l_power.h"
#include "b2l_wdt.h"
#include <pexpert/pexpert.h>
#include <kern/clock.h>

extern "C" vm_offset_t ml_io_map(vm_offset_t, vm_size_t);
extern "C" int reboot_kernel(int, char *);
extern "C" void b2l_power_request_recovery(const char *why);

#define B2L_POWER_PMU          0x15860000ull
#define B2L_POWER_GPIO         0x15850000ull
#define B2L_POWER_KEY_OFFSET   0x44            /* as B2LInput: low while pressed */
#define B2L_POWER_KEY_MASK     (1u << 4)
#define B2L_POWER_LOG_DRAIN_US 6000000         /* the persistent log drains every 5 s at most */

static volatile uint8_t *b2l_power_pmu, *b2l_power_gpio, *b2l_wdt_regs;
static volatile bool b2l_power_to_recovery, b2l_wdt_starve;
static uint32_t b2l_wdt_feed_count, b2l_run_seconds, b2l_run_flags;

#define B2L_RUN_FLAG_WDT_TEST  0x1u           /* as BootMetadata.h */
#define B2L_RUN_RESTART_GRACE  120u           /* seconds an orderly restart may take */

static uint32_t
pmu_read(void *ctx __unused, uint32_t offset)
{
	b2l_ret_enter(B2L_RET_PMU, offset);
	uint32_t v = *(volatile uint32_t *)(b2l_power_pmu + offset);
	b2l_ret_leave(B2L_RET_PMU);
	return v;
}

static void
pmu_write(void *ctx __unused, uint32_t offset, uint32_t value)
{
	b2l_ret_enter(B2L_RET_PMU, offset | 1ull << 40);
	*(volatile uint32_t *)(b2l_power_pmu + offset) = value;
	__builtin_arm_dsb(15);
	b2l_ret_leave(B2L_RET_PMU);
}

static int
power_key_down(void *ctx __unused)
{
	return !(*(volatile uint32_t *)(b2l_power_gpio + B2L_POWER_KEY_OFFSET) & B2L_POWER_KEY_MASK);
}

static void
delay_ms(void *ctx __unused, uint32_t ms)
{
	IODelay(ms * 1000);
}

static const struct b2l_power_io b2l_power_ops = { NULL, pmu_read, pmu_write, power_key_down, delay_ms };

static uint32_t
wdt_read(void *ctx __unused, uint32_t offset)
{
	b2l_ret_enter(B2L_RET_WDT, offset);
	uint32_t v = *(volatile uint32_t *)(b2l_wdt_regs + offset);
	b2l_ret_leave(B2L_RET_WDT);
	return v;
}

static void
wdt_write(void *ctx __unused, uint32_t offset, uint32_t value)
{
	b2l_ret_enter(B2L_RET_WDT, offset | 1ull << 40);
	*(volatile uint32_t *)(b2l_wdt_regs + offset) = value;
	__builtin_arm_dsb(15);
	b2l_ret_leave(B2L_RET_WDT);
}

static const struct b2l_wdt_io b2l_wdt_ops = { NULL, wdt_read, wdt_write, pmu_read, pmu_write };

static uint32_t
uptime_seconds(void)
{
	uint64_t ns;

	absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
	return (uint32_t)(ns / 1000000000ull);
}

static void
wdt_thread(void *unused __unused, wait_result_t result __unused)
{
	bool limited = false;

	for (;;) {
		if (b2l_wdt_feed_count && !b2l_wdt_starve) {
			b2l_wdt_pet(&b2l_wdt_ops, b2l_wdt_feed_count);
		}
		IOSleep(2000);          /* also covers a short kernel-armed timeout */
		uint32_t now = uptime_seconds();
		if (b2l_run_seconds && !limited && now >= b2l_run_seconds) {
			limited = true;
			if (b2l_run_flags & B2L_RUN_FLAG_WDT_TEST) {
				b2l_diag_record("B2L WDT: run limit %u s, test: no longer feeding\n", b2l_run_seconds);
				b2l_wdt_starve = true;
			} else {
				b2l_diag_record("B2L WDT: run limit %u s, restarting into recovery\n", b2l_run_seconds);
				b2l_power_request_recovery("run limit reached");
			}
		}
		if (limited && !b2l_wdt_starve && now >= b2l_run_seconds + B2L_RUN_RESTART_GRACE) {
			b2l_diag_record("B2L WDT: restart still pending after %u s, no longer feeding\n", B2L_RUN_RESTART_GRACE);
			b2l_wdt_starve = true;
		}
	}
}

static void
wdt_init(void)
{
	uint32_t cal = 0;
	thread_t thread;

	PE_parse_boot_argn("b2l_wdt_count", &b2l_wdt_feed_count, sizeof(b2l_wdt_feed_count));
	PE_parse_boot_argn("b2l_wdt_cal", &cal, sizeof(cal));
	PE_parse_boot_argn("b2l_run", &b2l_run_seconds, sizeof(b2l_run_seconds));
	PE_parse_boot_argn("b2l_run_flags", &b2l_run_flags, sizeof(b2l_run_flags));
	b2l_wdt_regs = (volatile uint8_t *)ml_io_map(B2L_WDT_BASE, B2L_WDT_BYTES);
	if (b2l_wdt_feed_count > 0xffff || b2l_wdt_regs == NULL || b2l_power_pmu == NULL) {
		b2l_wdt_feed_count = 0;
	}
	bool armed = b2l_wdt_regs && b2l_wdt_armed(&b2l_wdt_ops);
	if (b2l_wdt_feed_count && armed) {
		b2l_wdt_pet(&b2l_wdt_ops, b2l_wdt_feed_count);
	}
	/* RST_STAT and INFORM3 survive the reset, so they say how the last run ended. */
	b2l_diag_record("B2L WDT: count=%u cal=%u armed=%d wtcnt=%u run=%u flags=0x%x rst_stat=0x%x inform3=0x%x\n",
	    b2l_wdt_feed_count, cal, armed, b2l_wdt_regs ? wdt_read(NULL, B2L_WDT_WTCNT) : 0,
	    b2l_run_seconds, b2l_run_flags,
	    b2l_power_pmu ? pmu_read(NULL, B2L_PMU_RST_STAT) : 0, b2l_power_pmu ? pmu_read(NULL, B2L_PMU_INFORM3) : 0);
	/*
	 * The loader tried (cal is set) but refused its measurement: on some cold
	 * boots the tick ran about 6.7x fast (1061 ticks in 200 ms, 0161-0162), and
	 * a USB hang then left the phone stranded. Measure here against the kernel
	 * clock and arm with the longest timeout that fits, at least 8 s.
	 */
	if (!armed && cal && b2l_wdt_regs != NULL && b2l_power_pmu != NULL) {
		uint64_t t0 = mach_absolute_time(), ns;
		uint32_t start = b2l_wdt_calibrate_begin(&b2l_wdt_ops);
		IODelay(B2L_WDT_CAL_US);
		uint32_t ticks = b2l_wdt_calibrate_end(&b2l_wdt_ops, start);
		absolutetime_to_nanoseconds(mach_absolute_time() - t0, &ns);
		uint64_t per_s = ns ? (uint64_t)ticks * 1000000000ull / ns : 0;
		uint64_t secs = per_s ? 0xffffull / per_s : 0;
		if (secs > 60) secs = 60;
		if (secs >= 8) {
			b2l_wdt_feed_count = (uint32_t)(per_s * secs);
			b2l_wdt_reason_recovery(&b2l_wdt_ops);
			b2l_wdt_arm(&b2l_wdt_ops, b2l_wdt_feed_count);
			armed = b2l_wdt_armed(&b2l_wdt_ops);
		}
		b2l_diag_record("B2L WDT: kernel calibration %u ticks in %llu us (%llu/s): %s, %llu s timeout\n",
		    ticks, ns / 1000, per_s, armed ? "armed" : "not armed", secs);
	}
	if (!armed) {
		b2l_wdt_feed_count = 0;
	}
	if ((b2l_wdt_feed_count || b2l_run_seconds) &&
	    kernel_thread_start(&wdt_thread, NULL, &thread) == KERN_SUCCESS) {
		thread_deallocate(thread);
	}
}

/* Mapped at start: the halt path must not depend on the VM still working. */
extern "C" void
b2l_power_init(void)
{
	b2l_power_pmu = (volatile uint8_t *)ml_io_map(B2L_POWER_PMU, B2L_PMU_BYTES);
	b2l_power_gpio = (volatile uint8_t *)ml_io_map(B2L_POWER_GPIO, 4096);
	wdt_init();
}

/* True if handled; only the two orderly requests are. */
extern "C" bool
b2l_power_halt_restart(unsigned int type)
{
	if ((type != kPEHaltCPU && type != kPERestartCPU) || b2l_power_pmu == NULL || b2l_power_gpio == NULL) {
		return false;
	}
	bool recovery = b2l_power_to_recovery;
	b2l_diag_record("B2L POWER: %s\n", type == kPEHaltCPU ? "powering off" :
	    (recovery ? "restarting into recovery" : "restarting"));
	IODelay(B2L_POWER_LOG_DRAIN_US);
	if (type == kPEHaltCPU) {
		/* Off means off: an armed watchdog would restart the phone. */
		if (b2l_wdt_regs != NULL) {
			b2l_wdt_starve = true;
			b2l_wdt_stop(&b2l_wdt_ops);
		}
		b2l_power_off(&b2l_power_ops);
		b2l_diag_record("B2L POWER: still on after PS_HOLD, restarting\n");
		IODelay(B2L_POWER_LOG_DRAIN_US);
	}
	b2l_power_restart(&b2l_power_ops, recovery);
	for (;;) {
		__builtin_arm_wfi();
	}
}

static const char *b2l_power_recovery_why;

static void
recovery_thread(void *unused __unused, wait_result_t result __unused)
{
	char message[] = "B2L recovery";

	b2l_power_to_recovery = true;
	b2l_diag_record("B2L POWER: %s, syncing for recovery\n", b2l_power_recovery_why);
	reboot_kernel(RB_AUTOBOOT, message);
	thread_terminate(current_thread());
}

/* Called from the input poll, which must not block. One request is enough. */
extern "C" void
b2l_power_request_recovery(const char *why)
{
	static volatile SInt32 requested;
	thread_t thread;

	if (OSCompareAndSwap(0, 1, (volatile UInt32 *)&requested) &&
	    (b2l_power_recovery_why = why) != NULL &&
	    kernel_thread_start(&recovery_thread, NULL, &thread) == KERN_SUCCESS) {
		thread_deallocate(thread);
	}
}
