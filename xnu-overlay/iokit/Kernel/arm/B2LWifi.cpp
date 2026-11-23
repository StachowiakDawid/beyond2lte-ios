/* SPDX-License-Identifier: BSD-2-Clause
 * Wi-Fi, first two milestones: bring up the PCIe link to the BCM4375, read
 * its configuration space, then bring the chip up and start its firmware.
 * All of the hardware sequence is b2l_pcie.h and b2l_brcm.h (common/wifi,
 * host-tested); this file maps the register blocks, supplies delays, random
 * numbers and the log, finds the firmware the loader staged, and decides
 * when to run.
 *
 * b2l_wifi boot argument, read 90 s after boot (after USB and ADB are up, so
 * the log of a run that hangs the bus is already on its way out):
 *   0  nothing
 *   1  survey, no register writes
 *   2  bring-up, enumerate, power down again, pins as found (default)
 *   3  bring-up, enumerate, link left up
 *      (a later run of stage 2 or above powers the chip down first)
 *   4  as 2 plus memory window, BARs, chip identity and core table
 *   5  as 4 plus firmware and NVRAM download, ARM start, shared structure;
 *      left up with the firmware running, or powered down on any failure
 * B2L_WIFI_DEFAULT_STAGE is the compile-time switch for the default.
 * `wifi N` on the ADB shell runs a stage on demand and returns its lines.
 *
 * The firmware is not in this kernel: package-boot.py appends Broadcom's
 * files to the BOOT image, the loader stages the block below
 * topOfKernelData and names it in /chosen "b2l,wifi-firmware"
 * (b2l_wifi_fw.h). It is checked and copied once, early.
 *
 * Nothing here takes an interrupt or does DMA. Touching a block whose
 * clock is gated, or a BAR over a dead link, hangs the bus; the hardware
 * watchdog then brings the phone back to TWRP.
 */
#include <IOKit/IOLib.h>
#include <kern/thread.h>
#include <pexpert/pexpert.h>
#include <pexpert/device_tree.h>
#include <pexpert/arm64/boot.h>
#include <stdarg.h>
#include <arm64/b2l_diag.h>
#include "b2l_pcie.h"

#ifndef B2L_WIFI_DEFAULT_STAGE
#define B2L_WIFI_DEFAULT_STAGE 2
#endif
#define B2L_WIFI_START_MS 90000

extern "C" vm_offset_t ml_io_map(vm_offset_t, vm_size_t);
extern "C" void b2l_wifi_start(void);
extern "C" vm_offset_t ml_static_ptovirt(vm_offset_t);
extern "C" void read_random(void *buffer, u_int bytes);
extern "C" size_t b2l_wifi_command(const char *line, char *out, size_t cap);

static volatile uint8_t *blocks[B2L_PCIE_BLOCKS];
static int busy;
static bool link_up;
static struct b2l_pcie_result left_up;   /* the run that left the link up */
static struct b2l_wifi_fw firmware;      /* code == NULL: none */
static int firmware_status = B2L_WIFI_FW_ABSENT;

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

static uint32_t
wifi_random(void *ctx __unused)
{
	uint32_t v = 0;

	read_random(&v, sizeof(v));
	return v;
}

/* The block the loader staged: inside the loader's span, checked in full,
 * then copied, so nothing later depends on that memory. */
static void
wifi_find_firmware(void)
{
	DTEntry chosen;
	const void *prop = NULL;
	unsigned int size = 0;
	uint64_t range[2];
	boot_args *args = (boot_args *)PE_state.bootArgs;

	if (SecureDTLookupEntry(NULL, "/chosen", &chosen) != kSuccess ||
	    SecureDTGetProperty(chosen, "b2l,wifi-firmware", &prop, &size) != kSuccess || size != sizeof(range)) {
		b2l_diag_record("B2L WIFI: firmware: none handed over by the loader (image packaged without --wifi-firmware)\n");
		return;
	}
	memcpy(range, prop, sizeof(range));
	if (args == NULL || (range[0] & 4095) || range[0] < args->physBase || range[0] > args->topOfKernelData ||
	    range[1] < B2L_WIFI_FW_HEADER || range[1] > args->topOfKernelData - range[0] ||
	    range[1] > B2L_WIFI_FW_HEADER + B2L_WIFI_FW_CODE_MAX + B2L_WIFI_FW_NVRAM_MAX) {
		b2l_diag_record("B2L WIFI: firmware: range 0x%llx+0x%llx outside the loader's span; ignored\n", range[0], range[1]);
		return;
	}
	const uint8_t *staged = (const uint8_t *)ml_static_ptovirt((vm_offset_t)range[0]);
	uint8_t *copy = staged ? (uint8_t *)IOMallocData((vm_size_t)range[1]) : NULL;
	if (copy == NULL) {
		b2l_diag_record("B2L WIFI: firmware: no mapping or memory for 0x%llx bytes\n", range[1]);
		return;
	}
	memcpy(copy, staged, (size_t)range[1]);
	firmware_status = b2l_wifi_fw_parse(copy, range[1], &firmware);
	if (firmware_status != B2L_WIFI_FW_OK) {
		firmware.code = NULL;
		IOFreeData(copy, (vm_size_t)range[1]);
		b2l_diag_record("B2L WIFI: firmware: %s\n", b2l_wifi_fw_status_text(firmware_status));
		return;
	}
	b2l_diag_record("B2L WIFI: firmware: %u bytes, NVRAM %u bytes, checksum ok\n", firmware.code_bytes, firmware.nvram_bytes);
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
	static const struct b2l_pcie_io ops = { NULL, wifi_rd, wifi_wr, wifi_delay, wifi_log, wifi_random };
	struct b2l_pcie_io io = ops;
	struct b2l_pcie_result r;

	io.ctx = run;
	if (stage > 5) {
		stage = 5;
	}
	if (__atomic_exchange_n(&busy, 1, __ATOMIC_ACQ_REL)) {
		wifi_log(run, "a run is in progress\n");
		return;
	}
	if (!wifi_map()) {
		wifi_log(run, "register blocks did not map\n");
	} else {
		wifi_log(run, "stage %u\n", stage);
		/* A link left up by stage 3 or 5 is taken down first, so every run
		 * of stage 2 and above starts from a chip without power. */
		if (link_up && stage >= 2) {
			IOSleep(200);
			b2l_pcie_off(&io, &left_up, &r);
			link_up = false;
			IOSleep(100);
		}
		if (stage >= 5) {
			wifi_log(run, "firmware: %s\n", firmware.code ? "in memory, checked" : b2l_wifi_fw_status_text(firmware_status));
		}
		/* Let the line reach the log before the first register access. */
		IOSleep(200);
		b2l_pcie_run(&io, stage, firmware.code ? &firmware : NULL, &r);
		if (stage >= 2) {
			link_up = r.link_left_up;
			left_up = r;
		}
		if (stage >= 2) {
			wifi_log(run, "result: %s; link %s after %u tries, endpoint %04x:%04x, %u register writes\n",
			    r.fail ? r.fail : "ok", r.link ? "up" : "down", r.tries, r.vendor, r.device, r.writes);
		}
		if (stage >= 4) {
			wifi_log(run, "result: chip BCM%04x rev %u, %u cores, RAM 0x%x at 0x%x; %u power-up(s), shared 0x%x flags 0x%x; link %s\n",
			    r.chip, r.chip_rev, r.cores, r.ram_size, r.ram_base, r.boots, r.shared, r.shared_flags,
			    r.link_left_up ? "left up" : "powered down");
		}
	}
	__atomic_store_n(&busy, 0, __ATOMIC_RELEASE);
}

static void
wifi_thread(void *unused __unused, wait_result_t result __unused)
{
	uint32_t stage = B2L_WIFI_DEFAULT_STAGE;

	wifi_find_firmware();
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
	if (line[4] == ' ' && line[5] >= '0' && line[5] <= '5' && line[6] == 0) {
		stage = (unsigned)(line[5] - '0');
	} else if (line[4] != 0) {
		return strlcpy(out, "wifi [0-5]: 1 survey (default), 2 link up and power down, 3 link left up,\n"
		    "  4 chip identity and cores through the BARs then power down, 5 firmware download and start\n", cap);
	}
	wifi_run_stage(stage, &run);
	return run.len;
}
