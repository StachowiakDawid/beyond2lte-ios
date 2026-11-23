/* SPDX-License-Identifier: BSD-2-Clause
 * Exynos 9820 "GEN2" PCIe root complex (the one wired to the BCM4375 Wi-Fi
 * chip): power the endpoint, train the link, read the endpoint's
 * configuration space (first Wi-Fi milestone), then bring the chip up
 * and start its firmware (second milestone, b2l_brcm.h). See
 * docs/wifi-notes.md.
 *
 * The register order follows what the mainline-style Linux driver of this
 * phone's postmarketOS port does at probe (itself derived from Samsung's
 * 4.14 kernel); the PHY and sequencer values are Samsung's calibration
 * data for 26 MHz reference, one lane, channel 0. Nothing here is specific
 * to an operating system: all hardware access goes through b2l_pcie_io, so
 * tests/test_pcie.py runs this file against a model of the hardware.
 *
 * Stages:
 *   1  survey: reads clock gates, pin state, PMU isolation and (only when
 *      its bus clock is already running) the controller's link state.
 *      Writes nothing.
 *   2  bring-up, enumerate, then power the link and the chip off again and
 *      put the three pins back as found.
 *   3  bring-up and enumerate, link left up.
 *   4  as 2, and before powering down: memory window, BAR addresses, chip
 *      identity and core table through BAR0. No core is reset.
 *   5  as 4, then firmware and NVRAM into the chip's RAM through BAR2, ARM
 *      released, shared structure read. Left up on success; on any failure
 *      powered down. A firmware that does not come up within 5 s gets one
 *      more try from a full power cycle.
 * Every wait is bounded; stages 2 to 4 take about half a second, stage 5
 * a few seconds, at most about 15 when the firmware never comes up.
 */
#ifndef B2L_PCIE_H
#define B2L_PCIE_H
#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include "b2l_wifi_fw.h"   /* struct b2l_wifi_fw: what stage 5 loads */

enum b2l_pcie_block {
	B2L_PCIE_CMU_TOP, B2L_PCIE_CMU_FSYS1, B2L_PCIE_CMU_PERIC0,
	B2L_PCIE_SYSREG, B2L_PCIE_GPIO_FSYS1, B2L_PCIE_GPIO_PERIC0, B2L_PCIE_GPIO_ALIVE,
	B2L_PCIE_PMU, B2L_PCIE_ELBI, B2L_PCIE_DBI, B2L_PCIE_PMA, B2L_PCIE_PCS, B2L_PCIE_IA,
	B2L_PCIE_CFG, B2L_PCIE_BAR0, B2L_PCIE_BAR2, B2L_PCIE_BLOCKS
};

/* Physical address and the length this file touches, in enum order. */
static const struct { uint64_t base; uint32_t size; } b2l_pcie_map[B2L_PCIE_BLOCKS] = {
	{ 0x1A240000ull, 0x3000 },   /* CMU_TOP */
	{ 0x13C00000ull, 0x3000 },   /* CMU_FSYS1 */
	{ 0x10400000ull, 0x3000 },   /* CMU_PERIC0 */
	{ 0x13C10000ull, 0x2000 },   /* SYSREG */
	{ 0x13C40000ull, 0x1000 },   /* GPIO_FSYS1 */
	{ 0x10430000ull, 0x1000 },   /* GPIO_PERIC0 */
	{ 0x15850000ull, 0x1000 },   /* GPIO_ALIVE */
	{ 0x15860000ull, 0x1000 },   /* PMU */
	{ 0x13ED0000ull, 0x1000 },   /* ELBI */
	{ 0x13F00000ull, 0x1000 },   /* DBI */
	{ 0x13EF0000ull, 0x1000 },   /* PMA */
	{ 0x13EE0000ull, 0x1000 },   /* PCS */
	{ 0x13EC0000ull, 0x1000 },   /* IA */
	{ 0x14FFE000ull, 0x2000 },   /* CFG */
	{ 0x14800000ull, 0x10000 },  /* BAR0: the chip's registers, where b2l_brcm.h puts it */
	{ 0x14000000ull, 0x800000 }, /* BAR2: the chip's memory */
};

struct b2l_pcie_io {
	void *ctx;
	uint32_t (*rd)(void *ctx, enum b2l_pcie_block block, uint32_t off);
	void (*wr)(void *ctx, enum b2l_pcie_block block, uint32_t off, uint32_t value);
	void (*delay_us)(void *ctx, uint32_t us);
	void (*log)(void *ctx, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
	uint32_t (*random32)(void *ctx);
	/* 16-bit accesses, used on BAR2 only: ring indices the firmware updates
	 * next to each other must not be written as halves of a 32-bit word. */
	uint16_t (*rd16)(void *ctx, enum b2l_pcie_block block, uint32_t off);
	void (*wr16)(void *ctx, enum b2l_pcie_block block, uint32_t off, uint16_t value);
};

struct b2l_brcm_core {
	uint16_t id;
	uint8_t rev;
	uint32_t base, wrap;
};
#define B2L_BRCM_MAX_CORES 24u

struct b2l_pcie_result {
	const char *fail;            /* NULL, or why the run stopped */
	bool link;                   /* the link trained */
	bool link_left_up;           /* stage 3 only */
	uint8_t tries, ltssm;        /* training attempts, last link state */
	uint32_t rc_id;              /* root port vendor/device */
	uint8_t speed, width;        /* negotiated, from the root port */
	uint16_t vendor, device;     /* endpoint */
	uint32_t class_rev;
	uint32_t subsystem;
	uint32_t bar[6];
	uint64_t bar_size[6];        /* at the index of a BAR's low half */
	uint32_t writes;             /* register writes done by the run */
	/* stage 4 and 5 */
	uint32_t chip, chip_rev;     /* from ChipCommon */
	uint8_t cores;               /* in the core table */
	uint32_t ram_base, ram_size;
	uint8_t boots;               /* stage 5: power-up attempts made */
	uint32_t shared, shared_flags; /* the firmware's shared structure */
	uint32_t pcie2_base;         /* backplane address of the chip's PCIe core */
	uint8_t pcie2_rev;
	/* With the link left up: the pins as found, for b2l_pcie_off(). */
	uint32_t gpf2[4], gpg0[4];
};

/* Clock gates: bit 21 runs the clock while the CMU is in manual mode. */
#define B2L_PCIE_GATE_ON          (1u << 21)
#define TOP_MUX_FSYS1_PCIE        0x1070
#define TOP_GATE_FSYS1_PCIE       0x2078
#define FSYS1_PCIE_USER_MUX       0x0140
#define FSYS1_GATE_REFCLK         0x2000
#define FSYS1_GATE_GPIO           0x201C
#define FSYS1_GATE_DBI            0x2030
#define FSYS1_GATE_PHY_APB        0x2034
#define FSYS1_GATE_MSTR           0x2038
#define FSYS1_GATE_CTRL_APB       0x203C
#define FSYS1_GATE_PCS_APB        0x2040
#define FSYS1_GATE_SLV            0x2044
#define FSYS1_GATE_IA             0x2048
#define FSYS1_GATE_SYSREG         0x2084
#define PERIC0_GATE_GPIO          0x2018

/* Pins. A bank is CON, DAT, PUD, DRV at +0, +4, +8, +12; 4 bits per pin
 * except DAT. */
#define GPF2                      0x020        /* FSYS1: 0 CLKREQ#, 2 PERST# */
#define GPG0                      0x080        /* PERIC0: 5 WLAN_REG_ON */
#define GPA0                      0x000        /* ALIVE: 7 WLAN_HOST_WAKE */
#define GPA3                      0x060        /* ALIVE: 2 PCIe WAKE# */
#define PIN_CLKREQ                0
#define PIN_PERST                 2
#define PIN_REG_ON                5
#define PIN_INPUT                 0u
#define PIN_OUTPUT                1u
#define PIN_FUNC2                 2u
#define PIN_PULL_NONE             0u
#define PIN_PULL_UP               3u

#define PMU_PCIE_PHY_CONTROL      0x071C       /* bit 0: PHY isolation released */
#define SYSREG_PHY_CON0           0x1044
#define SYSREG_PHY_CON3           0x1050

/* ELBI: Samsung's wrapper around the DesignWare core. */
#define ELBI_IRQ_PULSE            0x000
#define ELBI_IRQ_LEVEL            0x004
#define ELBI_IRQ_SPECIAL          0x008
#define ELBI_IRQ_EN_PULSE         0x00C
#define ELBI_IRQ_EN_LEVEL         0x010
#define ELBI_IRQ_EN_SPECIAL       0x014
#define ELBI_SW_WAKE              0x018
#define ELBI_LTSSM_ENABLE         0x02C
#define ELBI_IRQ_TOE_EN_PULSE2    0x034
#define ELBI_IRQ_TOE_EN_LEVEL     0x038
#define ELBI_LINK_STATE           0x074        /* bits 4:0: LTSSM */
#define ELBI_PM_DSTATE            0x088
#define ELBI_EXIT_L1_MODE         0x0F4
#define ELBI_LINKDOWN_RST_SEL     0x1B8
#define ELBI_SOFT_CORE_RESET      0x1D0
#define ELBI_PHY_GLOBAL_RESET     0x288
#define ELBI_PHY_COMMON_RESET     0x28C
#define ELBI_PHY_MAC_RESET        0x290
#define ELBI_QCH_SEL              0x2C8
#define LTSSM_L0                  0x11

#define PCS_L1SS_TIMEOUT          0x00C
#define PCS_CDR_CTRL              0x0D0
#define PCS_RX_ELECIDLE           0x0EC        /* bit 3: ignore electrical idle */
#define PCS_TX_LATENCY            0x0F8
#define PCS_REFCLK_OUT0           0x100
#define PCS_REFCLK_OUT1           0x104
#define PMA(n)                    ((n) * 4u)   /* byte registers, 32-bit stride */
#define PMA_CMN_PWR               PMA(0x20)
#define PMA_TRSV                  0x30
#define PMA_TRSV_PWR              PMA(0x57)

/* DesignWare core, through the DBI. */
#define DBI_ID                    0x000
#define DBI_COMMAND               0x004
#define DBI_CLASS_REV             0x008
#define DBI_BUSES                 0x018
#define DBI_MEMORY_RANGE          0x020
#define DBI_CAP_PTR               0x034
#define DBI_PORT_LINK             0x710
#define DBI_LINK_WIDTH_SPEED      0x80C
#define DBI_MISC_CONTROL_1        0x8BC        /* bit 0: read-only fields writable */
#define DBI_ATU_VIEWPORT          0x900
#define DBI_ATU_CR1               0x904
#define DBI_ATU_CR2               0x908
#define DBI_ATU_BASE_LO           0x90C
#define DBI_ATU_BASE_HI           0x910
#define DBI_ATU_LIMIT             0x914
#define DBI_ATU_TARGET_LO         0x918
#define DBI_ATU_TARGET_HI         0x91C
#define DBI_AUX_CLK_FREQ          0xB40
#define DBI_L1_SUBSTATES          0xB44
#define ATU_TYPE_MEM              0u
#define ATU_TYPE_CFG0             4u
#define ATU_ENABLE                (1u << 31)
#define PCI_CAP_EXPRESS           0x10

#define B2L_PCIE_REG_ON_OFF_US    100000u      /* a clean power cycle of the chip */
#define B2L_PCIE_REG_ON_US        200000u      /* Samsung's delay before training */
#define B2L_PCIE_PERST_US         20000u
#define B2L_PCIE_TRAIN_US         20000u
#define B2L_PCIE_TRIES            3u
#define B2L_PCIE_SETTLE_US        100000u      /* link up to first configuration read */

static const uint8_t b2l_pcie_pma_cmn[48] = {
	0x01, 0xe1, 0x05, 0x00, 0x88, 0x88, 0x88, 0x0c, 0x61, 0x45, 0x65, 0x24,
	0x33, 0x18, 0xe3, 0xfc, 0xd8, 0x05, 0xe6, 0x80, 0x00, 0x00, 0x00, 0x00,
	0x60, 0x11, 0x00, 0xa0, 0x05, 0x04, 0x18, 0x88, 0xc0, 0xff, 0x9b, 0x52,
	0x22, 0x30, 0x4f, 0xdc, 0x40, 0x00, 0x00, 0x00, 0x00, 0xff, 0x00, 0x80,
};
static const uint8_t b2l_pcie_pma_trsv[80] = {
	0x31, 0x40, 0x37, 0x99, 0x85, 0x00, 0xc0, 0xff, 0xff, 0x3f, 0x8c, 0xc8,
	0x02, 0x01, 0x88, 0x80, 0x06, 0x90, 0x6c, 0x66, 0x09, 0x61, 0x42, 0x44,
	0xc6, 0x50, 0x0a, 0x33, 0x58, 0xe7, 0x20, 0x22, 0x80, 0x38, 0x05, 0x85,
	0x00, 0x00, 0x00, 0x7e, 0x00, 0x00, 0x55, 0x15, 0xac, 0xaa, 0x3e, 0x00,
	0x00, 0x00, 0x20, 0x3f, 0x00, 0x03, 0x01, 0x00, 0xff, 0xff, 0xff, 0xff,
	0xff, 0xff, 0xff, 0xff, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x40,
	0x05, 0x85, 0xff, 0x00, 0x00, 0x00, 0x00, 0x00,
};
/* The sequencer that resets the receiver's clock recovery after an L1.2
 * exit: its program, from +0x100 in steps of 4. The four block addresses
 * and the enables around it are written by b2l_pcie_sequencer(). */
static const uint32_t b2l_pcie_ia_program[24] = {
	0x50000004, 0x0000ffff, 0x20930014, 0x0000000a, 0x40030044, 0x00000001,
	0x50000004, 0x00000020, 0x209101ec, 0x00000020, 0x400200d0, 0x000000c0,
	0x400200d0, 0x00000080, 0x400200d0, 0x00000000, 0x100101ec, 0x00000020,
	0x70000004, 0x00000010, 0x40030010, 0x0001000b, 0x80000000, 0x00000000,
};

struct b2l_pcie {
	const struct b2l_pcie_io *io;
	struct b2l_pcie_result *r;
	bool link;                   /* DBI reachable without the idle override */
	uint32_t gpf2[4], gpg0[4];   /* CON, DAT, PUD, DRV as found */
	bool pins_saved;
	/* b2l_brcm.h */
	uint32_t window;             /* backplane page BAR0 shows; 0: not known */
	bool window_failed, bars_assigned;
	unsigned ncores;
	struct b2l_brcm_core cores[B2L_BRCM_MAX_CORES];
};

static inline uint32_t
b2l_pcie_rd(struct b2l_pcie *s, enum b2l_pcie_block b, uint32_t off)
{
	return s->io->rd(s->io->ctx, b, off);
}

static inline void
b2l_pcie_wr(struct b2l_pcie *s, enum b2l_pcie_block b, uint32_t off, uint32_t v)
{
	s->r->writes++;
	s->io->wr(s->io->ctx, b, off, v);
}

static inline void
b2l_pcie_rmw(struct b2l_pcie *s, enum b2l_pcie_block b, uint32_t off, uint32_t clear, uint32_t set)
{
	b2l_pcie_wr(s, b, off, (b2l_pcie_rd(s, b, off) & ~clear) | set);
}

#define b2l_pcie_log(s, ...) ((s)->io->log((s)->io->ctx, __VA_ARGS__))
#define b2l_pcie_wait(s, us) ((s)->io->delay_us((s)->io->ctx, (us)))

static inline const char *
b2l_pcie_ltssm_name(uint32_t state)
{
	static const char *const names[] = {
		"detect.quiet", "detect.active", "polling.active", "polling.compliance",
		"polling.config", "pre-detect.quiet", "detect.wait", "config.linkwidth.start",
		"config.linkwidth.accept", "config.lanenum.wait", "config.lanenum.accept",
		"config.complete", "config.idle", "recovery.lock", "recovery.speed",
		"recovery.rcvrcfg", "recovery.idle", "L0", "L0s", "L123.send-idle",
		"L1.idle", "L2.idle",
	};
	return state < sizeof(names) / sizeof(names[0]) ? names[state] : "other";
}

/* Samsung's driver, and Linux after it, take recovery through L2 idle as
 * "up": a link that has reached L0 once passes through these only. */
static inline bool
b2l_pcie_ltssm_up(uint32_t state)
{
	return state >= 0x0d && state <= 0x15;
}

static inline uint32_t
b2l_pcie_ltssm(struct b2l_pcie *s)
{
	return b2l_pcie_rd(s, B2L_PCIE_ELBI, ELBI_LINK_STATE) & 0x1f;
}

/* ---- pins ------------------------------------------------------------- */

static inline void
b2l_pcie_pin(struct b2l_pcie *s, enum b2l_pcie_block b, uint32_t bank, unsigned pin,
    uint32_t func, uint32_t pull, uint32_t drive)
{
	b2l_pcie_rmw(s, b, bank + 8, 0xfu << (pin * 4), pull << (pin * 4));
	b2l_pcie_rmw(s, b, bank + 12, 0xfu << (pin * 4), drive << (pin * 4));
	b2l_pcie_rmw(s, b, bank + 0, 0xfu << (pin * 4), func << (pin * 4));
}

static inline void
b2l_pcie_pin_set(struct b2l_pcie *s, enum b2l_pcie_block b, uint32_t bank, unsigned pin, bool high)
{
	b2l_pcie_rmw(s, b, bank + 4, 1u << pin, high ? 1u << pin : 0);
}

/* Put back one pin's fields; other pins of the bank are not ours. */
static inline void
b2l_pcie_pin_restore(struct b2l_pcie *s, enum b2l_pcie_block b, uint32_t bank, unsigned pin,
    const uint32_t *found)
{
	uint32_t field = 0xfu << (pin * 4);

	b2l_pcie_rmw(s, b, bank + 4, 1u << pin, found[1] & (1u << pin));
	b2l_pcie_rmw(s, b, bank + 0, field, found[0] & field);
	b2l_pcie_rmw(s, b, bank + 8, field, found[2] & field);
	b2l_pcie_rmw(s, b, bank + 12, field, found[3] & field);
}

/* ---- stage 1: survey ---------------------------------------------------- */

static inline bool
b2l_pcie_gate_on(struct b2l_pcie *s, enum b2l_pcie_block b, uint32_t off)
{
	return (b2l_pcie_rd(s, b, off) & B2L_PCIE_GATE_ON) != 0;
}

static const uint16_t b2l_pcie_fsys1_gates[] = {
	FSYS1_GATE_GPIO, FSYS1_GATE_SYSREG, FSYS1_GATE_REFCLK, FSYS1_GATE_DBI, FSYS1_GATE_PHY_APB,
	FSYS1_GATE_MSTR, FSYS1_GATE_CTRL_APB, FSYS1_GATE_PCS_APB, FSYS1_GATE_SLV, FSYS1_GATE_IA,
};
#define B2L_PCIE_FSYS1_GATES (sizeof(b2l_pcie_fsys1_gates) / sizeof(b2l_pcie_fsys1_gates[0]))

static inline void
b2l_pcie_survey(struct b2l_pcie *s, const char *when)
{
	uint32_t gates = 0;

	for (unsigned i = 0; i < B2L_PCIE_FSYS1_GATES; i++) {
		if (b2l_pcie_gate_on(s, B2L_PCIE_CMU_FSYS1, b2l_pcie_fsys1_gates[i])) {
			gates |= 1u << i;
		}
	}
	b2l_pcie_log(s, "%s: clocks top mux=0x%x gate=0x%x; fsys1 user mux=0x%x gates on=0x%x of 0x%x; peric0 gpio gate=0x%x\n",
	    when, b2l_pcie_rd(s, B2L_PCIE_CMU_TOP, TOP_MUX_FSYS1_PCIE),
	    b2l_pcie_rd(s, B2L_PCIE_CMU_TOP, TOP_GATE_FSYS1_PCIE),
	    b2l_pcie_rd(s, B2L_PCIE_CMU_FSYS1, FSYS1_PCIE_USER_MUX), gates,
	    (1u << B2L_PCIE_FSYS1_GATES) - 1,
	    b2l_pcie_rd(s, B2L_PCIE_CMU_PERIC0, PERIC0_GATE_GPIO));
	b2l_pcie_log(s, "%s: pmu phy control=0x%x; host wake=%u wake#=%u\n", when,
	    b2l_pcie_rd(s, B2L_PCIE_PMU, PMU_PCIE_PHY_CONTROL),
	    (b2l_pcie_rd(s, B2L_PCIE_GPIO_ALIVE, GPA0 + 4) >> 7) & 1,
	    (b2l_pcie_rd(s, B2L_PCIE_GPIO_ALIVE, GPA3 + 4) >> 2) & 1);
	/* A block whose bus clock is stopped does not answer: the read hangs. */
	if (gates & 1u) {
		b2l_pcie_log(s, "%s: gpf2 con=0x%x dat=0x%x pud=0x%x drv=0x%x (0 clkreq#, 2 perst#)\n", when,
		    b2l_pcie_rd(s, B2L_PCIE_GPIO_FSYS1, GPF2), b2l_pcie_rd(s, B2L_PCIE_GPIO_FSYS1, GPF2 + 4),
		    b2l_pcie_rd(s, B2L_PCIE_GPIO_FSYS1, GPF2 + 8), b2l_pcie_rd(s, B2L_PCIE_GPIO_FSYS1, GPF2 + 12));
	}
	if (b2l_pcie_gate_on(s, B2L_PCIE_CMU_PERIC0, PERIC0_GATE_GPIO)) {
		b2l_pcie_log(s, "%s: gpg0 con=0x%x dat=0x%x pud=0x%x drv=0x%x (5 wlan_reg_on)\n", when,
		    b2l_pcie_rd(s, B2L_PCIE_GPIO_PERIC0, GPG0), b2l_pcie_rd(s, B2L_PCIE_GPIO_PERIC0, GPG0 + 4),
		    b2l_pcie_rd(s, B2L_PCIE_GPIO_PERIC0, GPG0 + 8), b2l_pcie_rd(s, B2L_PCIE_GPIO_PERIC0, GPG0 + 12));
	}
	/* The controller is only known to answer with its PHY out of isolation
	 * (Linux releases that before the first access). */
	if ((gates & (1u << 6)) && (b2l_pcie_rd(s, B2L_PCIE_PMU, PMU_PCIE_PHY_CONTROL) & 1)) {
		uint32_t state = b2l_pcie_ltssm(s);
		b2l_pcie_log(s, "%s: elbi ltssm=0x%x (%s) enable=0x%x dstate=0x%x core reset=0x%x\n", when, state,
		    b2l_pcie_ltssm_name(state), b2l_pcie_rd(s, B2L_PCIE_ELBI, ELBI_LTSSM_ENABLE),
		    b2l_pcie_rd(s, B2L_PCIE_ELBI, ELBI_PM_DSTATE), b2l_pcie_rd(s, B2L_PCIE_ELBI, ELBI_SOFT_CORE_RESET));
	} else {
		b2l_pcie_log(s, "%s: controller clock gated or PHY isolated; controller not read\n", when);
	}
}

/* ---- bring-up ----------------------------------------------------------- */

static inline bool
b2l_pcie_gate_enable(struct b2l_pcie *s, enum b2l_pcie_block b, uint32_t off)
{
	if (!b2l_pcie_gate_on(s, b, off)) {
		b2l_pcie_rmw(s, b, off, 0, B2L_PCIE_GATE_ON);
		b2l_pcie_wait(s, 10);
	}
	return b2l_pcie_gate_on(s, b, off);
}

static inline bool
b2l_pcie_clocks(struct b2l_pcie *s)
{
	bool ok = b2l_pcie_gate_enable(s, B2L_PCIE_CMU_TOP, TOP_GATE_FSYS1_PCIE);

	for (unsigned i = 0; i < B2L_PCIE_FSYS1_GATES; i++) {
		ok = b2l_pcie_gate_enable(s, B2L_PCIE_CMU_FSYS1, b2l_pcie_fsys1_gates[i]) && ok;
	}
	ok = b2l_pcie_gate_enable(s, B2L_PCIE_CMU_PERIC0, PERIC0_GATE_GPIO) && ok;
	b2l_pcie_wait(s, 100);
	return ok;
}

/* PERST# asserted, CLKREQ# to the controller, then a clean power cycle of
 * the chip through WLAN_REG_ON. */
static inline void
b2l_pcie_pins_and_power(struct b2l_pcie *s)
{
	for (unsigned i = 0; i < 4; i++) {
		s->gpf2[i] = b2l_pcie_rd(s, B2L_PCIE_GPIO_FSYS1, GPF2 + i * 4);
		s->gpg0[i] = b2l_pcie_rd(s, B2L_PCIE_GPIO_PERIC0, GPG0 + i * 4);
	}
	s->pins_saved = true;
	b2l_pcie_pin_set(s, B2L_PCIE_GPIO_FSYS1, GPF2, PIN_PERST, false);
	b2l_pcie_pin(s, B2L_PCIE_GPIO_FSYS1, GPF2, PIN_PERST, PIN_OUTPUT, PIN_PULL_NONE, 3);
	b2l_pcie_pin(s, B2L_PCIE_GPIO_FSYS1, GPF2, PIN_CLKREQ, PIN_FUNC2, PIN_PULL_UP, 3);
	b2l_pcie_pin_set(s, B2L_PCIE_GPIO_PERIC0, GPG0, PIN_REG_ON, false);
	b2l_pcie_pin(s, B2L_PCIE_GPIO_PERIC0, GPG0, PIN_REG_ON, PIN_OUTPUT, PIN_PULL_NONE, 3);
	b2l_pcie_wait(s, B2L_PCIE_REG_ON_OFF_US);
	b2l_pcie_pin_set(s, B2L_PCIE_GPIO_PERIC0, GPG0, PIN_REG_ON, true);
	b2l_pcie_wait(s, B2L_PCIE_REG_ON_US);
}

static inline void
b2l_pcie_ignore_idle(struct b2l_pcie *s, bool ignore)
{
	b2l_pcie_rmw(s, B2L_PCIE_PCS, PCS_RX_ELECIDLE, 1u << 3, ignore ? 1u << 3 : 0);
}

/* The DBI does not answer while the receiver reports electrical idle, that
 * is, until the link is up: mask the check around each access. */
static inline uint32_t
b2l_pcie_dbi_rd(struct b2l_pcie *s, uint32_t off)
{
	if (s->link) {
		return b2l_pcie_rd(s, B2L_PCIE_DBI, off);
	}
	b2l_pcie_ignore_idle(s, true);
	uint32_t v = b2l_pcie_rd(s, B2L_PCIE_DBI, off);
	b2l_pcie_ignore_idle(s, false);
	return v;
}

static inline void
b2l_pcie_dbi_wr(struct b2l_pcie *s, uint32_t off, uint32_t v)
{
	if (s->link) {
		b2l_pcie_wr(s, B2L_PCIE_DBI, off, v);
		return;
	}
	b2l_pcie_ignore_idle(s, true);
	b2l_pcie_wr(s, B2L_PCIE_DBI, off, v);
	b2l_pcie_ignore_idle(s, false);
}

static inline void
b2l_pcie_pulse(struct b2l_pcie *s, uint32_t reg, uint32_t settle_us)
{
	b2l_pcie_wr(s, B2L_PCIE_ELBI, reg, 1);
	b2l_pcie_wait(s, 10);
	b2l_pcie_wr(s, B2L_PCIE_ELBI, reg, 0);
	b2l_pcie_wait(s, 10);
	b2l_pcie_wr(s, B2L_PCIE_ELBI, reg, 1);
	b2l_pcie_wait(s, settle_us);
}

static inline void
b2l_pcie_phy(struct b2l_pcie *s)
{
	/* High-speed PCS, PHY mode of channel 0, lane 0 on. */
	b2l_pcie_rmw(s, B2L_PCIE_SYSREG, SYSREG_PHY_CON0, 0, 1u << 1);
	b2l_pcie_rmw(s, B2L_PCIE_SYSREG, SYSREG_PHY_CON3, 0x7fu << 1, 0x3u << 2);
	b2l_pcie_rmw(s, B2L_PCIE_SYSREG, SYSREG_PHY_CON3, 0, 1u << 12);
	b2l_pcie_pulse(s, ELBI_PHY_GLOBAL_RESET, 10);
	for (unsigned i = 0; i < sizeof(b2l_pcie_pma_cmn); i++) {
		b2l_pcie_wr(s, B2L_PCIE_PMA, PMA(i), b2l_pcie_pma_cmn[i]);
	}
	for (unsigned i = 0; i < sizeof(b2l_pcie_pma_trsv); i++) {
		b2l_pcie_wr(s, B2L_PCIE_PMA, PMA(PMA_TRSV + i), b2l_pcie_pma_trsv[i]);
	}
	b2l_pcie_wr(s, B2L_PCIE_PCS, PCS_TX_LATENCY, 0x70);
	b2l_pcie_wr(s, B2L_PCIE_PCS, PCS_REFCLK_OUT0, 0x87);
	b2l_pcie_wr(s, B2L_PCIE_PCS, PCS_REFCLK_OUT1, 0x50);
	b2l_pcie_rmw(s, B2L_PCIE_PCS, PCS_L1SS_TIMEOUT, 1u << 1, 1u << 4);
	b2l_pcie_pulse(s, ELBI_PHY_MAC_RESET, 10);
	b2l_pcie_pulse(s, ELBI_PHY_COMMON_RESET, 100);
	/* Reset the clock recovery: field 7:6 to 3, then 2, then 0. */
	b2l_pcie_rmw(s, B2L_PCIE_PCS, PCS_CDR_CTRL, 0, 3u << 6);
	b2l_pcie_wait(s, 20);
	b2l_pcie_rmw(s, B2L_PCIE_PCS, PCS_CDR_CTRL, 3u << 6, 2u << 6);
	b2l_pcie_rmw(s, B2L_PCIE_PCS, PCS_CDR_CTRL, 3u << 6, 0);
}

static inline void
b2l_pcie_sequencer(struct b2l_pcie *s)
{
	b2l_pcie_wr(s, B2L_PCIE_ELBI, ELBI_IRQ_TOE_EN_PULSE2, 0x10);
	b2l_pcie_wr(s, B2L_PCIE_IA, 0x30, (uint32_t)b2l_pcie_map[B2L_PCIE_ELBI].base);
	b2l_pcie_wr(s, B2L_PCIE_IA, 0x34, (uint32_t)b2l_pcie_map[B2L_PCIE_PMA].base);
	b2l_pcie_wr(s, B2L_PCIE_IA, 0x38, (uint32_t)b2l_pcie_map[B2L_PCIE_PCS].base);
	b2l_pcie_wr(s, B2L_PCIE_IA, 0x3c, (uint32_t)b2l_pcie_map[B2L_PCIE_IA].base);
	b2l_pcie_wr(s, B2L_PCIE_IA, 0x10, 0xb);
	b2l_pcie_wr(s, B2L_PCIE_IA, 0x40, 0x2ffff);
	for (unsigned i = 0; i < 24; i++) {
		b2l_pcie_wr(s, B2L_PCIE_IA, 0x100 + i * 4, b2l_pcie_ia_program[i]);
	}
	b2l_pcie_wr(s, B2L_PCIE_IA, 0x0, 1);
}

/* PHY out of isolation and power-down, core reset, PERST# released, PHY
 * programmed: everything up to, not including, the start of training. */
static inline void
b2l_pcie_hw_init(struct b2l_pcie *s)
{
	s->link = false;
	b2l_pcie_rmw(s, B2L_PCIE_PMU, PMU_PCIE_PHY_CONTROL, 0, 1);
	b2l_pcie_rmw(s, B2L_PCIE_PCS, PCS_REFCLK_OUT0, 1u << 6, 0);
	b2l_pcie_rmw(s, B2L_PCIE_PCS, PCS_REFCLK_OUT1, 1u << 7, 0);
	b2l_pcie_wr(s, B2L_PCIE_PMA, PMA_CMN_PWR, 0xc0);
	b2l_pcie_wr(s, B2L_PCIE_PMA, PMA_TRSV_PWR, 0x7e);
	/* Nothing in this kernel takes the controller's interrupt: all off. */
	b2l_pcie_wr(s, B2L_PCIE_ELBI, ELBI_IRQ_EN_PULSE, 0);
	b2l_pcie_wr(s, B2L_PCIE_ELBI, ELBI_IRQ_TOE_EN_PULSE2, 0);
	b2l_pcie_wr(s, B2L_PCIE_ELBI, ELBI_IRQ_TOE_EN_LEVEL, 0);
	b2l_pcie_wr(s, B2L_PCIE_ELBI, ELBI_IRQ_EN_LEVEL, 0);
	b2l_pcie_wr(s, B2L_PCIE_ELBI, ELBI_IRQ_EN_SPECIAL, 0);
	b2l_pcie_ignore_idle(s, true);
	b2l_pcie_wr(s, B2L_PCIE_ELBI, ELBI_SOFT_CORE_RESET, 0);
	b2l_pcie_wait(s, 20);
	b2l_pcie_wr(s, B2L_PCIE_ELBI, ELBI_SOFT_CORE_RESET, 1);
	b2l_pcie_pin_set(s, B2L_PCIE_GPIO_FSYS1, GPF2, PIN_PERST, true);
	b2l_pcie_wait(s, B2L_PCIE_PERST_US);
	b2l_pcie_rmw(s, B2L_PCIE_ELBI, ELBI_EXIT_L1_MODE, 0, (1u << 0) | (1u << 4));
	b2l_pcie_wr(s, B2L_PCIE_ELBI, ELBI_LINKDOWN_RST_SEL, 1u << 1);
	b2l_pcie_rmw(s, B2L_PCIE_ELBI, ELBI_QCH_SEL, 0xfff, 0);   /* no automatic clock gating */
	b2l_pcie_phy(s);
	b2l_pcie_sequencer(s);
	b2l_pcie_rmw(s, B2L_PCIE_ELBI, ELBI_SW_WAKE, 1u << 1, 0);
	b2l_pcie_ignore_idle(s, false);
}

static inline uint32_t
b2l_pcie_find_cap(uint32_t (*read)(struct b2l_pcie *, uint32_t), struct b2l_pcie *s, uint32_t id)
{
	uint32_t at = read(s, DBI_CAP_PTR) & 0xfc;

	for (unsigned guard = 0; at >= 0x40 && guard < 48; guard++) {
		uint32_t head = read(s, at);
		if ((head & 0xff) == id) {
			return at;
		}
		at = (head >> 8) & 0xfc;
	}
	return 0;
}

/* Root port: one lane, 2.5 GT/s (Samsung runs this link at Gen1), buses
 * 0 -> 1, and the values Samsung gives the port logic. */
static inline void
b2l_pcie_root_port(struct b2l_pcie *s)
{
	s->r->rc_id = b2l_pcie_dbi_rd(s, DBI_ID);
	b2l_pcie_dbi_wr(s, DBI_MISC_CONTROL_1, b2l_pcie_dbi_rd(s, DBI_MISC_CONTROL_1) | 1u);
	b2l_pcie_dbi_wr(s, DBI_PORT_LINK, (b2l_pcie_dbi_rd(s, DBI_PORT_LINK) & ~(0x3fu << 16)) | (0x1u << 16));
	b2l_pcie_dbi_wr(s, DBI_LINK_WIDTH_SPEED,
	    (b2l_pcie_dbi_rd(s, DBI_LINK_WIDTH_SPEED) & ~(0x1fu << 8)) | (0x1u << 8));
	uint32_t cap = b2l_pcie_find_cap(b2l_pcie_dbi_rd, s, PCI_CAP_EXPRESS);
	if (cap) {
		/* Link capabilities: 2.5 GT/s, no L0s, L1 exit latency 7. */
		uint32_t v = b2l_pcie_dbi_rd(s, cap + 0x0c);
		v = (v & ~(0xfu | (1u << 10) | (7u << 15))) | 1u | (7u << 15);
		b2l_pcie_dbi_wr(s, cap + 0x0c, v);
		/* Link control 2: target speed 2.5 GT/s. The upper half is status. */
		v = b2l_pcie_dbi_rd(s, cap + 0x30);
		b2l_pcie_dbi_wr(s, cap + 0x30, (v & 0xfff0u) | 1u);
	}
	b2l_pcie_dbi_wr(s, DBI_BUSES, (b2l_pcie_dbi_rd(s, DBI_BUSES) & 0xff000000u) | 0x00ff0100u);
	b2l_pcie_dbi_wr(s, DBI_CLASS_REV, (b2l_pcie_dbi_rd(s, DBI_CLASS_REV) & 0xffffu) | 0x06040000u);
	/* Memory space and bus master on; the status half is write-1-to-clear. */
	b2l_pcie_dbi_wr(s, DBI_COMMAND, (b2l_pcie_dbi_rd(s, DBI_COMMAND) & 0xffffu) | 0x6u);
	b2l_pcie_dbi_wr(s, DBI_LINK_WIDTH_SPEED, b2l_pcie_dbi_rd(s, DBI_LINK_WIDTH_SPEED) | (1u << 17));
	b2l_pcie_dbi_wr(s, DBI_AUX_CLK_FREQ, 0x1a);          /* 26 MHz */
	b2l_pcie_dbi_wr(s, DBI_L1_SUBSTATES, 0xea);
	b2l_pcie_dbi_wr(s, DBI_MISC_CONTROL_1, b2l_pcie_dbi_rd(s, DBI_MISC_CONTROL_1) & ~1u);
	b2l_pcie_log(s, "root port id=0x%08x express cap at 0x%x\n", s->r->rc_id, cap);
}

/* Start training and watch the link state for 20 ms. The distinct states
 * passed through are logged: where training stops says what is missing. */
static inline bool
b2l_pcie_train(struct b2l_pcie *s)
{
	uint8_t seen[12];
	unsigned n = 0;
	uint32_t state = 0;
	bool up = false;

	b2l_pcie_wr(s, B2L_PCIE_ELBI, ELBI_LTSSM_ENABLE, 1);
	for (uint32_t t = 0; t < B2L_PCIE_TRAIN_US && !up; t += 10) {
		state = b2l_pcie_ltssm(s);
		if (n < sizeof(seen) && (n == 0 || seen[n - 1] != state)) {
			seen[n++] = (uint8_t)state;
		}
		up = b2l_pcie_ltssm_up(state);
		if (!up) {
			b2l_pcie_wait(s, 10);
		}
	}
	s->r->ltssm = (uint8_t)state;
	char path[sizeof(seen) * 3 + 1];
	unsigned at = 0;
	for (unsigned i = 0; i < n; i++) {
		static const char hex[] = "0123456789abcdef";
		path[at++] = hex[seen[i] >> 4];
		path[at++] = hex[seen[i] & 15];
		path[at++] = i + 1 < n ? '>' : 0;
	}
	path[at ? at - 1 : 0] = 0;
	b2l_pcie_log(s, "training try %u: %s, ltssm 0x%x (%s), path %s\n", s->r->tries, up ? "link up" : "NO LINK",
	    state, b2l_pcie_ltssm_name(state), path);
	return up;
}

/* Outbound window 0: the 8 KiB at b2l_pcie_map[B2L_PCIE_CFG] reach the
 * configuration space of bus 1, device 0. */
static inline bool
b2l_pcie_config_window(struct b2l_pcie *s)
{
	b2l_pcie_dbi_wr(s, DBI_ATU_VIEWPORT, 0);
	if (b2l_pcie_dbi_rd(s, DBI_ATU_VIEWPORT) != 0) {
		return false;        /* a core without the viewport registers */
	}
	uint64_t base = b2l_pcie_map[B2L_PCIE_CFG].base;
	b2l_pcie_dbi_wr(s, DBI_ATU_BASE_LO, (uint32_t)base);
	b2l_pcie_dbi_wr(s, DBI_ATU_BASE_HI, (uint32_t)(base >> 32));
	b2l_pcie_dbi_wr(s, DBI_ATU_LIMIT, (uint32_t)(base + b2l_pcie_map[B2L_PCIE_CFG].size - 1));
	b2l_pcie_dbi_wr(s, DBI_ATU_TARGET_LO, 1u << 24);
	b2l_pcie_dbi_wr(s, DBI_ATU_TARGET_HI, 0);
	b2l_pcie_dbi_wr(s, DBI_ATU_CR1, ATU_TYPE_CFG0);
	b2l_pcie_dbi_wr(s, DBI_ATU_CR2, ATU_ENABLE);
	for (unsigned i = 0; i < 5; i++) {
		if (b2l_pcie_dbi_rd(s, DBI_ATU_CR2) & ATU_ENABLE) {
			return true;
		}
		b2l_pcie_wait(s, 9000);
	}
	return false;
}

static inline uint32_t
b2l_pcie_cfg_rd(struct b2l_pcie *s, uint32_t off)
{
	return b2l_pcie_rd(s, B2L_PCIE_CFG, off);
}

/* Identity, BARs with their sizes, capabilities. The only writes to the
 * endpoint are the all-ones of BAR sizing, each put back at once; memory
 * decoding is off after reset and is left off. */
static inline bool
b2l_pcie_enumerate(struct b2l_pcie *s)
{
	struct b2l_pcie_result *r = s->r;
	uint32_t id = 0xffffffffu;

	/* 0x0001 as the vendor is "not ready yet, retry". */
	for (unsigned i = 0; i < 20; i++) {
		id = b2l_pcie_cfg_rd(s, 0x00);
		if (id != 0xffffffffu && (id & 0xffff) != 0x0001 && id != 0) {
			break;
		}
		b2l_pcie_wait(s, 10000);
	}
	r->vendor = (uint16_t)id;
	r->device = (uint16_t)(id >> 16);
	if (id == 0xffffffffu || id == 0 || r->vendor == 0x0001) {
		b2l_pcie_log(s, "endpoint does not answer: id=0x%08x\n", id);
		return false;
	}
	r->class_rev = b2l_pcie_cfg_rd(s, 0x08);
	r->subsystem = b2l_pcie_cfg_rd(s, 0x2c);
	uint32_t command = b2l_pcie_cfg_rd(s, 0x04), header = (b2l_pcie_cfg_rd(s, 0x0c) >> 16) & 0xff;
	b2l_pcie_log(s, "endpoint %04x:%04x class 0x%06x rev 0x%02x header 0x%02x subsystem %04x:%04x command 0x%04x status 0x%04x\n",
	    r->vendor, r->device, r->class_rev >> 8, r->class_rev & 0xff, header, r->subsystem & 0xffff,
	    r->subsystem >> 16, command & 0xffff, command >> 16);
	if ((header & 0x7f) == 0 && !(command & 0x3)) {
		for (unsigned i = 0; i < 6; i++) {
			uint32_t at = 0x10 + i * 4, lo = b2l_pcie_cfg_rd(s, at), hi = 0, mlo, mhi = 0xffffffffu;
			bool wide = (lo & 0x7) == 0x4 && i < 5;

			r->bar[i] = lo;
			b2l_pcie_wr(s, B2L_PCIE_CFG, at, 0xffffffffu);
			mlo = b2l_pcie_cfg_rd(s, at);
			b2l_pcie_wr(s, B2L_PCIE_CFG, at, lo);
			if (wide) {
				hi = b2l_pcie_cfg_rd(s, at + 4);
				r->bar[i + 1] = hi;
				b2l_pcie_wr(s, B2L_PCIE_CFG, at + 4, 0xffffffffu);
				mhi = b2l_pcie_cfg_rd(s, at + 4);
				b2l_pcie_wr(s, B2L_PCIE_CFG, at + 4, hi);
			}
			uint64_t mask = ((uint64_t)mhi << 32) | (mlo & ((lo & 1) ? ~0x3u : ~0xfu));
			r->bar_size[i] = (mlo & ~0xfu) || (wide && mhi) ? ~mask + 1 : 0;
			if (!wide) {
				r->bar_size[i] &= 0xffffffffu;
			}
			if (lo || hi || r->bar_size[i]) {
				b2l_pcie_log(s, "bar%u %s%s value 0x%08x%08x size 0x%llx\n", i, (lo & 1) ? "io" : "mem",
				    wide ? "64" : "32", hi, lo, (unsigned long long)r->bar_size[i]);
			}
			i += wide ? 1 : 0;
		}
	} else {
		b2l_pcie_log(s, "BARs not sized: header 0x%x, decoding 0x%x\n", header, command & 3);
	}
	if (command & (1u << 20)) {
		uint32_t at = b2l_pcie_cfg_rd(s, DBI_CAP_PTR) & 0xfc;
		for (unsigned guard = 0; at >= 0x40 && guard < 48; guard++) {
			uint32_t head = b2l_pcie_cfg_rd(s, at);
			if ((head & 0xff) == PCI_CAP_EXPRESS) {
				uint32_t lnk = b2l_pcie_cfg_rd(s, at + 0x10) >> 16, lcap = b2l_pcie_cfg_rd(s, at + 0x0c);
				b2l_pcie_log(s, "endpoint cap 0x%02x at 0x%x: link %u lanes speed %u, capable of speed %u aspm 0x%x\n",
				    head & 0xff, at, (lnk >> 4) & 0x3f, lnk & 0xf, lcap & 0xf, (lcap >> 10) & 3);
			} else {
				b2l_pcie_log(s, "endpoint cap 0x%02x at 0x%x: 0x%08x\n", head & 0xff, at, head);
			}
			at = (head >> 8) & 0xfc;
		}
	}
	return true;
}

/* Link off, PHY down and isolated, chip off, pins as found. The clock
 * gates stay on: they cost nothing and keep the controller readable. */
static inline void
b2l_pcie_power_down(struct b2l_pcie *s)
{
	b2l_pcie_pin_set(s, B2L_PCIE_GPIO_FSYS1, GPF2, PIN_PERST, false);
	b2l_pcie_wr(s, B2L_PCIE_ELBI, ELBI_LTSSM_ENABLE, 0);
	s->link = false;
	b2l_pcie_wr(s, B2L_PCIE_PMA, PMA_TRSV_PWR, 0xfe);
	b2l_pcie_wr(s, B2L_PCIE_PMA, PMA_CMN_PWR, 0xc1);
	b2l_pcie_rmw(s, B2L_PCIE_PCS, PCS_REFCLK_OUT0, 0, 1u << 6);
	b2l_pcie_rmw(s, B2L_PCIE_PCS, PCS_REFCLK_OUT1, 0, 1u << 7);
	b2l_pcie_rmw(s, B2L_PCIE_PMU, PMU_PCIE_PHY_CONTROL, 1, 0);
	b2l_pcie_pin_set(s, B2L_PCIE_GPIO_PERIC0, GPG0, PIN_REG_ON, false);
	b2l_pcie_wait(s, 1000);
	if (s->pins_saved) {
		b2l_pcie_pin_restore(s, B2L_PCIE_GPIO_PERIC0, GPG0, PIN_REG_ON, s->gpg0);
		b2l_pcie_pin_restore(s, B2L_PCIE_GPIO_FSYS1, GPF2, PIN_PERST, s->gpf2);
		b2l_pcie_pin_restore(s, B2L_PCIE_GPIO_FSYS1, GPF2, PIN_CLKREQ, s->gpf2);
	}
}

#include "b2l_brcm.h"

/* Clocks, power, link, configuration space. False with r->fail set; then
 * *powered tells whether anything was switched on that needs undoing. */
static inline bool
b2l_pcie_bring_up(struct b2l_pcie *s, bool *powered)
{
	struct b2l_pcie_result *r = s->r;

	*powered = false;
	r->link = false;
	if (!b2l_pcie_clocks(s)) {
		r->fail = "a clock gate did not turn on";
		b2l_pcie_survey(s, "clocks failed");
		return false;
	}
	b2l_pcie_log(s, "clocks on; power-cycling the chip (WLAN_REG_ON), PERST# asserted\n");
	*powered = true;
	b2l_pcie_pins_and_power(s);
	for (r->tries = 1; r->tries <= B2L_PCIE_TRIES && !r->link; r->tries++) {
		if (r->tries > 1) {
			b2l_pcie_wr(s, B2L_PCIE_ELBI, ELBI_LTSSM_ENABLE, 0);
			b2l_pcie_pin_set(s, B2L_PCIE_GPIO_FSYS1, GPF2, PIN_PERST, false);
			b2l_pcie_wait(s, 2000);
		}
		b2l_pcie_hw_init(s);
		b2l_pcie_root_port(s);
		r->link = b2l_pcie_train(s);
	}
	r->tries--;
	if (!r->link) {
		r->fail = "the link did not train";
		return false;
	}
	b2l_pcie_wait(s, B2L_PCIE_SETTLE_US);
	uint32_t now = b2l_pcie_ltssm(s);
	r->ltssm = (uint8_t)now;
	/* Over a dead link a configuration read is a bus error and the DBI
	 * stops answering: look at the link state before either. */
	if (!b2l_pcie_ltssm_up(now)) {
		r->link = false;
		r->fail = "the link dropped after training";
		b2l_pcie_log(s, "link after 100 ms: ltssm 0x%x (%s)\n", now, b2l_pcie_ltssm_name(now));
		return false;
	}
	s->link = true;
	uint32_t cap = b2l_pcie_find_cap(b2l_pcie_dbi_rd, s, PCI_CAP_EXPRESS);
	uint32_t status = cap ? b2l_pcie_dbi_rd(s, cap + 0x10) >> 16 : 0;
	r->speed = status & 0xf;
	r->width = (status >> 4) & 0x3f;
	b2l_pcie_log(s, "link after 100 ms: ltssm 0x%x (%s), speed %u, %u lane(s)\n", now, b2l_pcie_ltssm_name(now), r->speed,
	    r->width);
	if (!b2l_pcie_config_window(s)) {
		r->fail = "the configuration window did not enable";
	} else if (!b2l_pcie_enumerate(s)) {
		r->fail = "the endpoint did not answer";
	}
	return r->fail == NULL;
}

static inline void
b2l_pcie_run(const struct b2l_pcie_io *io, unsigned stage, const struct b2l_wifi_fw *fw, struct b2l_pcie_result *r)
{
	struct b2l_pcie state, *s = &state;
	bool powered = false, again;

	__builtin_memset(r, 0, sizeof(*r));
	__builtin_memset(s, 0, sizeof(*s));
	state.io = io;
	state.r = r;
	if (stage == 0) {
		return;
	}
	b2l_pcie_survey(s, "as found");
	if (stage == 1) {
		return;
	}
	do {
		again = false;
		r->fail = NULL;
		r->boots++;
		if (b2l_pcie_bring_up(s, &powered) && stage >= 4) {
			r->fail = b2l_brcm_attach(s);
			if (r->fail == NULL && stage >= 5) {
				r->fail = b2l_brcm_boot(s, fw, &again);
			}
			/* A link that went down under us is down for the result too. */
			r->link = r->link && s->link;
		}
		if (again && r->boots < B2L_BRCM_BOOT_TRIES) {
			b2l_pcie_log(s, "boot %u: %s; powering the chip off for one more try\n", r->boots, r->fail);
			b2l_pcie_power_down(s);
		} else {
			again = false;
		}
	} while (again);
	if (!powered) {
		return;
	}
	if ((stage == 3 || stage >= 5) && r->link && !r->fail) {
		r->link_left_up = true;
		for (unsigned i = 0; i < 4; i++) {
			r->gpf2[i] = s->gpf2[i];
			r->gpg0[i] = s->gpg0[i];
		}
		b2l_pcie_log(s, stage == 3 ? "link left up\n" : "link left up, firmware running\n");
	} else {
		b2l_pcie_power_down(s);
		b2l_pcie_survey(s, "powered down");
	}
}

/* After a run that left the link up (`left` is its result): link off, PHY
 * down, chip off, the three pins as that run found them. */
static inline void
b2l_pcie_off(const struct b2l_pcie_io *io, const struct b2l_pcie_result *left, struct b2l_pcie_result *r)
{
	struct b2l_pcie state, *s = &state;

	__builtin_memset(s, 0, sizeof(*s));
	for (unsigned i = 0; i < 4; i++) {
		state.gpf2[i] = left->gpf2[i];
		state.gpg0[i] = left->gpg0[i];
	}
	state.pins_saved = left->link_left_up;
	__builtin_memset(r, 0, sizeof(*r));
	state.io = io;
	state.r = r;
	b2l_pcie_log(s, "the link was left up; powering the chip down\n");
	b2l_pcie_power_down(s);
	b2l_pcie_survey(s, "powered down");
}
#endif
