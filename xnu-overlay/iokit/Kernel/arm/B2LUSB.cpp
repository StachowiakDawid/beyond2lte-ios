/* SPDX-License-Identifier: BSD-2-Clause
 * USB device (gadget) mode on the Exynos 9820's DWC_usb31, carrying ADB.
 * Register recipe: docs/usb-device-notes.md (Samsung's 4.14 kernel).
 *
 * Staged by the b2l_usb boot argument, read about 60 s after boot so a test
 * plan's `bootarg b2l_usb=N` reaches it:
 *   0  nothing (default with the root on UFS)
 *   1  read-only probe: power domain, PHY isolation, clock selects, the PHY
 *      link block, and the controller ID only if the power domain is on
 *   2  bring-up: power, HS PHY, controller in device mode at high speed,
 *      enumeration as an ADB interface (0xff/0x42/0x01), ADB over bulk 1
 *      (default with the root on the SD card, rd=b2l-sd: no test plan can
 *      set a boot argument there, and ADB is the only way to the log)
 * Events are polled every millisecond by one kernel thread, which also runs
 * the ADB shell commands. Touching the controller with its power domain off
 * hangs the bus; the hardware watchdog then brings the phone back to TWRP.
 *
 * The data lines pass through the MAX77705's switch, which a warm reset
 * leaves open (b2l_muic.h). Stage 2 closes it towards the PHY before the
 * pull-up and checks it again every 5 s while no host has configured the
 * gadget. b2l_usb_muic: 0 never talks to the MAX77705, 1 only reads and
 * logs, 2 (default) also writes CTRL1 when it is not 0x09.
 * b2l_usb_slow=1 sleeps 6 s after each bring-up step (0162's hang tracing).
 */
#include <IOKit/IOLib.h>
#include <arm64/b2l_retained.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <kern/thread.h>
#include <sys/reboot.h>
#include <pexpert/pexpert.h>
#include <arm64/b2l_diag.h>
#include "b2l_adb.h"
#include "b2l_muic.h"
#include "b2l_usb_desc.h"

extern "C" vm_offset_t ml_io_map(vm_offset_t, vm_size_t);
extern "C" void b2l_usb_start(void);
extern "C" size_t b2l_plan_command(const char *line, char *out, size_t cap);
extern "C" int b2l_flash_upload(int what, const void *data, size_t n);
extern "C" void b2l_power_request_recovery(const char *why);
extern "C" int reboot_kernel(int, char *);
extern "C" int b2l_pmic_i2c_write(uint8_t addr, const uint8_t *bytes, unsigned n);
extern "C" int b2l_pmic_i2c_read(uint8_t addr, uint8_t reg, uint8_t *out, unsigned n);

#define B2L_USB_PMU        0x15860000ull
#define B2L_USB_CMU_FSYS0A 0x10A00000ull
#define B2L_USB_USBCON     0x10B00000ull
#define B2L_USB_DWC3       0x10C00000ull

#define PMU_FSYS0A_CONFIG  0x2200
#define PMU_FSYS0A_STATUS  0x2204
#define PMU_USB_HS_ISO     0x072C
#define PMU_USB_SS_ISO     0x0704
#define CMU_BUS_USER       0x100
#define CMU_USB31DRD_USER  0x120

#define CON_LINK_CTRL      0x04
#define CON_LINK_PORT      0x08
#define CON_CLKRST         0x20
#define CON_COMBO_PMA      0x48
#define CON_UTMI           0x50
#define CON_HSP            0x54
#define CON_HSP_TUNE       0x58
#define CON_HSP_TEST       0x5C

#define DWC3_GSBUSCFG0     0xC100
#define DWC3_GSBUSCFG1     0xC104
#define DWC3_GCTL          0xC110
#define DWC3_GSNPSID       0xC120
#define DWC3_VER_NUMBER    0xC1A0
#define DWC3_GUSB2PHYCFG   0xC200
#define DWC3_GEVNTADRLO    0xC400
#define DWC3_GEVNTADRHI    0xC404
#define DWC3_GEVNTSIZ      0xC408
#define DWC3_GEVNTCOUNT    0xC40C
#define DWC3_DCFG          0xC700
#define DWC3_DCTL          0xC704
#define DWC3_DEVTEN        0xC708
#define DWC3_DSTS          0xC70C
#define DWC3_DALEPENA      0xC720
#define DWC3_DEP(n)        (0xC800 + (n) * 0x10)

#define DEPCMD_DEPCFG      1u
#define DEPCMD_XFERCFG     2u
#define DEPCMD_SETSTALL    4u
#define DEPCMD_CLEARSTALL  5u
#define DEPCMD_STRTXFER    6u
#define DEPCMD_ENDXFER     8u
#define DEPCMD_STARTCFG    9u
#define DEPCMD_CMDACT      (1u << 10)

#define TRB_HWO            (1u << 0)
#define TRB_LST            (1u << 1)
#define TRB_IOC            (1u << 11)
#define TRB_ISP            (1u << 10)
#define TRB_NORMAL         (1u << 4)
#define TRB_SETUP          (2u << 4)
#define TRB_STATUS2        (3u << 4)
#define TRB_STATUS3        (4u << 4)
#define TRB_DATA           (5u << 4)

/* DMA block: physically contiguous, uncached, below 4 GB. */
#define DMA_BYTES          0x10000
#define DMA_EVENTS         0x0000          /* 4 KiB event ring */
#define DMA_TRB(i)         (0x1000 + (i) * 16)   /* 0 ep0 out, 1 ep0 in, 2 bulk out, 3 bulk in */
#define DMA_SETUP          0x1100
#define DMA_EP0            0x1200          /* 512 bytes of control data */
#define DMA_BULK_OUT       0x2000          /* 16 KiB */
#define DMA_BULK_IN        0x6000          /* 16 KiB */
#define BULK_BYTES         0x4000
#define EVENT_BYTES        4096u

#define QUEUE_SLOTS        48u

struct trb { uint32_t bpl, bph, size, ctrl; };

static volatile uint8_t *pmu, *cmu, *con, *dwc;
static IOBufferMemoryDescriptor *dma_md;
static uint8_t *dma;

/*
 * The DMA block is mapped write-combined, which this XNU makes Device
 * memory: unaligned or paired accesses there take an alignment fault
 * (an ADB packet parsed in place faulted at +0x2004). Only these two
 * helpers touch it, one aligned 32-bit access at a time; everything
 * else works on ordinary kernel memory.
 */
static void
dma_read(void *dst, uint32_t off, uint32_t len)
{
	uint8_t *d = (uint8_t *)dst;
	for (uint32_t i = 0; i < len; i += 4) {
		uint32_t w = *(volatile uint32_t *)(dma + off + i);
		for (uint32_t k = 0; k < 4 && i + k < len; k++) d[i + k] = (uint8_t)(w >> (8 * k));
	}
}

static void
dma_write(uint32_t off, const void *src, uint32_t len)
{
	const uint8_t *s = (const uint8_t *)src;
	for (uint32_t i = 0; i < len; i += 4) {
		uint32_t w = 0;
		for (uint32_t k = 0; k < 4 && i + k < len; k++) w |= (uint32_t)s[i + k] << (8 * k);
		*(volatile uint32_t *)(dma + off + i) = w;
	}
}
static uint64_t dma_pa;
static uint32_t event_pos;
static enum { EP0_SETUP, EP0_DATA_IN, EP0_WAIT_STATUS2, EP0_WAIT_STATUS3, EP0_STATUS } ep0_state;
static uint8_t pending_address;
static bool configured, in_busy, connected;
static uint32_t out_armed;
static struct b2l_adb adb;
static struct { uint32_t len; uint8_t data[B2L_ADB_MAXDATA]; } *queue;
static uint32_t queue_head, queue_tail;
static uint32_t events_seen;
static uint32_t xfer_resource[4];    /* resource index + 1 of a started transfer */
static bool high_speed = true;
static uint32_t slow_marks, muic_mode = 2, muic_checks, muic_blind_writes, muic_logs;
static uint32_t in_len;

/* Logged, then 6 s for the log to reach disk: after a hang, the last mark
 * found in the log names the step that hung. */
static void
mark(const char *step)
{
	b2l_diag_record("B2L USB: step %s\n", step);
	IOSleep(slow_marks ? 6000 : 50);
}

/* b: which block, for the record of the last access */
static inline uint64_t usb_what(volatile uint8_t *b, uint32_t o) { return (uint64_t)(b == dwc ? 0 : b == con ? 1 : b == cmu ? 2 : 3) << 32 | o; }
static inline uint32_t
rd(volatile uint8_t *b, uint32_t o)
{
	b2l_ret_enter(B2L_RET_USB, usb_what(b, o));
	uint32_t v = *(volatile uint32_t *)(b + o);
	b2l_ret_leave(B2L_RET_USB);
	return v;
}
static inline void
wr(volatile uint8_t *b, uint32_t o, uint32_t v)
{
	b2l_ret_enter(B2L_RET_USB, usb_what(b, o) | 1ull << 40);
	*(volatile uint32_t *)(b + o) = v;
	__builtin_arm_dsb(15);
	b2l_ret_leave(B2L_RET_USB);
}
static inline void setb(volatile uint8_t *b, uint32_t o, uint32_t m) { wr(b, o, rd(b, o) | m); }
static inline void clrb(volatile uint8_t *b, uint32_t o, uint32_t m) { wr(b, o, rd(b, o) & ~m); }

static bool
map_blocks(void)
{
	pmu = (volatile uint8_t *)ml_io_map(B2L_USB_PMU, 0x4000);
	cmu = (volatile uint8_t *)ml_io_map(B2L_USB_CMU_FSYS0A, 0x1000);
	con = (volatile uint8_t *)ml_io_map(B2L_USB_USBCON, 0x1000);
	dwc = (volatile uint8_t *)ml_io_map(B2L_USB_DWC3, 0x10000);
	return pmu && cmu && con && dwc;
}

static void
usb_probe(void)
{
	uint32_t pd = rd(pmu, PMU_FSYS0A_STATUS);
	b2l_diag_record("B2L USB: pmu fsys0a config=0x%x status=0x%x hs_iso=0x%x ss_iso=0x%x\n",
	    rd(pmu, PMU_FSYS0A_CONFIG), pd, rd(pmu, PMU_USB_HS_ISO), rd(pmu, PMU_USB_SS_ISO));
	if (!(pd & 1)) {
		b2l_diag_record("B2L USB: FSYS0A power domain off; not touching the CMU, PHY or controller\n");
		return;
	}
	b2l_diag_record("B2L USB: cmu bus_user=0x%x usb31drd_user=0x%x\n", rd(cmu, CMU_BUS_USER), rd(cmu, CMU_USB31DRD_USER));
	for (uint32_t off = 0; off <= 0x60; off += 0x20) {
		b2l_diag_record("B2L USB: usbcon+%02x %08x %08x %08x %08x %08x %08x %08x %08x\n", off,
		    rd(con, off), rd(con, off + 4), rd(con, off + 8), rd(con, off + 12),
		    rd(con, off + 16), rd(con, off + 20), rd(con, off + 24), rd(con, off + 28));
	}
	IOSleep(200);   /* let the lines above reach the log before the riskier read */
	b2l_diag_record("B2L USB: dwc3 gsnpsid=0x%x ver=0x%x gctl=0x%x gusb2phycfg=0x%x dcfg=0x%x dctl=0x%x dsts=0x%x\n",
	    rd(dwc, DWC3_GSNPSID), rd(dwc, DWC3_VER_NUMBER), rd(dwc, DWC3_GCTL), rd(dwc, DWC3_GUSB2PHYCFG),
	    rd(dwc, DWC3_DCFG), rd(dwc, DWC3_DCTL), rd(dwc, DWC3_DSTS));
}

static bool
wait_bit(volatile uint8_t *b, uint32_t o, uint32_t mask, uint32_t want, uint32_t us)
{
	for (uint32_t t = 0; t < us; t += 10) {
		if ((rd(b, o) & mask) == want) return true;
		IODelay(10);
	}
	return false;
}

/* Power domain and clock selects; true when the controller is safe to touch. */
static bool
usb_power(void)
{
	mark("power and clocks");
	if (!(rd(pmu, PMU_FSYS0A_STATUS) & 1)) {
		setb(pmu, PMU_FSYS0A_CONFIG, 1);
		if (!wait_bit(pmu, PMU_FSYS0A_STATUS, 1, 1, 100000)) {
			b2l_diag_record("B2L USB: FSYS0A power domain did not come up\n");
			return false;
		}
	}
	setb(cmu, CMU_BUS_USER, 1u << 4);
	setb(cmu, CMU_USB31DRD_USER, 1u << 4);
	wait_bit(cmu, CMU_BUS_USER, 1u << 7, 0, 10000);
	wait_bit(cmu, CMU_USB31DRD_USER, 1u << 7, 0, 10000);
	return true;
}

/* notes section 3.2, HS only (step E skipped, SS PHY held in low power). */
static void
usb_phy(void)
{
	mark("phy A link reset");
	setb(con, CON_CLKRST, 1u << 0);                         /* A: link reset pulse */
	IODelay(10);
	clrb(con, CON_CLKRST, 1u << 0);
	clrb(dwc, DWC3_GUSB2PHYCFG, 1u << 6);                   /* B: no PHY suspend */
	mark("phy C isolation");
	setb(pmu, PMU_USB_SS_ISO, 1);                           /* C: isolation release */
	setb(pmu, PMU_USB_HS_ISO, 1);
	mark("phy D1 q-channel");
	uint32_t v = rd(con, CON_LINK_CTRL) | (1u << 12) | (1u << 11) | (1u << 10) | (1u << 9);
	v &= ~(1u << 8);                                        /* D1: Q-channel workaround */
	IODelay(500);
	wr(con, CON_LINK_CTRL, v);
	IODelay(500);
	wr(con, CON_LINK_CTRL, v | (1u << 8));
	IODelay(500);
	mark("phy D2-D9 reset, session, power");
	setb(con, CON_CLKRST, (1u << 13) | (1u << 12) | (1u << 3) | (1u << 2));   /* D2: PHY POR high */
	clrb(con, CON_UTMI, (1u << 0) | (1u << 1) | (1u << 2) | (1u << 3));       /* D3 */
	setb(con, CON_HSP, (1u << 9) | (1u << 8));                                  /* D4 */
	IODelay(100);
	setb(con, CON_LINK_CTRL, 0xFu << 4);                                       /* D6: VBUS filter bypass */
	setb(con, CON_UTMI, (1u << 4) | (1u << 5));                                /* D7: force session valid */
	setb(con, CON_HSP, (1u << 13) | (1u << 12));
	v = rd(con, CON_HSP_TUNE) & ~((0xFu << 28) | (3u << 21) | (3u << 18) | (7u << 8) | 7u);
	wr(con, CON_HSP_TUNE, v | (0xCu << 28) | (3u << 21) | (3u << 18) | (3u << 8) | 7u);   /* D8 */
	clrb(con, CON_HSP_TEST, 1u << 24);                                         /* D9: HS PHY power */
	IODelay(10);
	setb(con, CON_CLKRST, 1u << 12);                                           /* D11: POR low */
	clrb(con, CON_CLKRST, (1u << 13) | (1u << 3) | (1u << 1));
	IODelay(75);
	mark("phy D14 port, pipe override");
	setb(con, CON_LINK_PORT, (1u << 3) | (1u << 2));                           /* D14 */
	v = rd(con, CON_LINK_CTRL) | (1u << 16) | (1u << 18);                      /* pipe override */
	wr(con, CON_LINK_CTRL, v & ~(1u << 17));
	setb(con, CON_COMBO_PMA, 1u << 4);
}

static int
depcmd(unsigned ep, uint32_t cmd, uint32_t p0, uint32_t p1, uint32_t p2)
{
	wr(dwc, DWC3_DEP(ep) + 8, p0);
	wr(dwc, DWC3_DEP(ep) + 4, p1);
	wr(dwc, DWC3_DEP(ep) + 0, p2);
	wr(dwc, DWC3_DEP(ep) + 12, cmd | DEPCMD_CMDACT);
	for (int t = 0; t < 1000; t++) {
		uint32_t r = rd(dwc, DWC3_DEP(ep) + 12);
		if (!(r & DEPCMD_CMDACT)) {
			uint32_t status = (r >> 12) & 0xf;
			if (status) b2l_diag_record("B2L USB: ep%u cmd %u status %u\n", ep, cmd & 0xff, status);
			return status ? -1 : 0;
		}
		IODelay(1);
	}
	b2l_diag_record("B2L USB: ep%u cmd %u timed out\n", ep, cmd & 0xff);
	return -1;
}

/* DEPCFG: type (0 control, 2 bulk), max packet, FIFO for IN, action (0 init, 2 modify). */
static int
ep_config(unsigned ep, uint32_t type, uint32_t mps, uint32_t fifo, uint32_t action)
{
	uint32_t p0 = (type << 1) | (mps << 3) | (fifo << 17) | (action << 30);
	uint32_t p1 = (1u << 8) | (1u << 10) | (ep << 25);      /* XferComplete, XferNotReady, number */
	return depcmd(ep, DEPCMD_DEPCFG, p0, p1, 0);
}

static void
start_trb(unsigned ep, uint32_t offset, uint32_t len, uint32_t type)
{
	volatile struct trb *t = (volatile struct trb *)(dma + DMA_TRB(ep));
	uint64_t pa = dma_pa + offset;
	t->bpl = (uint32_t)pa;
	t->bph = (uint32_t)(pa >> 32);
	t->size = len;
	t->ctrl = type | TRB_LST | TRB_IOC | TRB_HWO | (ep == 2 ? TRB_ISP : 0);
	__builtin_arm_dsb(15);
	uint64_t tpa = dma_pa + DMA_TRB(ep);
	if (depcmd(ep, DEPCMD_STRTXFER, (uint32_t)(tpa >> 32), (uint32_t)tpa, 0) == 0) {
		xfer_resource[ep] = ((rd(dwc, DWC3_DEP(ep) + 12) >> 16) & 0x7f) + 1;
	}
}

/* End a started transfer so the endpoint can be started again (ForceRM
 * clear, as the newer programming guides ask for DWC_usb31). */
static void
end_xfer(unsigned ep)
{
	if (xfer_resource[ep] == 0) return;
	depcmd(ep, DEPCMD_ENDXFER | ((xfer_resource[ep] - 1) << 16), 0, 0, 0);
	xfer_resource[ep] = 0;
	IODelay(200);
}

static void
ep0_setup(void)
{
	ep0_state = EP0_SETUP;
	start_trb(0, DMA_SETUP, 8, TRB_SETUP);
}

static void
ep0_stall(void)
{
	end_xfer(1);
	end_xfer(0);
	depcmd(0, DEPCMD_SETSTALL, 0, 0, 0);
	ep0_setup();
}

static void
bulk_arm(void)
{
	uint32_t want = adb.need_payload ? adb.header.length : 24;
	want = (want + 511) & ~511u;
	if (want == 0) want = 512;
	if (want > BULK_BYTES) want = BULK_BYTES;
	out_armed = want;
	start_trb(2, DMA_BULK_OUT, want, TRB_NORMAL);
}

/* Bulk endpoints off: on a bus reset, a disconnect and SET_CONFIGURATION 0. */
static void
bulk_unconfigure(void)
{
	end_xfer(2);
	end_xfer(3);
	clrb(dwc, DWC3_DALEPENA, (1u << 2) | (1u << 3));
	configured = false;
	in_busy = false;
	queue_head = queue_tail = 0;
	b2l_adb_reset(&adb);
}

static void
bulk_configure(void)
{
	if (configured) return;
	ep_config(2, 2, b2l_usb_bulk_mps(high_speed), 0, 0);
	ep_config(3, 2, b2l_usb_bulk_mps(high_speed), 1, 0);
	setb(dwc, DWC3_DALEPENA, (1u << 2) | (1u << 3));
	configured = true;
	in_busy = false;
	queue_head = queue_tail = 0;
	b2l_adb_reset(&adb);
	bulk_arm();
	b2l_diag_record("B2L USB: configured at %s speed; ADB interface up\n", high_speed ? "high" : "full");
}

static void
in_pump(void)
{
	if (!configured || in_busy || queue_head == queue_tail) return;
	uint32_t i = queue_head % QUEUE_SLOTS;
	dma_write(DMA_BULK_IN, queue[i].data, queue[i].len);
	queue_head++;
	in_busy = true;
	in_len = queue[i].len;
	start_trb(3, DMA_BULK_IN, in_len, TRB_NORMAL);
}

static void
enqueue(const void *data, uint32_t len)
{
	if (queue_tail - queue_head >= QUEUE_SLOTS) {
		b2l_diag_record("B2L USB: IN queue full, dropping %u bytes\n", len);
		return;
	}
	uint32_t i = queue_tail % QUEUE_SLOTS;
	memcpy(queue[i].data, data, len);
	queue[i].len = len;
	queue_tail++;
}

static int
adb_send(void *ctx __unused, const struct b2l_adb_msg *m, const void *payload)
{
	enqueue(m, sizeof(*m));
	if (payload && m->length) enqueue(payload, m->length);
	in_pump();
	return 0;
}

static size_t
adb_run(void *ctx __unused, const char *line, char *out, size_t cap)
{
	return b2l_plan_command(line, out, cap);
}

static void
adb_reboot(void *ctx __unused, enum b2l_adb_reboot how)
{
	b2l_diag_record("B2L USB: adb reboot %d\n", how);
	if (how == B2L_ADB_REBOOT_NORMAL) {
		char msg[] = "B2L adb reboot";
		reboot_kernel(RB_AUTOBOOT, msg);
	} else {
		b2l_power_request_recovery("adb reboot recovery");
	}
}

/* `adb exec-in bootimg < boot.img`: the stream's bytes go to B2LFlash.cpp. */
static int
adb_upload(void *ctx __unused, int what, const void *data, size_t n)
{
	return b2l_flash_upload(what, data, n);
}

static const struct b2l_adb_ops adb_ops = { NULL, adb_send, adb_run, adb_reboot, adb_upload };

static void
ep0_handle_setup(void)
{
	uint8_t s[8];
	static uint8_t buf[512] __attribute__((aligned(16)));
	dma_read(s, DMA_SETUP, sizeof(s));
	uint8_t type = s[0], req = s[1];
	uint16_t value = (uint16_t)(s[2] | s[3] << 8), index = (uint16_t)(s[4] | s[5] << 8);
	uint16_t length = (uint16_t)(s[6] | s[7] << 8);
	uint32_t n = 0;
	bool in = type & 0x80, ok = true;

	if ((type & 0x60) != 0) {
		ok = false;                                    /* class/vendor requests: none */
	} else if (req == 6 && in) {                       /* GET_DESCRIPTOR */
		n = b2l_usb_get_descriptor(value, high_speed, buf);
		ok = n != 0;
	} else if (req == 5 && !in) {                      /* SET_ADDRESS */
		pending_address = (uint8_t)(value & 0x7f);
		wr(dwc, DWC3_DCFG, (rd(dwc, DWC3_DCFG) & ~(0x7fu << 3)) | ((uint32_t)pending_address << 3));
	} else if (req == 9 && !in) {                      /* SET_CONFIGURATION */
		if (value == 1) bulk_configure();
		else if (value == 0) bulk_unconfigure();
		else ok = false;
	} else if (req == 8 && in) {                       /* GET_CONFIGURATION */
		buf[0] = configured ? 1 : 0; n = 1;
	} else if (req == 0 && in) {                       /* GET_STATUS */
		buf[0] = 0; buf[1] = 0; n = 2;
	} else if (req == 1 && (type & 0x1f) == 2 && value == 0) {   /* CLEAR_FEATURE(ENDPOINT_HALT) */
		/* adb on macOS clears both pipes when it opens the interface and
		 * starts again at DATA0: the endpoint's sequence has to follow. */
		int phys = b2l_usb_physical_ep(index);
		ok = phys >= 0;
		if (phys >= 2 && configured) {
			bool sending = phys == 3 && xfer_resource[3] != 0;
			end_xfer((unsigned)phys);
			depcmd((unsigned)phys, DEPCMD_CLEARSTALL, 0, 0, 0);
			if (phys == 2) bulk_arm();
			else if (sending) start_trb(3, DMA_BULK_IN, in_len, TRB_NORMAL);
		}
	} else if (req == 1 || req == 3 || req == 11) {    /* CLEAR/SET_FEATURE, SET_INTERFACE */
		ok = true;
	} else {
		ok = false;
	}
	if (events_seen < 400) {
		b2l_diag_record("B2L USB: setup %02x %02x value=%04x len=%u -> %s %u\n", type, req, value, length,
		    ok ? "ok" : "stall", n);
	}
	if (!ok || (!in && length)) {
		ep0_stall();
		return;
	}
	if (in && length) {
		if (n > length) n = length;
		if (n > sizeof(buf)) n = sizeof(buf);
		dma_write(DMA_EP0, buf, n);
		ep0_state = EP0_DATA_IN;
		start_trb(1, DMA_EP0, n, TRB_DATA);
	} else {
		ep0_state = EP0_WAIT_STATUS2;
	}
}

static void
handle_event(uint32_t e)
{
	events_seen++;
	if (e & 1) {
		if (((e >> 1) & 0x7f) != 0) return;            /* not a device event */
		uint32_t type = (e >> 8) & 0xf;
		if (events_seen < 400 || type != 3) b2l_diag_record("B2L USB: device event %u (0x%x)\n", type, e);
		if (type == 0) {                               /* disconnect */
			connected = false;
			bulk_unconfigure();
		} else if (type == 1) {                        /* USB reset */
			setb(con, CON_HSP, 1u << 12);              /* as Samsung's reset handler */
			wr(dwc, DWC3_DCFG, rd(dwc, DWC3_DCFG) & ~(0x7fu << 3));
			bulk_unconfigure();
			if (ep0_state != EP0_SETUP) ep0_stall();   /* a control transfer cut short */
		} else if (type == 2) {                        /* connect done */
			uint32_t speed = rd(dwc, DWC3_DSTS) & 7;
			connected = true;
			high_speed = b2l_usb_speed_is_high(speed);
			ep_config(0, 0, 64, 0, 2);
			ep_config(1, 0, 64, 0, 2);
			b2l_diag_record("B2L USB: connect done, speed %u (%s)\n", speed, high_speed ? "high" : "full");
		}
		return;
	}
	uint32_t ep = (e >> 1) & 0x1f, type = (e >> 6) & 0xf, status = (e >> 12) & 0xf;
	if (events_seen < 400) b2l_diag_record("B2L USB: ep%u event %u status %u\n", ep, type, status);
	if (ep <= 1) {
		if (type == 1) {                               /* XferComplete */
			xfer_resource[ep] = 0;
			if (ep == 0 && ep0_state == EP0_SETUP) {
				ep0_handle_setup();
			} else if (ep == 1 && ep0_state == EP0_DATA_IN) {
				ep0_state = EP0_WAIT_STATUS3;
			} else if (ep0_state == EP0_STATUS) {
				ep0_setup();
			}
		} else if (type == 3 && (status & 3) == 2) {   /* XferNotReady, status phase */
			if (ep0_state == EP0_WAIT_STATUS2 && ep == 1) {
				ep0_state = EP0_STATUS;
				start_trb(1, DMA_EP0, 0, TRB_STATUS2);
			} else if ((ep0_state == EP0_WAIT_STATUS3 || ep0_state == EP0_DATA_IN) && ep == 0) {
				end_xfer(1);                           /* the host went on before reading it all */
				ep0_state = EP0_STATUS;
				start_trb(0, DMA_EP0, 0, TRB_STATUS3);
			}
		}
		return;
	}
	if (ep < 4 && type == 1) xfer_resource[ep] = 0;
	if (ep == 2 && type == 1) {                        /* bulk OUT complete */
		volatile struct trb *t = (volatile struct trb *)(dma + DMA_TRB(2));
		uint32_t got = out_armed - (t->size & 0xffffff);
		static uint8_t out_copy[BULK_BYTES] __attribute__((aligned(16)));
		if (got <= BULK_BYTES) {
			dma_read(out_copy, DMA_BULK_OUT, got);
			b2l_adb_receive(&adb, out_copy, got);
		}
		if (configured) bulk_arm();
	} else if (ep == 3 && type == 1) {                 /* bulk IN complete */
		in_busy = false;
		in_pump();
	}
}

static int muic_write(void *ctx __unused, const uint8_t *bytes, unsigned n) { return b2l_pmic_i2c_write(B2L_MUIC_ADDR, bytes, n); }
static int muic_read(void *ctx __unused, uint8_t reg, uint8_t *out, unsigned n) { return b2l_pmic_i2c_read(B2L_MUIC_ADDR, reg, out, n); }
static void muic_wait(void *ctx __unused, unsigned ms) { IOSleep(ms); }
static const struct b2l_muic_io muic_io = { NULL, muic_write, muic_read, muic_wait };

/* Route the socket's D+/D- to the PHY (b2l_muic.h). Unconfirmed writes are
 * repeated a few times only; every change and the first results are logged. */
static void
usb_muic(const char *when)
{
	struct b2l_muic_result r;
	uint8_t st[B2L_MUIC_STATUS_LEN] = {};

	if (muic_mode == 0) return;
	/* Unconfirmed writes: the first six checks, then one check in twelve. */
	bool write = muic_mode >= 2 && (muic_blind_writes < 6 || muic_checks % 12 == 0);
	muic_checks++;
	b2l_muic_route_usb(&muic_io, write, &r);
	if (r.outcome == B2L_MUIC_WRITTEN_BLIND || r.outcome == B2L_MUIC_NO_BUS) muic_blind_writes++;
	if (r.outcome == B2L_MUIC_ALREADY_USB && muic_logs >= 2) return;
	if (muic_logs++ >= 40) return;
	int status = b2l_pmic_i2c_read(B2L_MUIC_ADDR, B2L_MUIC_REG_STATUS, st, sizeof(st));
	b2l_diag_record("B2L USB: MUIC %s: %s; CTRL1 before %s0x%02x after %s0x%02x (0x09 = AP USB, 0x3f = open); "
	    "status %d usbc %02x %02x bc %02x fw %02x cc %02x %02x pd %02x %02x\n",
	    when, b2l_muic_outcome_name(r.outcome), r.before_valid ? "" : "unread ", r.before,
	    r.after_valid ? "" : "unread ", r.after, status, st[0], st[1], st[2], st[3], st[4], st[5], st[6], st[7]);
}

static bool
usb_bringup(void)
{
	uint32_t id = rd(dwc, DWC3_GSNPSID);
	b2l_diag_record("B2L USB: gsnpsid=0x%x ver=0x%x\n", id, rd(dwc, DWC3_VER_NUMBER));
	if ((id & 0xffff0000u) != 0x33310000u) {
		b2l_diag_record("B2L USB: not a DWC_usb31; stopping\n");
		return false;
	}
	dma_md = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(kernel_task,
	    kIODirectionInOut | kIOMemoryPhysicallyContiguous | kIOMapWriteCombineCache, DMA_BYTES, 0xFFFFF000ull);
	queue = (decltype(queue))IOMallocZeroData(sizeof(*queue) * QUEUE_SLOTS);
	if (dma_md == NULL || queue == NULL) {
		b2l_diag_record("B2L USB: no DMA memory\n");
		return false;
	}
	dma = (uint8_t *)dma_md->getBytesNoCopy();
	dma_pa = dma_md->getPhysicalAddress();
	/* Write-combined (normal non-cacheable): coherent with the controller
	 * without cache maintenance. 0163 mapped it as Device memory with
	 * kIOMapInhibitCache, where bzero's DC ZVA faults: zero it plainly. */
	if (dma == NULL || dma_pa == 0) {
		b2l_diag_record("B2L USB: DMA block has no mapping\n");
		return false;
	}
	for (uint32_t i = 0; i < DMA_BYTES / 8; i++) ((volatile uint64_t *)dma)[i] = 0;
	b2l_diag_record("B2L USB: DMA block at 0x%llx\n", dma_pa);
	usb_phy();
	mark("MUIC");
	usb_muic("before the pull-up");
	mark("core soft reset");
	setb(dwc, DWC3_DCTL, 1u << 30);                    /* core soft reset */
	if (!wait_bit(dwc, DWC3_DCTL, 1u << 30, 0, 100000)) {
		b2l_diag_record("B2L USB: core soft reset did not complete\n");
		return false;
	}
	IOSleep(50);
	mark("core config, event buffer, endpoint 0");
	uint32_t v = rd(dwc, DWC3_GUSB2PHYCFG) & ~((1u << 30) | (1u << 6));
	wr(dwc, DWC3_GUSB2PHYCFG, v | (1u << 8));
	v = rd(dwc, DWC3_GCTL) & ~((3u << 4) | (1u << 3) | (1u << 10) | (3u << 12));
	wr(dwc, DWC3_GCTL, v | (2u << 12));                /* device mode */
	setb(dwc, DWC3_GSBUSCFG0, 1u | (1u << 3));
	wr(dwc, DWC3_GSBUSCFG1, 8u << 8);
	wr(dwc, DWC3_GEVNTADRLO, (uint32_t)(dma_pa + DMA_EVENTS));
	wr(dwc, DWC3_GEVNTADRHI, (uint32_t)((dma_pa + DMA_EVENTS) >> 32));
	wr(dwc, DWC3_GEVNTSIZ, EVENT_BYTES);
	wr(dwc, DWC3_GEVNTCOUNT, 0);
	event_pos = 0;
	wr(dwc, DWC3_DCFG, rd(dwc, DWC3_DCFG) & ~(7u | (0x7fu << 3)));   /* high speed, address 0 */
	depcmd(0, DEPCMD_STARTCFG, 0, 0, 0);
	ep_config(0, 0, 512, 0, 0);
	ep_config(1, 0, 512, 0, 0);
	for (unsigned ep = 0; ep < 4; ep++) depcmd(ep, DEPCMD_XFERCFG, 1, 0, 0);
	wr(dwc, DWC3_DALEPENA, 3);
	b2l_adb_init(&adb, &adb_ops);
	ep0_setup();
	wr(dwc, DWC3_DEVTEN, (1u << 0) | (1u << 1) | (1u << 2) | (1u << 3) | (1u << 4) | (1u << 12));
	mark("run");
	v = rd(dwc, DWC3_DCTL) & ~(1u << 19);
	wr(dwc, DWC3_DCTL, v | (1u << 31));                /* run */
	bool running = wait_bit(dwc, DWC3_DSTS, 1u << 22, 0, 100000);
	/*
	 * 0165: running, but only link-state events (on, early suspend, suspend)
	 * and the Mac saw nothing: no pull-up presented. Samsung's driver for
	 * this PHY (is_not_vbus_pad) drives the PHY's VBUS-valid input by hand
	 * around connect and reset. Give it a rising edge now the link runs.
	 */
	clrb(con, CON_HSP, 1u << 12);
	IOSleep(100);
	setb(con, CON_HSP, 1u << 12);
	b2l_diag_record("B2L USB: vbus edge; linestate %u hsp=0x%x utmi=0x%x\n",
	    (rd(con, CON_HSP_TEST) >> 20) & 3, rd(con, CON_HSP), rd(con, CON_UTMI));
	b2l_diag_record("B2L USB: run_stop set, controller %s; dsts=0x%x dcfg=0x%x gctl=0x%x dma=0x%llx\n",
	    running ? "running" : "STILL HALTED", rd(dwc, DWC3_DSTS), rd(dwc, DWC3_DCFG), rd(dwc, DWC3_GCTL), dma_pa);
	return running;
}

/*
 * Boot 46: two adb commands at once, and the link stood still with both sides
 * waiting; no error logged, opening the interface again brought it back. The
 * controller clears HWO in the TRB of a transfer it has finished, so a
 * completion whose event was missed shows there. Called for each millisecond
 * without events, with their number.
 */
static void
bulk_check(uint32_t quiet)
{
	static uint32_t missed, told;

	if (!configured || quiet < 50) {
		return;
	}
	for (unsigned ep = 2; ep < 4; ep++) {
		volatile struct trb *t = (volatile struct trb *)(dma + DMA_TRB(ep));
		bool wanted = ep == 2 || in_busy;
		if (!wanted || (xfer_resource[ep] != 0 && (t->ctrl & TRB_HWO))) {
			continue;
		}
		if (++missed <= 40) {
			b2l_diag_record("B2L USB: ep%u stood still: %s (%u so far)\n", ep,
			    xfer_resource[ep] ? "finished without an event" : "transfer never started", missed);
		}
		if (xfer_resource[ep] != 0) {
			handle_event((ep << 1) | (1u << 6));       /* XferComplete */
		} else if (ep == 2) {
			bulk_arm();
		} else {
			start_trb(3, DMA_BULK_IN, in_len, TRB_NORMAL);
		}
		return;
	}
	if (quiet == 5000 && in_busy && told++ < 20) {
		b2l_diag_record("B2L USB: the host has not read %u bytes for 5 s; %u more queued, dsts=0x%x\n", in_len,
		    queue_tail - queue_head, rd(dwc, DWC3_DSTS));
	}
}

static void
usb_loop(void)
{
	uint32_t idle = 0, quiet = 0, ticks = 0;
	for (;;) {
		/* A suspended or disconnected bus with nothing happening is what
		 * an open switch looks like (and an unplugged cable, with VBUS
		 * forced valid): check it. Never while a host is talking, since
		 * the check sleeps and enumeration has deadlines. */
		if (++ticks >= 5000 && quiet >= 1000) {
			uint32_t link = (rd(dwc, DWC3_DSTS) >> 18) & 0xf;
			if (link == 3 || link == 4 || link == 5) {
				ticks = 0;
				usb_muic("while idle");
			}
		}
		uint32_t count = rd(dwc, DWC3_GEVNTCOUNT) & 0xfffc;
		if (count) {
			__builtin_arm_dsb(15);                     /* the count before the events it counts */
			for (uint32_t i = 0; i < count; i += 4) {
				uint32_t e = *(volatile uint32_t *)(dma + DMA_EVENTS + event_pos);
				event_pos = (event_pos + 4) % EVENT_BYTES;
				handle_event(e);
			}
			wr(dwc, DWC3_GEVNTCOUNT, count);
			idle = quiet = 0;
		} else {
			bulk_check(++quiet);
			if (++idle == 60000 || (idle == 2000 && events_seen < 8)) {
				b2l_diag_record("B2L USB: idle 60 s; events %u connected %d configured %d dsts=0x%x linestate %u hsp=0x%x\n",
				    events_seen, connected, configured, rd(dwc, DWC3_DSTS), (rd(con, CON_HSP_TEST) >> 20) & 3, rd(con, CON_HSP));
				idle = 0;
			}
		}
		IOSleep(1);
	}
}

static void
usb_thread(void *unused __unused, wait_result_t result __unused)
{
	IOSleep(60000);
	uint32_t stage = 0;
	char root[32] = "";
	if (PE_parse_boot_argn("rd", root, sizeof(root)) && !strcmp(root, "b2l-sd")) stage = 2;
	PE_parse_boot_argn("b2l_usb", &stage, sizeof(stage));
	PE_parse_boot_argn("b2l_usb_muic", &muic_mode, sizeof(muic_mode));
	PE_parse_boot_argn("b2l_usb_slow", &slow_marks, sizeof(slow_marks));
	b2l_diag_record("B2L USB: stage %u muic %u root %s\n", stage, muic_mode, root);
	if (stage >= 1 && map_blocks()) {
		usb_probe();
		if (stage >= 2 && usb_power() && usb_bringup()) {
			usb_loop();
		}
	}
	thread_terminate(current_thread());
}

extern "C" void
b2l_usb_start(void)
{
	thread_t thread;

	if (kernel_thread_start(&usb_thread, NULL, &thread) == KERN_SUCCESS) {
		thread_deallocate(thread);
	}
}
