/* SPDX-License-Identifier: BSD-2-Clause
 * BCM4375 behind the PCIe link of b2l_pcie.h: second Wi-Fi milestone.
 *
 *   attach  memory window (outbound viewport 1), BAR addresses, memory
 *           decoding; chip identity through BAR0; the table of backplane
 *           cores (EROM); capabilities and RAM size. No core is reset.
 *   boot    ARM halted, radio cores held in reset, chip watchdog reset,
 *           firmware and NVRAM written to the chip's RAM through BAR2 and
 *           read back, ARM released; then the wait for the firmware to
 *           replace the last word of RAM with the address of its shared
 *           structure, which is read and checked.
 *
 * What the chip expects (which register, in what order) is taken from how
 * Linux's brcmfmac drives this chip on the same phone; the code is ours.
 * Included by b2l_pcie.h, which supplies the register access. Every loop is
 * bounded, the link state is looked at before each new phase and inside the
 * long wait (an access over a dead link is a bus error), and a line is
 * logged before the first access to BAR0 and to BAR2.
 */
#ifndef B2L_BRCM_H
#define B2L_BRCM_H

/* Where the two BARs are put inside the root port's memory window. */
#define B2L_BRCM_BAR2_SLOT        0x800000u    /* BAR2 at the window base */
#define B2L_BRCM_BAR0_SLOT        0x010000u    /* BAR0 after it */
#define B2L_PCIE_MEM_BASE         0x14000000u
#define B2L_PCIE_MEM_LIMIT        0x14FEFFFFu  /* the range Linux's device tree gives */

/* Endpoint configuration space. */
#define BRCM_CFG_COMMAND          0x04
#define BRCM_CFG_BAR0             0x10
#define BRCM_CFG_BAR2             0x18
#define BRCM_CFG_BAR0_WINDOW      0x80         /* backplane address of BAR0's first 4 KiB */
#define BRCM_CFG_LINK_CTL         0xBC

#define BRCM_ENUM_BASE            0x18000000u  /* ChipCommon */
#define BRCM_CC_CHIPID            0x000
#define BRCM_CC_CAPS              0x004
#define BRCM_CC_WATCHDOG          0x080
#define BRCM_CC_CAPS_EXT          0x0AC
#define BRCM_CC_EROM_PTR          0x0FC
#define BRCM_CC_CLK_STATUS        0x1E0
#define BRCM_PMU_CAPS             0x604
#define BRCM_PMU_STATUS           0x608

#define BRCM_CORE_CHIPCOMMON      0x800
#define BRCM_CORE_D11             0x812
#define BRCM_CORE_PMU             0x827
#define BRCM_CORE_PCIE2           0x83C
#define BRCM_CORE_ARM_CR4         0x83E
#define BRCM_CORE_GCI             0x840
#define BRCM_CORE_ARM_CA7         0x847
#define BRCM_CORE_SYS_MEM         0x849

/* A core's wrapper. */
#define BRCM_WRAP_IOCTL           0x408
#define BRCM_WRAP_IOST            0x500
#define BRCM_WRAP_RESET           0x800
#define BRCM_IOCTL_CLK            0x1u
#define BRCM_IOCTL_FGC            0x2u
#define BRCM_IOCTL_CPUHALT        0x20u
#define BRCM_IOCTL_D11_PHYCLK     0x4u
#define BRCM_IOCTL_D11_PHYRESET   0x8u

#define BRCM_CR4_CAP              0x04
#define BRCM_CR4_BANKIDX          0x40
#define BRCM_CR4_BANKINFO         0x44
#define BRCM_PCIE2_CFG_ADDR       0x120
#define BRCM_PCIE2_CFG_DATA       0x124
#define BRCM_PCIE2_MAILBOXINT     0x48
#define BRCM_PCIE2_MAILBOXINT_64  0xC30        /* core revision 64 and later */

#define BRCM_CHIP_4375            0x4375u
#define BRCM_4375_RAM_BASE        0x170000u
#define BRCM_RAM_MAX              0x400000u
#define BRCM_FW_RAMSIZE_AT        0x6Cu        /* "RAMS" magic, then a size, in some images */
#define BRCM_FW_RAMSIZE_MAGIC     0x534D4152u
#define BRCM_SEED_MAGIC           0xFEEDC0DEu
#define BRCM_SEED_BYTES           0x100u
#define BRCM_NVRAM_MAX            0x10000u

#define BRCM_SHARED_VERSION_MIN   5u
#define BRCM_SHARED_VERSION_MAX   7u
#define BRCM_SHARED_CONSOLE       20u
#define BRCM_SHARED_RXBUFPOST     32u          /* u16 at 34: the upper half of this word */
#define BRCM_SHARED_RX_DATAOFFSET 36u
#define BRCM_SHARED_H2D_MAILBOX   40u
#define BRCM_SHARED_D2H_MAILBOX   44u
#define BRCM_SHARED_RING_INFO     48u
#define BRCM_SHARED_FLAGS2        80u
#define BRCM_SHARED_HOST_CAP      84u
#define BRCM_SHARED_BYTES         96u

#define B2L_BRCM_WDOG_US          100000u
#define B2L_BRCM_FW_POLL_US       50000u
#define B2L_BRCM_FW_POLLS         100u         /* 5 s, the window Linux gives the firmware */
#define B2L_BRCM_BOOT_TRIES       2u           /* a cold chip can miss the first one */
#define B2L_BRCM_EROM_WORDS       1024u
#define B2L_BRCM_CONSOLE_LOG      1200u        /* bytes of the firmware's console shown */

static inline uint32_t
b2l_brcm_le32(const uint8_t *p, uint32_t have)
{
	uint32_t v = 0;

	for (uint32_t i = 0; i < 4 && i < have; i++) {
		v |= (uint32_t)p[i] << (8 * i);
	}
	return v;
}

static inline bool
b2l_brcm_link(struct b2l_pcie *s, const char *before)
{
	uint32_t state = b2l_pcie_ltssm(s);

	if (b2l_pcie_ltssm_up(state)) {
		return true;
	}
	b2l_pcie_log(s, "LINK DOWN before %s: ltssm 0x%x (%s); nothing more is read from the chip\n", before, state,
	    b2l_pcie_ltssm_name(state));
	s->link = false;
	return false;
}

/* ---- memory window and BARs ------------------------------------------- */

static inline bool
b2l_brcm_memory_window(struct b2l_pcie *s)
{
	b2l_pcie_dbi_wr(s, DBI_ATU_VIEWPORT, 1);
	if (b2l_pcie_dbi_rd(s, DBI_ATU_VIEWPORT) != 1) {
		b2l_pcie_log(s, "the root port has no second outbound viewport\n");
		return false;
	}
	b2l_pcie_dbi_wr(s, DBI_ATU_BASE_LO, B2L_PCIE_MEM_BASE);
	b2l_pcie_dbi_wr(s, DBI_ATU_BASE_HI, 0);
	b2l_pcie_dbi_wr(s, DBI_ATU_LIMIT, B2L_PCIE_MEM_LIMIT);
	b2l_pcie_dbi_wr(s, DBI_ATU_TARGET_LO, B2L_PCIE_MEM_BASE);
	b2l_pcie_dbi_wr(s, DBI_ATU_TARGET_HI, 0);
	b2l_pcie_dbi_wr(s, DBI_ATU_CR1, ATU_TYPE_MEM);
	b2l_pcie_dbi_wr(s, DBI_ATU_CR2, ATU_ENABLE);
	bool on = false;
	for (unsigned i = 0; i < 5 && !on; i++) {
		on = (b2l_pcie_dbi_rd(s, DBI_ATU_CR2) & ATU_ENABLE) != 0;
		if (!on) {
			b2l_pcie_wait(s, 9000);
		}
	}
	uint32_t base = b2l_pcie_dbi_rd(s, DBI_ATU_BASE_LO), limit = b2l_pcie_dbi_rd(s, DBI_ATU_LIMIT);
	/* The bridge's own memory range, as the PCI core of Linux leaves it. */
	b2l_pcie_dbi_wr(s, DBI_MEMORY_RANGE, (B2L_PCIE_MEM_LIMIT >> 16 & 0xfff0u) << 16 | (B2L_PCIE_MEM_BASE >> 16 & 0xfff0u));
	b2l_pcie_log(s, "memory window: viewport 1 %s, base 0x%08x limit 0x%08x, bridge range 0x%08x\n", on ? "on" : "DID NOT ENABLE",
	    base, limit, b2l_pcie_dbi_rd(s, DBI_MEMORY_RANGE));
	/* Leave the viewport register on the configuration window. */
	b2l_pcie_dbi_wr(s, DBI_ATU_VIEWPORT, 0);
	return on && base == B2L_PCIE_MEM_BASE && limit == B2L_PCIE_MEM_LIMIT;
}

/* Both BARs written and read back, then memory decoding and bus mastering
 * on (as pci_enable_device and pci_set_master do before brcmfmac's first
 * register access). */
static inline bool
b2l_brcm_assign_bars(struct b2l_pcie *s)
{
	struct b2l_pcie_result *r = s->r;
	uint32_t bar0 = (uint32_t)b2l_pcie_map[B2L_PCIE_BAR0].base, bar2 = (uint32_t)b2l_pcie_map[B2L_PCIE_BAR2].base;

	if ((r->bar[0] & 0x7) != 0x4 || (r->bar[2] & 0x7) != 0x4 || r->bar_size[0] < 0x1000 || r->bar_size[0] > B2L_BRCM_BAR0_SLOT ||
	    r->bar_size[2] < 0x100000 || r->bar_size[2] > B2L_BRCM_BAR2_SLOT) {
		b2l_pcie_log(s, "BARs are not the two 64-bit memory BARs expected (bar0 size 0x%llx, bar2 size 0x%llx)\n",
		    (unsigned long long)r->bar_size[0], (unsigned long long)r->bar_size[2]);
		return false;
	}
	b2l_pcie_wr(s, B2L_PCIE_CFG, BRCM_CFG_BAR0, bar0);
	b2l_pcie_wr(s, B2L_PCIE_CFG, BRCM_CFG_BAR0 + 4, 0);
	b2l_pcie_wr(s, B2L_PCIE_CFG, BRCM_CFG_BAR2, bar2);
	b2l_pcie_wr(s, B2L_PCIE_CFG, BRCM_CFG_BAR2 + 4, 0);
	uint32_t got0 = b2l_pcie_cfg_rd(s, BRCM_CFG_BAR0), got2 = b2l_pcie_cfg_rd(s, BRCM_CFG_BAR2);
	uint32_t command = b2l_pcie_cfg_rd(s, BRCM_CFG_COMMAND);
	/* The status half is write-1-to-clear: write zeros there. */
	b2l_pcie_wr(s, B2L_PCIE_CFG, BRCM_CFG_COMMAND, (command & 0xffffu) | 0x6u);
	command = b2l_pcie_cfg_rd(s, BRCM_CFG_COMMAND);
	b2l_pcie_log(s, "bar0 at 0x%08x (reads 0x%08x), bar2 at 0x%08x (reads 0x%08x), command 0x%04x\n", bar0, got0, bar2, got2,
	    command & 0xffff);
	s->bars_assigned = (got0 & ~0xfu) == bar0 && (got2 & ~0xfu) == bar2 && (command & 0x6) == 0x6;
	return s->bars_assigned;
}

/* True while the endpoint still decodes our two BARs. Looked at again after
 * the chip's watchdog reset, before BAR0 is touched. */
static inline bool
b2l_brcm_decoding(struct b2l_pcie *s)
{
	return (b2l_pcie_cfg_rd(s, BRCM_CFG_BAR0) & ~0xfu) == (uint32_t)b2l_pcie_map[B2L_PCIE_BAR0].base &&
	       (b2l_pcie_cfg_rd(s, BRCM_CFG_BAR2) & ~0xfu) == (uint32_t)b2l_pcie_map[B2L_PCIE_BAR2].base &&
	       (b2l_pcie_cfg_rd(s, BRCM_CFG_COMMAND) & 0x6) == 0x6;
}

/* ---- backplane through BAR0 --------------------------------------------- */

static inline bool
b2l_brcm_select(struct b2l_pcie *s, uint32_t page)
{
	if (s->window == page) {
		return true;
	}
	for (unsigned i = 0; i < 2; i++) {
		b2l_pcie_wr(s, B2L_PCIE_CFG, BRCM_CFG_BAR0_WINDOW, page);
		if (b2l_pcie_cfg_rd(s, BRCM_CFG_BAR0_WINDOW) == page) {
			s->window = page;
			return true;
		}
	}
	if (!s->window_failed) {
		b2l_pcie_log(s, "BAR0 window did not take 0x%08x (reads 0x%08x)\n", page, b2l_pcie_cfg_rd(s, BRCM_CFG_BAR0_WINDOW));
	}
	s->window = 0;
	s->window_failed = true;
	return false;
}

static inline uint32_t
b2l_brcm_rd(struct b2l_pcie *s, uint32_t addr)
{
	if (!b2l_brcm_select(s, addr & ~0xfffu)) {
		return 0xffffffffu;
	}
	return b2l_pcie_rd(s, B2L_PCIE_BAR0, addr & 0xffcu);
}

static inline void
b2l_brcm_wr(struct b2l_pcie *s, uint32_t addr, uint32_t value)
{
	if (b2l_brcm_select(s, addr & ~0xfffu)) {
		b2l_pcie_wr(s, B2L_PCIE_BAR0, addr & 0xffcu, value);
	}
}

static inline const struct b2l_brcm_core *
b2l_brcm_core(const struct b2l_pcie *s, uint16_t id, unsigned unit)
{
	for (unsigned i = 0; i < s->ncores; i++) {
		if (s->cores[i].id == id && unit-- == 0) {
			return &s->cores[i];
		}
	}
	return NULL;
}

static inline const char *
b2l_brcm_core_name(uint16_t id)
{
	switch (id) {
	case BRCM_CORE_CHIPCOMMON: return "chipcommon";
	case BRCM_CORE_D11: return "802.11";
	case BRCM_CORE_PMU: return "pmu";
	case BRCM_CORE_PCIE2: return "pcie2";
	case BRCM_CORE_ARM_CR4: return "arm-cr4";
	case BRCM_CORE_GCI: return "gci";
	case BRCM_CORE_ARM_CA7: return "arm-ca7";
	case BRCM_CORE_SYS_MEM: return "sysmem";
	case 0x135: return "axi-bridge";
	case 0x301: return "axi-default";
	default: return "core";
	}
}

/* The enumeration ROM: per core two component words (part number, revision,
 * port counts), then its ports' address words. A core's registers are its
 * first 4 or 8 KiB slave range; its wrapper is the first such range of
 * master-wrapper kind when the core has a master port, of slave-wrapper
 * kind otherwise. */
struct b2l_brcm_erom {
	uint32_t at, left;
};

static inline uint32_t
b2l_brcm_erom_next(struct b2l_pcie *s, struct b2l_brcm_erom *e)
{
	if (e->left == 0) {
		return 0xfu;                     /* reads as the end mark */
	}
	e->left--;
	uint32_t v = b2l_brcm_rd(s, e->at);
	e->at += 4;
	return v;
}

static inline void
b2l_brcm_erom_back(struct b2l_brcm_erom *e)
{
	e->at -= 4;
	e->left++;
}

#define BRCM_EROM_TAG(v)          (((v) & 0x7u) == 0x5u ? 0x5u : ((v) & 0xfu))
#define BRCM_EROM_COMPONENT       0x1u
#define BRCM_EROM_MASTER          0x3u
#define BRCM_EROM_ADDRESS         0x5u
#define BRCM_EROM_END             0xfu

static inline bool
b2l_brcm_erom_ranges(struct b2l_pcie *s, struct b2l_brcm_erom *e, uint32_t *base, uint32_t *wrap)
{
	uint32_t v = b2l_brcm_erom_next(s, e), want;

	*base = *wrap = 0;
	if (BRCM_EROM_TAG(v) == BRCM_EROM_MASTER) {
		want = 3;                        /* master wrapper */
	} else if (BRCM_EROM_TAG(v) == BRCM_EROM_ADDRESS) {
		want = 2;                        /* slave wrapper */
		b2l_brcm_erom_back(e);
	} else {
		b2l_brcm_erom_back(e);
		return false;
	}
	while (*base == 0 || *wrap == 0) {
		v = b2l_brcm_erom_next(s, e);
		uint32_t tag = BRCM_EROM_TAG(v);
		if (tag == BRCM_EROM_END) {
			b2l_brcm_erom_back(e);
			return false;
		}
		if (tag == BRCM_EROM_COMPONENT) {
			b2l_brcm_erom_back(e);       /* the next core: this one has no more ranges */
			return true;
		}
		if (tag != BRCM_EROM_ADDRESS) {
			continue;
		}
		if (v & 0x8u) {
			(void)b2l_brcm_erom_next(s, e);      /* upper half of a 64-bit address */
		}
		uint32_t size = (v >> 4) & 3, kind = (v >> 6) & 3;
		if (size == 3) {
			if (b2l_brcm_erom_next(s, e) & 0x8u) {  /* an explicit size, perhaps 64-bit */
				(void)b2l_brcm_erom_next(s, e);
			}
			continue;
		}
		if (size > 1) {
			continue;
		}
		if (*base == 0 && kind == 0) {
			*base = v & 0xfffff000u;
		}
		if (*wrap == 0 && kind == want) {
			*wrap = v & 0xfffff000u;
		}
	}
	return true;
}

static inline bool
b2l_brcm_scan(struct b2l_pcie *s)
{
	struct b2l_brcm_erom e = { b2l_brcm_rd(s, BRCM_ENUM_BASE + BRCM_CC_EROM_PTR), B2L_BRCM_EROM_WORDS };
	bool ended = false;

	s->ncores = 0;
	b2l_pcie_log(s, "core table (EROM) at 0x%08x\n", e.at);
	if (e.at == 0 || e.at == 0xffffffffu || (e.at & 3) || s->window_failed) {
		return false;
	}
	while (e.left && !s->window_failed) {
		uint32_t a = b2l_brcm_erom_next(s, &e);
		if (BRCM_EROM_TAG(a) == BRCM_EROM_END) {
			ended = true;
			break;
		}
		if (!(a & 1) || BRCM_EROM_TAG(a) != BRCM_EROM_COMPONENT) {
			continue;
		}
		uint32_t b = b2l_brcm_erom_next(s, &e);
		if (BRCM_EROM_TAG(b) != BRCM_EROM_COMPONENT) {
			b2l_pcie_log(s, "core table: 0x%08x is not followed by a second component word (0x%08x)\n", a, b);
			return false;
		}
		uint16_t id = (uint16_t)((a >> 8) & 0xfff);
		uint32_t masters = (b >> 14) & 0x1f, slaves = (b >> 19) & 0x1f, base, wrap;
		if (masters + slaves == 0 && id != BRCM_CORE_PMU && id != BRCM_CORE_GCI) {
			continue;
		}
		if (!b2l_brcm_erom_ranges(s, &e, &base, &wrap)) {
			continue;
		}
		if (s->ncores == B2L_BRCM_MAX_CORES) {
			b2l_pcie_log(s, "core table: more than %u cores, rest not kept\n", B2L_BRCM_MAX_CORES);
			break;
		}
		struct b2l_brcm_core *c = &s->cores[s->ncores++];
		c->id = id;
		c->rev = (uint8_t)(b >> 24);
		c->base = base;
		c->wrap = wrap;
		b2l_pcie_log(s, "core %u: 0x%03x %s rev %u base 0x%08x wrapper 0x%08x\n", s->ncores - 1, id, b2l_brcm_core_name(id),
		    c->rev, base, wrap);
	}
	if (!ended) {
		b2l_pcie_log(s, "core table: no end mark within %u words\n", B2L_BRCM_EROM_WORDS);
	}
	return s->ncores != 0 && !s->window_failed;
}

/* RAM behind the ARM CR4: the sum of its memory banks. */
static inline uint32_t
b2l_brcm_ram_size(struct b2l_pcie *s, const struct b2l_brcm_core *cr4)
{
	uint32_t cap = b2l_brcm_rd(s, cr4->base + BRCM_CR4_CAP), banks = (cap & 0xf) + ((cap >> 4) & 0xf), size = 0;

	for (uint32_t i = 0; i < banks; i++) {
		b2l_brcm_wr(s, cr4->base + BRCM_CR4_BANKIDX, i);
		uint32_t info = b2l_brcm_rd(s, cr4->base + BRCM_CR4_BANKINFO);
		size += ((info & 0x7f) + 1) * ((info & 0x200) ? 1024u : 8192u);
	}
	return s->window_failed ? 0 : size;
}

/* Stage 4 and the first half of stage 5. */
static inline const char *
b2l_brcm_attach(struct b2l_pcie *s)
{
	struct b2l_pcie_result *r = s->r;

	s->window = 0;
	s->window_failed = false;
	s->bars_assigned = false;
	s->ncores = 0;
	if (!b2l_brcm_link(s, "the memory window")) {
		return "the link dropped before the memory window";
	}
	if (!b2l_brcm_memory_window(s)) {
		return "the memory window did not enable";
	}
	if (!b2l_brcm_assign_bars(s)) {
		return "the BARs did not take their addresses";
	}
	if (!b2l_brcm_link(s, "BAR0")) {
		return "the link dropped before BAR0";
	}
	b2l_pcie_log(s, "first BAR0 access: chip id through the window at backplane 0x%08x\n", BRCM_ENUM_BASE);
	if (!b2l_brcm_select(s, BRCM_ENUM_BASE)) {
		return "the BAR0 window register did not take";
	}
	uint32_t id = b2l_brcm_rd(s, BRCM_ENUM_BASE + BRCM_CC_CHIPID);
	r->chip = id & 0xffff;
	r->chip_rev = (id >> 16) & 0xf;
	b2l_pcie_log(s, "chip id 0x%08x: BCM%04x rev %u package %u, backplane type %u\n", id, r->chip, r->chip_rev,
	    (id >> 20) & 0xf, id >> 28);
	if (id == 0xffffffffu || id == 0) {
		return "BAR0 reads no chip id";
	}
	if ((id >> 28) != 1) {
		return "not an AXI backplane";
	}
	if (!b2l_brcm_scan(s)) {
		return "the core table could not be read";
	}
	r->cores = (uint8_t)s->ncores;
	const struct b2l_brcm_core *cc = b2l_brcm_core(s, BRCM_CORE_CHIPCOMMON, 0), *pmu = b2l_brcm_core(s, BRCM_CORE_PMU, 0);
	const struct b2l_brcm_core *cr4 = b2l_brcm_core(s, BRCM_CORE_ARM_CR4, 0);
	if (cc == NULL || cc->base != BRCM_ENUM_BASE || b2l_brcm_core(s, BRCM_CORE_PCIE2, 0) == NULL) {
		return "the core table lacks chipcommon or the PCIe core";
	}
	r->pcie2_base = b2l_brcm_core(s, BRCM_CORE_PCIE2, 0)->base;
	r->pcie2_rev = b2l_brcm_core(s, BRCM_CORE_PCIE2, 0)->rev;
	if (pmu == NULL) {
		pmu = cc;
	}
	b2l_pcie_log(s, "chipcommon caps 0x%08x ext 0x%08x clock status 0x%08x; pmu caps 0x%08x (rev %u) status 0x%08x\n",
	    b2l_brcm_rd(s, cc->base + BRCM_CC_CAPS), b2l_brcm_rd(s, cc->base + BRCM_CC_CAPS_EXT),
	    b2l_brcm_rd(s, cc->base + BRCM_CC_CLK_STATUS), b2l_brcm_rd(s, pmu->base + BRCM_PMU_CAPS),
	    b2l_brcm_rd(s, pmu->base + BRCM_PMU_CAPS) & 0xff, b2l_brcm_rd(s, pmu->base + BRCM_PMU_STATUS));
	if (cr4 == NULL) {
		b2l_pcie_log(s, "no ARM CR4 core%s; RAM not sized\n", b2l_brcm_core(s, BRCM_CORE_ARM_CA7, 0) ? " (an ARM CA7 instead)" : "");
		return s->window_failed ? "the BAR0 window register did not take" : NULL;
	}
	r->ram_size = b2l_brcm_ram_size(s, cr4);
	r->ram_base = r->chip == BRCM_CHIP_4375 ? BRCM_4375_RAM_BASE : 0;
	b2l_pcie_log(s, "arm-cr4 ioctl 0x%x reset 0x%x; RAM 0x%x bytes at 0x%x%s\n", b2l_brcm_rd(s, cr4->wrap + BRCM_WRAP_IOCTL),
	    b2l_brcm_rd(s, cr4->wrap + BRCM_WRAP_RESET), r->ram_size, r->ram_base,
	    r->ram_base ? "" : " (base not known for this chip)");
	return s->window_failed ? "the BAR0 window register did not take" : NULL;
}

/* ---- core reset ----------------------------------------------------------- */

/* Into reset (unless already there), leaving `held` in the control word. */
static inline void
b2l_brcm_core_disable(struct b2l_pcie *s, const struct b2l_brcm_core *c, uint32_t before, uint32_t held)
{
	if (!(b2l_brcm_rd(s, c->wrap + BRCM_WRAP_RESET) & 1)) {
		b2l_brcm_wr(s, c->wrap + BRCM_WRAP_IOCTL, before | BRCM_IOCTL_FGC | BRCM_IOCTL_CLK);
		(void)b2l_brcm_rd(s, c->wrap + BRCM_WRAP_IOCTL);
		b2l_brcm_wr(s, c->wrap + BRCM_WRAP_RESET, 1);
		b2l_pcie_wait(s, 20);
		for (unsigned i = 0; i < 30 && b2l_brcm_rd(s, c->wrap + BRCM_WRAP_RESET) != 1; i++) {
			b2l_pcie_wait(s, 10);
		}
	}
	b2l_brcm_wr(s, c->wrap + BRCM_WRAP_IOCTL, held | BRCM_IOCTL_FGC | BRCM_IOCTL_CLK);
	(void)b2l_brcm_rd(s, c->wrap + BRCM_WRAP_IOCTL);
}

/* Through reset and out of it, clock on, `after` in the control word. */
static inline bool
b2l_brcm_core_reset(struct b2l_pcie *s, const struct b2l_brcm_core *c, uint32_t before, uint32_t held, uint32_t after)
{
	bool out = false;

	b2l_brcm_core_disable(s, c, before, held);
	for (unsigned i = 0; i < 50 && !out && !s->window_failed; i++) {
		b2l_brcm_wr(s, c->wrap + BRCM_WRAP_RESET, 0);
		b2l_pcie_wait(s, 50);
		out = !(b2l_brcm_rd(s, c->wrap + BRCM_WRAP_RESET) & 1);
	}
	b2l_brcm_wr(s, c->wrap + BRCM_WRAP_IOCTL, after | BRCM_IOCTL_CLK);
	(void)b2l_brcm_rd(s, c->wrap + BRCM_WRAP_IOCTL);
	return out && !s->window_failed;
}

/* ARM out of reset but halted, the radio cores in reset with their PHY
 * clock on: the state in which RAM can be written. */
static inline bool
b2l_brcm_passive(struct b2l_pcie *s, const struct b2l_brcm_core *cr4)
{
	uint32_t halt = b2l_brcm_rd(s, cr4->wrap + BRCM_WRAP_IOCTL) & BRCM_IOCTL_CPUHALT;
	bool ok = b2l_brcm_core_reset(s, cr4, halt, BRCM_IOCTL_CPUHALT, BRCM_IOCTL_CPUHALT);
	const struct b2l_brcm_core *d11;

	for (unsigned unit = 0; (d11 = b2l_brcm_core(s, BRCM_CORE_D11, unit)) != NULL; unit++) {
		b2l_brcm_core_disable(s, d11, BRCM_IOCTL_D11_PHYRESET | BRCM_IOCTL_D11_PHYCLK, BRCM_IOCTL_D11_PHYCLK);
	}
	return ok && !s->window_failed;
}

/* The chip's own watchdog resets the backplane; the link stays up. Power
 * management of the link is switched off around it. */
static inline const char *
b2l_brcm_watchdog_reset(struct b2l_pcie *s)
{
	const struct b2l_brcm_core *pcie2 = b2l_brcm_core(s, BRCM_CORE_PCIE2, 0);
	uint32_t link_ctl = b2l_pcie_cfg_rd(s, BRCM_CFG_LINK_CTL);
	static const uint16_t kept[] = { 0x4, 0x4c, 0x58, 0x5c, 0x60, 0x64, 0xdc, 0x228, 0x248, 0x4e0, 0x4f4 };

	b2l_pcie_wr(s, B2L_PCIE_CFG, BRCM_CFG_LINK_CTL, link_ctl & ~0x3u & 0xffffu);
	b2l_brcm_wr(s, BRCM_ENUM_BASE + BRCM_CC_WATCHDOG, 4);
	s->window = 0;                       /* the window register may not survive */
	b2l_pcie_wait(s, B2L_BRCM_WDOG_US);
	if (!b2l_brcm_link(s, "the first access after the chip reset")) {
		return "the link dropped in the chip's watchdog reset";
	}
	uint32_t id = 0;
	for (unsigned i = 0; i < 20; i++) {
		id = b2l_pcie_cfg_rd(s, 0x00);
		if ((id & 0xffff) == s->r->vendor && (id >> 16) == s->r->device) {
			break;
		}
		b2l_pcie_wait(s, 10000);
	}
	if ((id & 0xffff) != s->r->vendor || (id >> 16) != s->r->device) {
		b2l_pcie_log(s, "after the chip reset the endpoint reads id 0x%08x\n", id);
		return "the endpoint did not come back from the chip's watchdog reset";
	}
	b2l_pcie_wr(s, B2L_PCIE_CFG, BRCM_CFG_LINK_CTL, link_ctl & 0xffffu);
	if (!b2l_brcm_decoding(s)) {
		b2l_pcie_log(s, "the chip reset cleared the BARs or the command register (bar0 0x%08x bar2 0x%08x command 0x%04x); set again\n",
		    b2l_pcie_cfg_rd(s, BRCM_CFG_BAR0), b2l_pcie_cfg_rd(s, BRCM_CFG_BAR2), b2l_pcie_cfg_rd(s, BRCM_CFG_COMMAND) & 0xffff);
		if (!b2l_brcm_assign_bars(s)) {
			return "the BARs did not take their addresses after the chip reset";
		}
	}
	/* Old PCIe cores lose configuration registers in the reset: write each
	 * back through the core's indirect pair. */
	if (pcie2->rev <= 13) {
		for (unsigned i = 0; i < sizeof(kept) / sizeof(kept[0]); i++) {
			b2l_brcm_wr(s, pcie2->base + BRCM_PCIE2_CFG_ADDR, kept[i]);
			b2l_brcm_wr(s, pcie2->base + BRCM_PCIE2_CFG_DATA, b2l_brcm_rd(s, pcie2->base + BRCM_PCIE2_CFG_DATA));
		}
	}
	/* Acknowledge whatever the mailbox interrupt register holds. */
	uint32_t reg = pcie2->base + (pcie2->rev >= 64 ? BRCM_PCIE2_MAILBOXINT_64 : BRCM_PCIE2_MAILBOXINT);
	uint32_t pending = b2l_brcm_rd(s, reg);
	if (pending != 0xffffffffu) {
		b2l_brcm_wr(s, reg, pending);
	}
	b2l_pcie_log(s, "chip reset by its watchdog; endpoint back, pcie2 rev %u mailbox 0x%x\n", pcie2->rev, pending);
	return s->window_failed ? "the BAR0 window register did not take after the chip reset" : NULL;
}

/* ---- firmware ------------------------------------------------------------- */

static inline uint32_t
b2l_brcm_tcm_rd(struct b2l_pcie *s, uint32_t addr)
{
	return b2l_pcie_rd(s, B2L_PCIE_BAR2, addr);
}

static inline void
b2l_brcm_tcm_wr(struct b2l_pcie *s, uint32_t addr, uint32_t value)
{
	b2l_pcie_wr(s, B2L_PCIE_BAR2, addr, value);
}

/* Write a byte string as little-endian words (the tail padded with zeros),
 * then read all of it back. Returns the number of words that differ. */
static inline uint32_t
b2l_brcm_tcm_load(struct b2l_pcie *s, uint32_t addr, const uint8_t *data, uint32_t bytes, uint32_t *first_bad)
{
	uint32_t bad = 0;

	for (uint32_t i = 0; i < bytes; i += 4) {
		b2l_brcm_tcm_wr(s, addr + i, b2l_brcm_le32(data + i, bytes - i));
	}
	for (uint32_t i = 0; i < bytes; i += 4) {
		if (b2l_brcm_tcm_rd(s, addr + i) != b2l_brcm_le32(data + i, bytes - i) && bad++ == 0) {
			*first_bad = addr + i;
		}
	}
	return bad;
}

static inline bool
b2l_brcm_in_ram(const struct b2l_pcie_result *r, uint32_t addr, uint32_t bytes)
{
	return addr >= r->ram_base && (addr & 3) == 0 && bytes <= r->ram_size && addr - r->ram_base <= r->ram_size - bytes;
}

static inline void
b2l_brcm_boot_state(struct b2l_pcie *s, const struct b2l_brcm_core *cr4, const char *when)
{
	const struct b2l_brcm_core *pmu = b2l_brcm_core(s, BRCM_CORE_PMU, 0);
	struct b2l_pcie_result *r = s->r;

	b2l_pcie_log(s, "%s: arm-cr4 ioctl 0x%x iost 0x%x reset 0x%x; clock status 0x%08x pmu status 0x%08x; RAM first word 0x%08x, vector 0x%08x, last word 0x%08x\n",
	    when, b2l_brcm_rd(s, cr4->wrap + BRCM_WRAP_IOCTL), b2l_brcm_rd(s, cr4->wrap + BRCM_WRAP_IOST),
	    b2l_brcm_rd(s, cr4->wrap + BRCM_WRAP_RESET), b2l_brcm_rd(s, BRCM_ENUM_BASE + BRCM_CC_CLK_STATUS),
	    b2l_brcm_rd(s, (pmu ? pmu->base : BRCM_ENUM_BASE) + BRCM_PMU_STATUS), b2l_brcm_tcm_rd(s, r->ram_base),
	    b2l_brcm_tcm_rd(s, 0), b2l_brcm_tcm_rd(s, r->ram_base + r->ram_size - 4));
}

/* The firmware's console ring: the text it has printed so far (its version
 * banner first). Read-only, bounded, and only from inside the RAM. */
static inline void
b2l_brcm_console(struct b2l_pcie *s, uint32_t shared)
{
	struct b2l_pcie_result *r = s->r;
	uint32_t console = b2l_brcm_tcm_rd(s, shared + BRCM_SHARED_CONSOLE);

	if (!b2l_brcm_in_ram(r, console, 20)) {
		b2l_pcie_log(s, "firmware console: pointer 0x%08x is outside the RAM\n", console);
		return;
	}
	uint32_t buf = b2l_brcm_tcm_rd(s, console + 8), size = b2l_brcm_tcm_rd(s, console + 12), end = b2l_brcm_tcm_rd(s, console + 16);
	if (size == 0 || size > 0x40000 || !b2l_brcm_in_ram(r, buf, (size + 3) & ~3u) || end > size) {
		b2l_pcie_log(s, "firmware console: buffer 0x%08x size 0x%x index 0x%x not usable\n", buf, size, end);
		return;
	}
	b2l_pcie_log(s, "firmware console: %u bytes written; the first %u:\n", end, end < B2L_BRCM_CONSOLE_LOG ? end : B2L_BRCM_CONSOLE_LOG);
	char line[120];
	unsigned n = 0;
	uint32_t word = 0;
	for (uint32_t i = 0; i < end && i < B2L_BRCM_CONSOLE_LOG; i++) {
		if ((i & 3) == 0) {
			word = b2l_brcm_tcm_rd(s, buf + i);
		}
		char c = (char)(word >> (8 * (i & 3)));
		if (c == '\r') {
			continue;
		}
		if (c != '\n') {
			line[n++] = c >= 0x20 && c < 0x7f ? c : '.';
		}
		if (c == '\n' || n == sizeof(line) - 1) {
			line[n] = 0;
			if (n) {
				b2l_pcie_log(s, "fw: %s\n", line);
			}
			n = 0;
		}
	}
	if (n) {
		line[n] = 0;
		b2l_pcie_log(s, "fw: %s\n", line);
	}
}

static inline const char *
b2l_brcm_shared(struct b2l_pcie *s, uint32_t shared)
{
	struct b2l_pcie_result *r = s->r;

	r->shared = shared;
	if (!b2l_brcm_in_ram(r, shared, BRCM_SHARED_BYTES)) {
		b2l_pcie_log(s, "shared structure address 0x%08x is outside the RAM (0x%x + 0x%x)\n", shared, r->ram_base, r->ram_size);
		return "the firmware wrote an address outside its RAM";
	}
	r->shared_flags = b2l_brcm_tcm_rd(s, shared);
	uint32_t version = r->shared_flags & 0xff;
	b2l_pcie_log(s, "shared structure at 0x%08x: flags 0x%08x, IPC version %u%s%s%s\n", shared, r->shared_flags, version,
	    (r->shared_flags & 0x10000) ? ", DMA indices" : "", (r->shared_flags & 0x100000) ? " (2-byte)" : "",
	    (r->shared_flags & 0x10000000) ? ", host-ready doorbell 1" : "");
	b2l_pcie_log(s, "shared: max rx buffers %u, rx data offset %u, h2d mailbox 0x%08x, d2h mailbox 0x%08x, ring info 0x%08x, flags2 0x%08x, host cap 0x%08x\n",
	    b2l_brcm_tcm_rd(s, shared + BRCM_SHARED_RXBUFPOST) >> 16, b2l_brcm_tcm_rd(s, shared + BRCM_SHARED_RX_DATAOFFSET),
	    b2l_brcm_tcm_rd(s, shared + BRCM_SHARED_H2D_MAILBOX), b2l_brcm_tcm_rd(s, shared + BRCM_SHARED_D2H_MAILBOX),
	    b2l_brcm_tcm_rd(s, shared + BRCM_SHARED_RING_INFO), b2l_brcm_tcm_rd(s, shared + BRCM_SHARED_FLAGS2),
	    b2l_brcm_tcm_rd(s, shared + BRCM_SHARED_HOST_CAP));
	b2l_brcm_console(s, shared);
	if (version < BRCM_SHARED_VERSION_MIN || version > BRCM_SHARED_VERSION_MAX) {
		return "the firmware speaks an IPC version outside 5..7";
	}
	return NULL;
}

/* Stage 5 after a successful attach. *retry is set when the firmware was
 * started and did not come up: the one failure a power cycle can cure. */
static inline const char *
b2l_brcm_boot(struct b2l_pcie *s, const struct b2l_wifi_fw *fw, bool *retry)
{
	struct b2l_pcie_result *r = s->r;
	const struct b2l_brcm_core *cr4 = b2l_brcm_core(s, BRCM_CORE_ARM_CR4, 0);
	const char *fail;

	*retry = false;
	if (fw == NULL || fw->code == NULL || fw->code_bytes < 0x80 || fw->nvram == NULL || fw->nvram_bytes < 8 ||
	    (fw->nvram_bytes & 3) || fw->nvram_bytes > BRCM_NVRAM_MAX) {
		return "no firmware in this boot image (package it with --wifi-firmware and --wifi-nvram)";
	}
	if (cr4 == NULL || cr4->wrap == 0) {
		return "no ARM CR4 core to load";
	}
	if (r->ram_base == 0) {
		return "RAM base not known for this chip";
	}
	if (!b2l_brcm_link(s, "halting the ARM")) {
		return "the link dropped before the chip reset";
	}
	if (!b2l_brcm_passive(s, cr4)) {
		return "the ARM core did not leave reset halted";
	}
	if ((fail = b2l_brcm_watchdog_reset(s)) != NULL) {
		return fail;
	}
	if (!b2l_brcm_passive(s, cr4)) {
		return "the ARM core did not leave reset halted after the chip reset";
	}
	/* The PCIe core's BAR2 size register, read and written back through its
	 * indirect pair: Linux does this before every download ("may not be
	 * sized properly"). */
	const struct b2l_brcm_core *pcie2 = b2l_brcm_core(s, BRCM_CORE_PCIE2, 0);
	b2l_brcm_wr(s, pcie2->base + BRCM_PCIE2_CFG_ADDR, 0x4e0);
	b2l_brcm_wr(s, pcie2->base + BRCM_PCIE2_CFG_DATA, b2l_brcm_rd(s, pcie2->base + BRCM_PCIE2_CFG_DATA));
	r->ram_size = b2l_brcm_ram_size(s, cr4);
	if (b2l_brcm_le32(fw->code + BRCM_FW_RAMSIZE_AT, 4) == BRCM_FW_RAMSIZE_MAGIC) {
		r->ram_size = b2l_brcm_le32(fw->code + BRCM_FW_RAMSIZE_AT + 4, 4);
		b2l_pcie_log(s, "the firmware image sets the RAM size: 0x%x\n", r->ram_size);
	}
	uint32_t tail = fw->nvram_bytes + 8 + BRCM_SEED_BYTES, code = (fw->code_bytes + 3) & ~3u;
	uint32_t top = r->ram_base + r->ram_size, vector = b2l_brcm_le32(fw->code, 4);
	b2l_pcie_log(s, "ARM halted (ioctl 0x%x reset 0x%x); RAM 0x%x at 0x%x, BAR2 0x%llx; firmware %u bytes, NVRAM %u, reset vector 0x%08x\n",
	    b2l_brcm_rd(s, cr4->wrap + BRCM_WRAP_IOCTL), b2l_brcm_rd(s, cr4->wrap + BRCM_WRAP_RESET), r->ram_size, r->ram_base,
	    (unsigned long long)r->bar_size[2], fw->code_bytes, fw->nvram_bytes, vector);
	if (s->window_failed) {
		return "the BAR0 window register did not take";
	}
	if (r->ram_size == 0 || r->ram_size > BRCM_RAM_MAX || (r->ram_size & 3) || top > r->bar_size[2] ||
	    top > b2l_pcie_map[B2L_PCIE_BAR2].size) {
		return "the RAM does not fit BAR2";
	}
	if (code > r->ram_size || tail > r->ram_size - code) {
		return "firmware and NVRAM do not fit the RAM";
	}
	if (!b2l_brcm_link(s, "BAR2")) {
		return "the link dropped before BAR2";
	}
	b2l_pcie_log(s, "first BAR2 access: RAM at 0x%x reads 0x%08x\n", r->ram_base, b2l_brcm_tcm_rd(s, r->ram_base));
	uint32_t bad_at = 0, bad = b2l_brcm_tcm_load(s, r->ram_base, fw->code, fw->code_bytes, &bad_at);
	if (bad) {
		b2l_pcie_log(s, "firmware read back wrong in %u words, first at 0x%x (reads 0x%08x)\n", bad, bad_at, b2l_brcm_tcm_rd(s, bad_at));
		return "the firmware did not read back from the chip's RAM";
	}
	/* The firmware announces itself by replacing the last word of RAM. */
	b2l_brcm_tcm_wr(s, top - 4, 0);
	uint32_t nvram_at = top - fw->nvram_bytes, seed_at = nvram_at - 8 - BRCM_SEED_BYTES;
	bad = b2l_brcm_tcm_load(s, nvram_at, fw->nvram, fw->nvram_bytes, &bad_at);
	if (bad) {
		b2l_pcie_log(s, "NVRAM read back wrong in %u words, first at 0x%x\n", bad, bad_at);
		return "the NVRAM did not read back from the chip's RAM";
	}
	/* Below the NVRAM: 256 random bytes, then their length and a magic. */
	for (uint32_t i = 0; i < BRCM_SEED_BYTES; i += 4) {
		b2l_brcm_tcm_wr(s, seed_at + i, s->io->random32(s->io->ctx));
	}
	b2l_brcm_tcm_wr(s, nvram_at - 8, BRCM_SEED_BYTES);
	b2l_brcm_tcm_wr(s, nvram_at - 4, BRCM_SEED_MAGIC);
	uint32_t marker = b2l_brcm_tcm_rd(s, top - 4);
	b2l_pcie_log(s, "firmware at 0x%x and NVRAM at 0x%x verified, seed at 0x%x; last word 0x%08x; releasing the ARM\n", r->ram_base,
	    nvram_at, seed_at, marker);
	b2l_brcm_tcm_wr(s, 0, vector);
	if (!b2l_brcm_core_reset(s, cr4, BRCM_IOCTL_CPUHALT, 0, 0)) {
		return "the ARM core did not leave reset";
	}
	uint32_t now = marker, polls = 0;
	while (now == marker && polls < B2L_BRCM_FW_POLLS) {
		b2l_pcie_wait(s, B2L_BRCM_FW_POLL_US);
		polls++;
		if (!b2l_brcm_link(s, "a look at the firmware's marker")) {
			return "the link dropped while the firmware started";
		}
		now = b2l_brcm_tcm_rd(s, top - 4);
	}
	if (now == marker) {
		b2l_brcm_boot_state(s, cr4, "FIRMWARE NOT UP after 5000 ms");
		*retry = true;
		return "the firmware did not come up";
	}
	b2l_pcie_log(s, "firmware up after %u ms: last word of RAM 0x%08x -> 0x%08x\n", polls * (B2L_BRCM_FW_POLL_US / 1000), marker, now);
	return b2l_brcm_shared(s, now);
}
#endif
