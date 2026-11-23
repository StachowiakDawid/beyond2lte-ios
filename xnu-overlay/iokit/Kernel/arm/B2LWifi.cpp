/* SPDX-License-Identifier: BSD-2-Clause
 * Wi-Fi, first milestone: bring up the PCIe link to the BCM4375 and read
 * its configuration space. All of the hardware sequence is b2l_pcie.h
 * (common/wifi, host-tested); this file maps the register blocks, supplies
 * delays and the log, and decides when to run.
 *
 * b2l_wifi boot argument, read 90 s after boot (after USB and ADB are up, so
 * the log of a run that hangs the bus is already on its way out):
 *   0  nothing
 *   1  survey, no register writes
 *   2  bring-up, enumerate, power down again, pins as found (default)
 *   3  bring-up, enumerate, link left up
 * B2L_WIFI_DEFAULT_STAGE is the compile-time switch for the default.
 * `wifi N` on the ADB shell runs a stage on demand and returns its lines.
 *
 * Nothing here takes an interrupt or does DMA, and no firmware is loaded:
 * the chip is powered, answers configuration reads, and (stage 2) is
 * powered off again. Touching a block whose clock is gated hangs the bus;
 * the hardware watchdog then brings the phone back to TWRP.
 */
#include <IOKit/IOLib.h>
#include <kern/thread.h>
#include <pexpert/pexpert.h>
#include <stdarg.h>
#include <arm64/b2l_diag.h>
#include "b2l_pcie.h"

#ifndef B2L_WIFI_DEFAULT_STAGE
#define B2L_WIFI_DEFAULT_STAGE 2
#endif
#define B2L_WIFI_START_MS 90000

extern "C" vm_offset_t ml_io_map(vm_offset_t, vm_size_t);
extern "C" void b2l_wifi_start(void);
extern "C" size_t b2l_wifi_command(const char *line, char *out, size_t cap);

static volatile uint8_t *blocks[B2L_PCIE_BLOCKS];
static int busy;
static bool link_up;

/* A run started from the ADB shell also collects its lines here. */
struct wifi_run {
	char *out;
	size_t cap, len;
};

static uint32_t
wifi_rd(void *ctx __unused, enum b2l_pcie_block block, uint32_t off)
{
	return *(volatile uint32_t *)(blocks[block] + off);
}

static void
wifi_wr(void *ctx __unused, enum b2l_pcie_block block, uint32_t off, uint32_t value)
{
	*(volatile uint32_t *)(blocks[block] + off) = value;
	__builtin_arm_dsb(15);
}

static void
wifi_delay(void *ctx __unused, uint32_t us)
{
	if (us >= 2000) {
		IOSleep((us + 999) / 1000);
	} else {
		IODelay(us);
	}
}

static void
wifi_log(void *ctx, const char *fmt, ...)
{
	struct wifi_run *run = (struct wifi_run *)ctx;
	char line[320];
	va_list ap;

	va_start(ap, fmt);
	vsnprintf(line, sizeof(line), fmt, ap);
	va_end(ap);
	b2l_diag_record("B2L WIFI: %s", line);
	if (run != NULL && run->out != NULL && run->len + 1 < run->cap) {
		run->len += strlcpy(run->out + run->len, line, run->cap - run->len);
		if (run->len >= run->cap) {
			run->len = run->cap - 1;
		}
	}
}

static bool
wifi_map(void)
{
	for (unsigned i = 0; i < B2L_PCIE_BLOCKS; i++) {
		if (blocks[i] == NULL) {
			blocks[i] = (volatile uint8_t *)ml_io_map((vm_offset_t)b2l_pcie_map[i].base, b2l_pcie_map[i].size);
		}
		if (blocks[i] == NULL) {
			return false;
		}
	}
	return true;
}

static void
wifi_run_stage(unsigned stage, struct wifi_run *run)
{
	static const struct b2l_pcie_io ops = { NULL, wifi_rd, wifi_wr, wifi_delay, wifi_log };
	struct b2l_pcie_io io = ops;
	struct b2l_pcie_result r;

	io.ctx = run;
	if (stage > 3) {
		stage = 3;
	}
	if (__atomic_exchange_n(&busy, 1, __ATOMIC_ACQ_REL)) {
		wifi_log(run, "a run is in progress\n");
		return;
	}
	if (link_up && stage != 0) {
		wifi_log(run, "the link was left up by stage 3; restart before another run\n");
	} else if (!wifi_map()) {
		wifi_log(run, "register blocks did not map\n");
	} else {
		wifi_log(run, "stage %u\n", stage);
		/* Let the line reach the log before the first register access. */
		IOSleep(200);
		b2l_pcie_run(&io, stage, &r);
		link_up = r.link_left_up;
		if (stage >= 2) {
			wifi_log(run, "result: %s; link %s after %u tries, endpoint %04x:%04x, %u register writes\n",
			    r.fail ? r.fail : "ok", r.link ? "up" : "down", r.tries, r.vendor, r.device, r.writes);
		}
	}
	__atomic_store_n(&busy, 0, __ATOMIC_RELEASE);
}

static void
wifi_thread(void *unused __unused, wait_result_t result __unused)
{
	uint32_t stage = B2L_WIFI_DEFAULT_STAGE;

	IOSleep(B2L_WIFI_START_MS);
	PE_parse_boot_argn("b2l_wifi", &stage, sizeof(stage));
	if (stage != 0) {
		wifi_run_stage(stage, NULL);
	} else {
		b2l_diag_record("B2L WIFI: stage 0, nothing done\n");
	}
	thread_terminate(current_thread());
}

extern "C" void
b2l_wifi_start(void)
{
	thread_t thread;

	if (kernel_thread_start(&wifi_thread, NULL, &thread) == KERN_SUCCESS) {
		thread_deallocate(thread);
	}
}

/* "wifi" or "wifi N" from the ADB shell; runs on the ADB thread. */
extern "C" size_t
b2l_wifi_command(const char *line, char *out, size_t cap)
{
	struct wifi_run run = { out, cap, 0 };
	unsigned stage = 1;

	if (cap == 0) {
		return 0;
	}
	out[0] = 0;
	if (line[4] == ' ' && line[5] >= '0' && line[5] <= '3' && line[6] == 0) {
		stage = (unsigned)(line[5] - '0');
	} else if (line[4] != 0) {
		return strlcpy(out, "wifi [0-3]: 1 survey (default), 2 bring-up and power down, 3 bring-up, link left up\n", cap);
	}
	wifi_run_stage(stage, &run);
	return run.len;
}
