/* SPDX-License-Identifier: BSD-2-Clause
 * Wi-Fi: the PCIe link to the BCM4375, the chip's bring-up and firmware
 * start (b2l_pcie.h, b2l_brcm.h), the message rings (b2l_msgbuf.h) and the
 * station on top of them (b2l_wl.h), all in common/wifi and host-tested.
 * This file maps the register blocks, owns the DMA memory, supplies delays,
 * random numbers and the log, finds the firmware the loader staged, runs
 * the 1 ms poll in place of the chip's interrupt, and turns ADB commands
 * into calls. bsd/dev/b2l_wifi_netif.c is the network interface.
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
 *   6  as 5 plus the message rings, MAC address, regulatory blob, firmware
 *      version, country, events, interface up: ready for `wifi scan`
 * B2L_WIFI_DEFAULT_STAGE is the compile-time switch for the default.
 * `wifi N` on the ADB shell runs a stage on demand and returns its lines.
 * After stage 6: wifi scan | join SSID [PASSPHRASE] | leave | status |
 * netif | ip A.B.C.D/LEN GATEWAY [DNS] | ping A.B.C.D [COUNT] | answer 0|1 |
 * console [BYTES] | get IOVAR. b2l_wifi_cc=XX sets the country (default PL),
 * b2l_wifi_netif=1 attaches the interface as soon as stage 6 is through.
 *
 * The passphrase of `wifi join` is never logged, is wiped from the command
 * line it came in and from every buffer here once the firmware has the key.
 *
 * The firmware is not in this kernel: package-boot.py appends Broadcom's
 * files to the BOOT image, the loader stages the block below
 * topOfKernelData and names it in /chosen "b2l,wifi-firmware"
 * (b2l_wifi_fw.h). It is checked and copied once, early.
 *
 * Nothing here takes an interrupt. The chip's DMA goes to one 2 MiB region
 * below 4 GiB, mapped uncached and touched only through aligned 32-bit
 * accesses (as B2LUSB.cpp does). Touching a block whose clock is gated, or a
 * BAR over a dead link, hangs the bus; the hardware watchdog then brings
 * the phone back to recovery.
 *
 * Locking: wifi_lock serializes everything that talks to the running
 * firmware (commands, the poll thread, frames from the stack). A stage run
 * is additionally exclusive through `busy`.
 */
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <kern/thread.h>
#include <pexpert/pexpert.h>
#include <pexpert/device_tree.h>
#include <pexpert/arm64/boot.h>
#include <stdarg.h>
#include <arm64/b2l_diag.h>
#include "b2l_pcie.h"
#include "b2l_wl.h"

#ifndef B2L_WIFI_DEFAULT_STAGE
#define B2L_WIFI_DEFAULT_STAGE 2
#endif
#define B2L_WIFI_START_MS 90000

extern "C" vm_offset_t ml_io_map(vm_offset_t, vm_size_t);
extern "C" void b2l_wifi_start(void);
extern "C" vm_offset_t ml_static_ptovirt(vm_offset_t);
extern "C" void read_random(void *buffer, u_int bytes);
extern "C" size_t b2l_wifi_command(const char *line, char *out, size_t cap);
extern "C" int b2l_wifi_xmit(const uint8_t *frame, uint32_t len);
/* bsd/dev/b2l_wifi_netif.c */
extern "C" int b2l_wifi_netif_attach(const uint8_t mac[6]);
extern "C" int b2l_wifi_netif_attached(void);
extern "C" void b2l_wifi_netif_input(const uint8_t *frame, uint32_t len);
extern "C" void b2l_wifi_netif_link(int up);
extern "C" int b2l_wifi_netif_ip(uint32_t address, uint32_t mask, uint32_t gateway, int *route_error);
extern "C" void b2l_wifi_netif_counts(uint32_t *in, uint32_t *out, uint32_t *dropped);

static volatile uint8_t *blocks[B2L_PCIE_BLOCKS];
static int busy;
static bool link_up;
static struct b2l_pcie_result left_up;   /* the run that left the link up */
static struct b2l_wifi_fw firmware;      /* code == NULL: none */
static int firmware_status = B2L_WIFI_FW_ABSENT;
/* After stage 6. */
static IOLock *wifi_lock;
static struct b2l_wl *wl;
static IOBufferMemoryDescriptor *dma_md;
static uint8_t *dma_va;
static struct b2l_dma dma;
static uint8_t boot_mac[6];
static bool have_boot_mac;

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
	if (us >= 1000) {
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

static uint16_t
wifi_rd16(void *ctx __unused, enum b2l_pcie_block block, uint32_t off)
{
	return *(volatile uint16_t *)(blocks[block] + off);
}

static void
wifi_wr16(void *ctx __unused, enum b2l_pcie_block block, uint32_t off, uint16_t value)
{
	*(volatile uint16_t *)(blocks[block] + off) = value;
	__builtin_arm_dsb(15);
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
	b2l_diag_record("B2L WIFI: firmware: %u bytes, NVRAM %u bytes, regulatory blob %u bytes, checksum ok\n", firmware.code_bytes,
	    firmware.nvram_bytes, firmware.clm_bytes);
}

/* ---- the DMA region ------------------------------------------------------- */

/* The region is mapped write-combined, which this kernel makes Device
 * memory: only aligned 32-bit accesses, never memcpy or bzero. */
static void
dma_put(void *ctx __unused, uint32_t off, const void *src, uint32_t n)
{
	const uint8_t *s = (const uint8_t *)src;

	while (n) {
		uint32_t shift = off & 3, take = 4 - shift;
		volatile uint32_t *p = (volatile uint32_t *)(dma_va + (off & ~3u));
		if (take > n) {
			take = n;
		}
		uint32_t v = take == 4 ? 0 : *p;
		for (uint32_t k = 0; k < take; k++) {
			v = (v & ~(0xffu << (8 * (shift + k)))) | (uint32_t)s[k] << (8 * (shift + k));
		}
		*p = v;
		off += take;
		s += take;
		n -= take;
	}
	__builtin_arm_dsb(15);
}

static void
dma_get(void *ctx __unused, uint32_t off, void *dst, uint32_t n)
{
	uint8_t *d = (uint8_t *)dst;

	while (n) {
		uint32_t shift = off & 3, take = 4 - shift;
		uint32_t v = *(volatile uint32_t *)(dma_va + (off & ~3u));
		if (take > n) {
			take = n;
		}
		for (uint32_t k = 0; k < take; k++) {
			d[k] = (uint8_t)(v >> (8 * (shift + k)));
		}
		off += take;
		d += take;
		n -= take;
	}
}

static void
dma_zero(void *ctx __unused, uint32_t off, uint32_t n)
{
	for (; n && (off & 3); off++, n--) {
		uint8_t zero = 0;
		dma_put(NULL, off, &zero, 1);
	}
	for (; n >= 4; off += 4, n -= 4) {
		*(volatile uint32_t *)(dma_va + off) = 0;
	}
	for (; n; off++, n--) {
		uint8_t zero = 0;
		dma_put(NULL, off, &zero, 1);
	}
	__builtin_arm_dsb(15);
}

/* The lock and the state at start; the DMA region only with the first
 * stage 6. Memory below 4 GiB is what B2LUSB.cpp needs for ADB a minute
 * after boot, and nothing here may get in its way before that. */
static void
wifi_alloc(void)
{
	wifi_lock = IOLockAlloc();
	wl = (struct b2l_wl *)IOMallocZeroData(sizeof(*wl));
	if (wifi_lock == NULL || wl == NULL) {
		b2l_diag_record("B2L WIFI: no memory for the driver's state; stage 6 will not run\n");
	}
}

static bool
wifi_alloc_dma(struct wifi_run *run)
{
	if (dma.bytes != 0) {
		return true;
	}
	if (dma_md == NULL) {
		dma_md = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(kernel_task,
		    kIODirectionInOut | kIOMemoryPhysicallyContiguous | kIOMapWriteCombineCache, B2L_MB_DMA_BYTES, 0xFFFFF000ull);
	}
	if (dma_md != NULL) {
		dma_va = (uint8_t *)dma_md->getBytesNoCopy();
		dma.pa = dma_md->getPhysicalAddress();
	}
	if (dma_va != NULL && dma.pa != 0 && (dma.pa & 0xfff) == 0 && dma.pa + B2L_MB_DMA_BYTES <= 0x100000000ull) {
		dma.put = dma_put;
		dma.get = dma_get;
		dma.zero = dma_zero;
		dma.bytes = B2L_MB_DMA_BYTES;
	}
	wifi_log(run, "DMA region: %s, bus address 0x%llx\n", dma.bytes ? "2 MiB, contiguous, below 4 GiB" : "NOT AVAILABLE",
	    (unsigned long long)dma.pa);
	return dma.bytes != 0;
}

static void
wifi_find_mac(void)
{
	DTEntry chosen;
	const void *prop = NULL;
	unsigned int size = 0;

	if (SecureDTLookupEntry(NULL, "/chosen", &chosen) == kSuccess &&
	    SecureDTGetProperty(chosen, "mac-address-wifi0", &prop, &size) == kSuccess && size == 6) {
		memcpy(boot_mac, prop, 6);
		have_boot_mac = (boot_mac[0] | boot_mac[1] | boot_mac[2] | boot_mac[3] | boot_mac[4] | boot_mac[5]) != 0 && !(boot_mac[0] & 1);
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

/* ---- the running firmware ---------------------------------------------------- */

/* Lines of whatever runs under wifi_lock go to the log and, while an ADB
 * command is the one running, to its output as well. */
static struct wifi_run active;
static const struct wifi_run no_run = { NULL, 0, 0 };
static const struct b2l_pcie_io wl_io = { &active, wifi_rd, wifi_wr, wifi_delay, wifi_log, wifi_random, wifi_rd16, wifi_wr16 };

static void
wifi_os_rx(void *ctx __unused, const uint8_t *frame, uint32_t len)
{
	b2l_wifi_netif_input(frame, len);
}

static void
wifi_os_link(void *ctx __unused, bool up)
{
	b2l_wifi_netif_link(up ? 1 : 0);
}

static bool
wifi_running(void)
{
	return wl != NULL && wifi_lock != NULL && wl->mb.up;
}

/* Before any stage run of 2 and above: the rings are ours no longer. */
static void
wifi_stop_rings(void)
{
	if (wl == NULL || wifi_lock == NULL) {
		return;
	}
	IOLockLock(wifi_lock);
	if (wl->mb.up) {
		wl->mb.up = false;
		wl->up = false;
		b2l_wl_link_change(wl, false);
	}
	IOLockUnlock(wifi_lock);
}

/* Stage 6 after a successful stage 5: rings, then the station's preinit. */
static void
wifi_start_rings(struct wifi_run *run, const struct b2l_pcie_result *r)
{
	char country[4] = "PL";
	uint32_t attach = 0;
	const char *why;

	if (wl == NULL || wifi_lock == NULL || !wifi_alloc_dma(run)) {
		wifi_log(run, "result: no memory for the rings (2 MiB contiguous below 4 GiB); firmware left running, rings not started\n");
		return;
	}
	(void)PE_parse_boot_argn("b2l_wifi_cc", country, sizeof(country));
	(void)PE_parse_boot_argn("b2l_wifi_netif", &attach, sizeof(attach));
	IOLockLock(wifi_lock);
	active = run != NULL ? *run : no_run;
	memset(wl, 0, sizeof(*wl));
	b2l_wl_init(wl);
	wl->os_rx = wifi_os_rx;
	wl->os_link = wifi_os_link;
	wl->answer = true;
	why = b2l_mb_start(&wl->mb, &wl_io, &dma, r);
	if (why == NULL) {
		why = b2l_wl_up(wl, have_boot_mac ? boot_mac : NULL, firmware.clm, firmware.clm_bytes, country);
	}
	wifi_log(&active, "result: %s; MAC %02x:%02x:%02x:%02x:%02x:%02x; %u commands, %u events\n", why ? why : "ok: ready for wifi scan",
	    wl->mac[0], wl->mac[1], wl->mac[2], wl->mac[3], wl->mac[4], wl->mac[5], wl->mb.stats.ioctls, wl->mb.stats.events);
	if (why != NULL) {
		b2l_mb_console(&wl->mb, 1500);
	}
	if (run != NULL) {
		run->len = active.len;
	}
	active = no_run;
	bool ready = why == NULL;
	uint8_t mac[6];
	memcpy(mac, wl->mac, 6);
	IOLockUnlock(wifi_lock);
	if (ready && attach) {
		(void)b2l_wifi_netif_attach(mac);
	}
}

/* In place of the chip's interrupt. Runs for ever; idle unless stage 6 has
 * the rings up. */
static void
wifi_poll_thread(void *unused __unused, wait_result_t result __unused)
{
	for (;;) {
		if (!wifi_running() || wl->mb.dead != NULL) {
			IOSleep(100);
			continue;
		}
		IOSleep(1);
		IOLockLock(wifi_lock);
		b2l_mb_poll(&wl->mb);
		IOLockUnlock(wifi_lock);
	}
}

/* A frame from the network stack (the interface's starter thread). */
extern "C" int
b2l_wifi_xmit(const uint8_t *frame, uint32_t len)
{
	int error;

	if (!wifi_running()) {
		return -1;
	}
	IOLockLock(wifi_lock);
	error = b2l_wl_tx(wl, frame, len);
	IOLockUnlock(wifi_lock);
	return error;
}

static void
wifi_run_stage(unsigned stage, struct wifi_run *run)
{
	static const struct b2l_pcie_io ops = { NULL, wifi_rd, wifi_wr, wifi_delay, wifi_log, wifi_random, wifi_rd16, wifi_wr16 };
	struct b2l_pcie_io io = ops;
	struct b2l_pcie_result r;

	io.ctx = run;
	if (stage > 6) {
		stage = 6;
	}
	if (__atomic_exchange_n(&busy, 1, __ATOMIC_ACQ_REL)) {
		wifi_log(run, "a run is in progress\n");
		return;
	}
	if (!wifi_map()) {
		wifi_log(run, "register blocks did not map\n");
	} else {
		wifi_log(run, "stage %u\n", stage);
		/* A link left up by stage 3, 5 or 6 is taken down first, so every run
		 * of stage 2 and above starts from a chip without power. */
		if (stage >= 2) {
			wifi_stop_rings();
		}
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
		b2l_pcie_run(&io, stage > 5 ? 5 : stage, firmware.code ? &firmware : NULL, &r);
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
		if (stage >= 6 && r.link_left_up && r.fail == NULL) {
			wifi_start_rings(run, &r);
		}
	}
	__atomic_store_n(&busy, 0, __ATOMIC_RELEASE);
}

static void
wifi_thread(void *unused __unused, wait_result_t result __unused)
{
	uint32_t stage = B2L_WIFI_DEFAULT_STAGE;
	thread_t thread;

	wifi_find_firmware();
	wifi_find_mac();
	wifi_alloc();
	if (kernel_thread_start(&wifi_poll_thread, NULL, &thread) == KERN_SUCCESS) {
		thread_deallocate(thread);
	}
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

/* ---- ADB commands -------------------------------------------------------------- */

static const char *
skip_spaces(const char *p)
{
	while (*p == ' ') {
		p++;
	}
	return p;
}

/* "a.b.c.d" at *p into host byte order; *p moves past it. */
static bool
parse_ip(const char **p, uint32_t *out)
{
	uint32_t ip = 0;
	const char *c = *p;

	for (unsigned part = 0; part < 4; part++) {
		uint32_t v = 0, digits = 0;
		while (*c >= '0' && *c <= '9' && digits < 3) {
			v = v * 10 + (uint32_t)(*c++ - '0');
			digits++;
		}
		if (digits == 0 || v > 255 || (part < 3 && *c++ != '.')) {
			return false;
		}
		ip = ip << 8 | v;
	}
	*p = c;
	*out = ip;
	return true;
}

static bool
word(const char *p, const char *w, const char **rest)
{
	size_t n = strlen(w);

	if (strncmp(p, w, n) != 0 || (p[n] != 0 && p[n] != ' ')) {
		return false;
	}
	*rest = skip_spaces(p + n);
	return true;
}

/* `wifi join SSID [PASSPHRASE]`; SSID in double quotes if it has spaces.
 * The passphrase is everything after the one space behind the SSID. It is
 * wiped from the line and from our copy before this returns. */
static void
wifi_join(char *args)
{
	uint8_t ssid[33];
	char pass[64];
	uint32_t ssid_len = 0, pass_len = 0;
	char *p = args, *secret;

	if (*p == '"') {
		for (p++; *p && *p != '"' && ssid_len < 32; p++) {
			ssid[ssid_len++] = (uint8_t)*p;
		}
		if (*p == '"') {
			p++;
		}
	} else {
		for (; *p && *p != ' ' && ssid_len < 32; p++) {
			ssid[ssid_len++] = (uint8_t)*p;
		}
	}
	if (*p != 0 && *p != ' ') {
		ssid_len = 0;                    /* longer than an SSID can be */
	}
	secret = *p == ' ' ? p + 1 : p;
	bool too_long = strlen(secret) >= sizeof(pass);
	for (; secret[pass_len] && pass_len < sizeof(pass) - 1; pass_len++) {
		pass[pass_len] = secret[pass_len];
	}
	pass[pass_len] = 0;
	b2l_wl_wipe(secret, (uint32_t)strlen(secret));
	ssid[ssid_len] = 0;
	if (ssid_len == 0 || too_long) {
		wifi_log(&active, "wifi join SSID [PASSPHRASE]: an SSID of 1 to 32 bytes (in double quotes if it has spaces), a passphrase of 8 to 63 characters\n");
	} else {
		wifi_log(&active, "join \"%s\"%s\n", (const char *)ssid, pass_len ? " with a passphrase (not shown)" : " without a passphrase");
		const char *why = b2l_wl_join(wl, ssid, ssid_len, pass_len ? pass : NULL);
		wifi_log(&active, "result: %s\n", why ? why : "joined");
		if (why != NULL && wl->mb.dead != NULL) {
			b2l_mb_console(&wl->mb, 1500);
		}
	}
	b2l_wl_wipe(pass, sizeof(pass));
}

/* `wifi ip A.B.C.D/LEN GATEWAY [DNS]`: the address for our own end point
 * (ping, and the answers while the stack does not own it) and, through the
 * interface, for the kernel's stack. Runs without wifi_lock held around the
 * stack's part: the stack may transmit at once. */
static void
wifi_ip(const char *args, struct wifi_run *run)
{
	uint32_t ip = 0, gw = 0, dns = 0, len = 0, digits = 0;
	const char *p = args;
	uint8_t mac[6];

	bool ok = parse_ip(&p, &ip) && *p++ == '/';
	while (ok && *p >= '0' && *p <= '9' && digits < 2) {
		len = len * 10 + (uint32_t)(*p++ - '0');
		digits++;
	}
	ok = ok && digits != 0 && len >= 8 && len <= 30 && *p == ' ';
	p = skip_spaces(p);
	ok = ok && parse_ip(&p, &gw);
	p = skip_spaces(p);
	bool has_dns = ok && *p != 0 && parse_ip(&p, &dns);
	if (!ok) {
		wifi_log(run, "wifi ip A.B.C.D/LEN GATEWAY [DNS], for example: wifi ip 192.0.2.10/24 192.0.2.1 192.0.2.1\n");
		return;
	}
	uint32_t mask = 0xffffffffu << (32 - len);
	IOLockLock(wifi_lock);
	wl->ip = ip;
	wl->mask = mask;
	wl->gw = gw;
	wl->answer = true;
	memcpy(mac, wl->mac, 6);
	IOLockUnlock(wifi_lock);
	int route_error = 0, error = b2l_wifi_netif_attach(mac);
	if (error == 0) {
		error = b2l_wifi_netif_ip(ip, mask, gw, &route_error);
	}
	IOLockLock(wifi_lock);
	if (error == 0) {
		wl->answer = false;
		b2l_wifi_netif_link(wl->link && (wl->keyed || !wl->secured));
	}
	IOLockUnlock(wifi_lock);
	wifi_log(run, "ip: %u.%u.%u.%u/%u gateway %u.%u.%u.%u: %s (error %d, default route error %d)\n", ip >> 24, (ip >> 16) & 255, (ip >> 8) & 255,
	    ip & 255, len, gw >> 24, (gw >> 16) & 255, (gw >> 8) & 255, gw & 255,
	    error ? "NOT set on en0; the driver itself answers ARP and echo for it" : "set on en0; the kernel's stack owns it", error, route_error);
	if (has_dns) {
		wifi_log(run, "ip: DNS %u.%u.%u.%u noted; the kernel has no resolver to give it to (user space must be told)\n", dns >> 24,
		    (dns >> 16) & 255, (dns >> 8) & 255, dns & 255);
	}
}

static void
wifi_get(const char *name)
{
	char hex[3 * 64 + 1];
	uint32_t n = 0;

	if (*name == 0 || strlen(name) > 40) {
		wifi_log(&active, "wifi get IOVAR\n");
		return;
	}
	int error = b2l_wl_get(wl, name, 256);
	wl->io[255] = 0;
	for (unsigned i = 0; i < 64; i++) {
		n += (uint32_t)snprintf(hex + n, sizeof(hex) - n, "%02x ", wl->io[i]);
	}
	for (unsigned i = 0; i < 255; i++) {
		if (wl->io[i] != 0 && (wl->io[i] < 0x20 || wl->io[i] > 0x7e)) {
			wl->io[i] = '.';
		}
	}
	wifi_log(&active, "get %s: %d (%s)\n", name, error, b2l_wl_error(error));
	if (error == 0) {
		wifi_log(&active, "  %s\n", hex);
		wifi_log(&active, "  as text: %s\n", (const char *)wl->io);
	}
}

static const char wifi_help[] =
    "wifi [0-6]: 1 survey (default), 2 link up and power down, 3 link left up, 4 chip identity and cores,\n"
    "  5 firmware download and start, 6 as 5 plus message rings, MAC, regulatory data, country, interface up\n"
    "after wifi 6: wifi scan | join SSID [PASSPHRASE] | leave | status | netif | ip A.B.C.D/LEN GATEWAY [DNS] |\n"
    "  ping A.B.C.D [COUNT] | answer 0|1 | console [BYTES] | get IOVAR\n";

/* "wifi ..." from the ADB shell; runs on the ADB thread. The line is the
 * ADB stream's own buffer: `wifi join` wipes its passphrase there. */
extern "C" size_t
b2l_wifi_command(const char *line, char *out, size_t cap)
{
	struct wifi_run run = { out, cap, 0 };
	const char *args, *rest;

	if (cap == 0) {
		return 0;
	}
	out[0] = 0;
	args = skip_spaces(line + 4);
	if (*args == 0 || (args[0] >= '0' && args[0] <= '6' && args[1] == 0)) {
		wifi_run_stage(*args ? (unsigned)(*args - '0') : 1, &run);
		return run.len;
	}
	bool known = word(args, "scan", &rest) || word(args, "join", &rest) || word(args, "leave", &rest) || word(args, "status", &rest) ||
	    word(args, "netif", &rest) || word(args, "ip", &rest) || word(args, "ping", &rest) || word(args, "answer", &rest) ||
	    word(args, "console", &rest) || word(args, "get", &rest);
	if (!known) {
		return strlcpy(out, wifi_help, cap);
	}
	if (__atomic_load_n(&busy, __ATOMIC_ACQUIRE)) {
		if (word(args, "join", &rest)) {
			b2l_wl_wipe((char *)(uintptr_t)rest, (uint32_t)strlen(rest));
		}
		return strlcpy(out, "a stage run is in progress\n", cap);
	}
	if (word(args, "console", &rest)) {
		/* Works with the firmware started by stage 5 or 6, rings or not. */
		uint32_t bytes = 0;
		for (const char *c = rest; *c >= '0' && *c <= '9' && bytes < 100000; c++) {
			bytes = bytes * 10 + (uint32_t)(*c - '0');
		}
		if (wl == NULL || wifi_lock == NULL || !link_up || wl->mb.shared == 0) {
			return strlcpy(out, "no firmware console: wifi 6 first\n", cap);
		}
		IOLockLock(wifi_lock);
		active = run;
		b2l_mb_console(&wl->mb, bytes ? bytes : 2000);
		run.len = active.len;
		active = no_run;
		IOLockUnlock(wifi_lock);
		return run.len;
	}
	if (!wifi_running()) {
		if (word(args, "join", &rest)) {
			b2l_wl_wipe((char *)(uintptr_t)rest, (uint32_t)strlen(rest));
		}
		return strlcpy(out, "the message rings are not up: wifi 6 first\n", cap);
	}
	if (word(args, "ip", &rest)) {
		wifi_ip(rest, &run);
		return run.len;
	}
	if (word(args, "netif", &rest)) {
		uint8_t mac[6];
		uint32_t in = 0, sent = 0, dropped = 0;
		IOLockLock(wifi_lock);
		memcpy(mac, wl->mac, 6);
		bool carrier = wl->link && (wl->keyed || !wl->secured);
		IOLockUnlock(wifi_lock);
		int error = b2l_wifi_netif_attach(mac);
		if (error == 0) {
			b2l_wifi_netif_link(carrier);
		}
		b2l_wifi_netif_counts(&in, &sent, &dropped);
		wifi_log(&run, "netif: en0 %s (error %d), carrier %s; frames to the stack %u, from it %u, dropped %u\n",
		    error ? "NOT attached" : "attached", error, carrier ? "on" : "off", in, sent, dropped);
		return run.len;
	}
	IOLockLock(wifi_lock);
	active = run;
	if (word(args, "scan", &rest)) {
		const char *why = b2l_wl_scan(wl);
		wifi_log(&active, "result: %s\n", why ? why : "ok");
	} else if (word(args, "join", &rest)) {
		wifi_join((char *)(uintptr_t)rest);
	} else if (word(args, "leave", &rest)) {
		b2l_wl_leave(wl);
		wifi_log(&active, "result: left\n");
	} else if (word(args, "status", &rest)) {
		b2l_wl_status(wl);
	} else if (word(args, "answer", &rest)) {
		if (*rest == '0' || *rest == '1') {
			wl->answer = *rest == '1';
		}
		wifi_log(&active, "answer: ARP and echo requests for our address are %s\n", wl->answer ? "answered by the driver" : "left to the kernel's stack");
	} else if (word(args, "ping", &rest)) {
		uint32_t target = 0, count = 0;
		const char *p = rest;
		if (!parse_ip(&p, &target)) {
			wifi_log(&active, "wifi ping A.B.C.D [COUNT]\n");
		} else {
			p = skip_spaces(p);
			while (*p >= '0' && *p <= '9' && count < 100) {
				count = count * 10 + (uint32_t)(*p++ - '0');
			}
			unsigned got = b2l_wl_ping(wl, target, count ? (count > 10 ? 10 : count) : 3);
			wifi_log(&active, "result: %s\n", got ? "ok" : "no reply");
		}
	} else if (word(args, "get", &rest)) {
		wifi_get(rest);
	}
	run.len = active.len;
	active = no_run;
	IOLockUnlock(wifi_lock);
	return run.len;
}
