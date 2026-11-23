#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause
"""Run common/wifi/b2l_pcie.h and b2l_brcm.h against a model of the Exynos
9820's GEN2 PCIe controller, its clocks, pins and PHY, with a BCM4375 behind
the link: its configuration space, its backplane cores behind BAR0 and its
RAM behind BAR2, with a firmware that comes up when it was loaded the way
the chip needs. The model is strict where the hardware punishes mistakes: a
block read with its clock gated, the DBI touched with the link down and
electrical idle not masked, a configuration read without a trained link or
an enabled window, a BAR touched without its window, its address or memory
decoding, or over a dead link, the backplane touched during the chip's
reset. Each of those is counted as a fault, and no test tolerates one."""
from pathlib import Path
import subprocess, tempfile
ROOT = Path(__file__).resolve().parents[1]
TEST = r'''
#include <assert.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include "b2l_pcie.h"

#define WORDS 0x1000
static struct hw {
 uint32_t reg[B2L_PCIE_BLOCKS][WORDS];      /* plain storage, by offset / 4 */
 uint64_t now_us, reg_on_since, ltssm_since;
 int faults, writes, cfg_reads, cfg_writes, reg_on_cycles;
 char fault[160];
 /* PHY programming seen since the last global reset */
 int cmn_written, trsv_written, common_reset_after_tables, core_reset_done;
 /* endpoint */
 uint32_t ep[64], bar_mask[6];
 /* switches */
 int no_chip, link_on_try, tries_seen, unroll_core, never_ready, drop_after_training, gate_stuck;
 int trained;
 /* outbound viewports 0 and 1: the six registers from +0x904 */
 uint32_t atu[2][7];
 /* BCM4375 behind the BARs */
 uint32_t win, ioctl[8], resetctl[8], bankidx, mailbox, cfg_addr, cfg_4e0, tcm[0x400000 / 4];
 uint64_t chip_reset_at, fw_started_at;
 int fw_running, fw_good, fw_up, bar0_accesses, bar2_accesses, wdog_resets;
 int one_viewport, wdog_clears_bars, fw_boots_from_cycle, fw_never, ipc_version, drop_in_fw_wait, link_dead;
 uint32_t rnd;
 char log[32768]; size_t log_len;
} h;
static uint8_t fw_code[0x4803], fw_nvram[0x1c4];
static const struct b2l_wifi_fw fw = { fw_code, fw_nvram, sizeof fw_code, sizeof fw_nvram, NULL, 0 };

static void fault(const char *what, int block, uint32_t off) {
 if (!h.faults++) snprintf(h.fault, sizeof h.fault, "%s (block %d +0x%x at %llu us)", what, block, off, (unsigned long long)h.now_us);
}
static uint32_t *R(int b, uint32_t off) { assert(off / 4 < WORDS && !(off & 3)); return &h.reg[b][off / 4]; }
static int gate(int b, uint32_t off) { return (*R(b, off) >> 21) & 1; }
static int pin_out(int b, uint32_t bank, int pin) { return ((*R(b, bank) >> (pin * 4)) & 0xf) == 1 && ((*R(b, bank + 4) >> pin) & 1); }
static int reg_on(void) { return pin_out(B2L_PCIE_GPIO_PERIC0, GPG0, 5); }
static int perst_released(void) { return pin_out(B2L_PCIE_GPIO_FSYS1, GPF2, 2); }
static int iso_released(void) { return *R(B2L_PCIE_PMU, PMU_PCIE_PHY_CONTROL) & 1; }

/* Which clock a block needs before it answers. */
static int clocked(int b) {
 switch (b) {
 case B2L_PCIE_CMU_TOP: case B2L_PCIE_CMU_FSYS1: case B2L_PCIE_CMU_PERIC0: case B2L_PCIE_PMU: case B2L_PCIE_GPIO_ALIVE: return 1;
 case B2L_PCIE_SYSREG: return gate(B2L_PCIE_CMU_FSYS1, FSYS1_GATE_SYSREG);
 case B2L_PCIE_GPIO_FSYS1: return gate(B2L_PCIE_CMU_FSYS1, FSYS1_GATE_GPIO);
 case B2L_PCIE_GPIO_PERIC0: return gate(B2L_PCIE_CMU_PERIC0, PERIC0_GATE_GPIO);
 case B2L_PCIE_ELBI: return gate(B2L_PCIE_CMU_FSYS1, FSYS1_GATE_CTRL_APB) && iso_released();
 case B2L_PCIE_PMA: return gate(B2L_PCIE_CMU_FSYS1, FSYS1_GATE_PHY_APB) && iso_released();
 case B2L_PCIE_PCS: return gate(B2L_PCIE_CMU_FSYS1, FSYS1_GATE_PCS_APB) && iso_released();
 case B2L_PCIE_IA: return gate(B2L_PCIE_CMU_FSYS1, FSYS1_GATE_IA);
 case B2L_PCIE_DBI: return gate(B2L_PCIE_CMU_FSYS1, FSYS1_GATE_DBI) && iso_released();
 case B2L_PCIE_CFG: case B2L_PCIE_BAR0: case B2L_PCIE_BAR2:
  return gate(B2L_PCIE_CMU_FSYS1, FSYS1_GATE_SLV) && gate(B2L_PCIE_CMU_FSYS1, FSYS1_GATE_MSTR);
 }
 return 0;
}

/* Everything the link needs to train, as Samsung's sequence provides it. */
static int can_train(void) {
 return !h.no_chip && reg_on() && h.now_us - h.reg_on_since >= 150000 && perst_released() && iso_released() &&
  gate(B2L_PCIE_CMU_TOP, TOP_GATE_FSYS1_PCIE) && gate(B2L_PCIE_CMU_FSYS1, FSYS1_GATE_REFCLK) &&
  h.cmn_written == 48 && h.trsv_written == 80 && h.common_reset_after_tables && h.core_reset_done &&
  *R(B2L_PCIE_PMA, PMA_CMN_PWR) != 0xc1 && *R(B2L_PCIE_PMA, PMA_TRSV_PWR) == 0x7e &&
  (*R(B2L_PCIE_SYSREG, SYSREG_PHY_CON3) & (1u << 12)) && ((*R(B2L_PCIE_SYSREG, SYSREG_PHY_CON3) >> 1) & 0x7f) == 6 &&
  (*R(B2L_PCIE_SYSREG, SYSREG_PHY_CON0) & 2) &&
  ((*R(B2L_PCIE_DBI, DBI_PORT_LINK) >> 16) & 0x3f) == 1 && (*R(B2L_PCIE_DBI, DBI_BUSES) & 0xffffff) == 0xff0100 &&
  (h.link_on_try == 0 || h.tries_seen >= h.link_on_try);
}
static uint32_t ltssm(void) {
 if (!(*R(B2L_PCIE_ELBI, ELBI_LTSSM_ENABLE) & 1)) return 0x00;
 if (h.drop_in_fw_wait && h.fw_running && h.now_us - h.fw_started_at >= 200000) h.link_dead = 1;
 if (h.link_dead) return 0x00;
 uint64_t t = h.now_us - h.ltssm_since;
 if (!can_train()) return t < 100 ? 0x00 : 0x01;          /* detect.quiet / detect.active forever */
 if (h.drop_after_training && h.trained && t > 30000) return 0x00;
 if (t < 200) return 0x00;
 if (t < 900) return 0x02;
 if (t < 1500) return 0x04;
 if (t < 2500) return 0x07 + (uint32_t)((t - 1500) / 200);
 h.trained = 1;
 return 0x11;
}
static int link_up(void) { uint32_t s = ltssm(); return s >= 0x0d && s <= 0x15; }

static uint32_t ep_read(uint32_t off) {
 if (h.never_ready && off == 0) return 0xffff0001u;
 if (off == 0x80) return h.win;
 return h.ep[off / 4];
}
static void ep_write(uint32_t off, uint32_t v) {
 h.cfg_writes++;
 if (off >= 0x10 && off < 0x28) { unsigned i = (off - 0x10) / 4; h.ep[off / 4] = (v & h.bar_mask[i]) | (h.ep[off / 4] & ~h.bar_mask[i]); }
 else if (off == 0x04) { if (v >> 16) fault("write-1-to-clear status bits written", B2L_PCIE_CFG, off); h.ep[1] = (h.ep[1] & 0xffff0000u) | (v & 0x7); }
 else if (off == 0x80) h.win = v & 0xfffff000u;
 else if (off == 0xbc) { if (v >> 16) fault("link status bits written", B2L_PCIE_CFG, off); h.ep[0xbc / 4] = (h.ep[0xbc / 4] & 0xffff0000u) | (v & 0xffff); }
 else fault("unexpected endpoint register written", B2L_PCIE_CFG, off);
}
#define ATU(i, reg) h.atu[i][((reg) - DBI_ATU_CR1) / 4]
static int window_ok(void) {
 return (ATU(0, DBI_ATU_CR2) >> 31) && ATU(0, DBI_ATU_CR1) == 4 &&
  ATU(0, DBI_ATU_BASE_LO) == 0x14FFE000u && ATU(0, DBI_ATU_LIMIT) == 0x14FFFFFFu &&
  ATU(0, DBI_ATU_TARGET_LO) == 0x01000000u && (*R(B2L_PCIE_DBI, DBI_COMMAND) & 6) == 6;
}
static int memory_ok(void) {
 return (ATU(1, DBI_ATU_CR2) >> 31) && ATU(1, DBI_ATU_CR1) == 0 && ATU(1, DBI_ATU_BASE_LO) == 0x14000000u &&
  ATU(1, DBI_ATU_LIMIT) == 0x14FEFFFFu && ATU(1, DBI_ATU_TARGET_LO) == 0x14000000u && ATU(1, DBI_ATU_BASE_HI) == 0 &&
  ATU(1, DBI_ATU_TARGET_HI) == 0 && (*R(B2L_PCIE_DBI, DBI_COMMAND) & 6) == 6 && (h.ep[1] & 2);
}

/* ---- the chip behind the BARs ---- */
enum { C_CC, C_D11A, C_D11B, C_CR4, C_PCIE2, C_GCI, C_PMU, C_N };
static const struct { uint16_t id; uint8_t rev; uint32_t base, wrap; } chip_core[C_N] = {
 { 0x800, 63, 0x18000000, 0x18100000 }, { 0x812, 80, 0x18001000, 0x18101000 }, { 0x812, 80, 0x18002000, 0x18102000 },
 { 0x83e, 12, 0x18003000, 0x18103000 }, { 0x83c, 24, 0x18004000, 0x18104000 }, { 0x840, 11, 0x18010000, 0 },
 { 0x827, 31, 0x18012000, 0 },
};
#define EROM_AT 0x18110000u
#define RAM_BASE 0x170000u
#define RAM_SIZE 0x200000u
#define SHARED_AT (RAM_BASE + 0x1c0000u)
static uint32_t erom[96]; static unsigned erom_words;
static void erom_build(void) {
 unsigned n = 0;
 for (int i = 0; i < C_N; i++) {
  int master = i == C_D11A || i == C_D11B || i == C_CR4 || i == C_PCIE2, wrapped = chip_core[i].wrap != 0;
  erom[n++] = 0x4bf00000u | (uint32_t)chip_core[i].id << 8 | 1;
  erom[n++] = (uint32_t)chip_core[i].rev << 24 | (uint32_t)(wrapped && !master) << 19 | (uint32_t)(wrapped && master) << 14 | 1u << 9 | (uint32_t)master << 4 | 1;
  if (master) erom[n++] = (uint32_t)i << 8 | 3;
  if (i == C_CR4) {                     /* a 64-bit range with an explicit size before the registers */
   erom[n++] = 0x00000000u | 0x35 | 0x8; erom[n++] = 0x1; erom[n++] = 0x00200000u; }
  if (i == C_CC) { erom[n++] = 0x18000000u | 0x1 << 4 | 5; }   /* 8 KiB: taken */
  else erom[n++] = chip_core[i].base | 5;
  if (i == C_PCIE2) erom[n++] = 0x08000000u | 0x1 << 6 | 0x35, erom[n++] = 0x08000000u;   /* a bridge range with a size word */
  if (wrapped) erom[n++] = chip_core[i].wrap | (master ? 3u : 2u) << 6 | 5;
  if (i == C_GCI) erom[n++] = 0;        /* an empty word between cores */
 }
 erom[n++] = 0x4bf00000u | 0x135u << 8 | 1; erom[n++] = 0x01000001u;   /* a bridge without wrappers: not a core */
 erom[n++] = 0xf; erom_words = n; assert(n <= 96);
}
static void chip_cores_reset(void) {
 for (int i = 0; i < C_N; i++) { h.ioctl[i] = 1; h.resetctl[i] = i == C_D11A || i == C_D11B; }
 h.fw_running = h.fw_up = h.fw_good = 0; h.bankidx = 0; h.mailbox = 0x300; h.win = 0x18000000;
}
static void chip_power_on(void) {
 chip_cores_reset(); memset(h.tcm, 0, sizeof h.tcm); h.wdog_resets = 0;
 h.ep[1] = 0x00100000; h.ep[4] = 0x4; h.ep[5] = 0; h.ep[6] = 0x4; h.ep[7] = 0; h.ep[0xbc / 4] = 0x10110142;
}
static int arm_runs(void) { return !h.resetctl[C_CR4] && !(h.ioctl[C_CR4] & 0x20); }
/* The ARM has just been let go: would this firmware come up? */
static void fw_start(void) {
 uint32_t top = (RAM_BASE + RAM_SIZE) / 4, token = h.tcm[top - 1], words = token & 0xffff, nvram = top - sizeof fw_nvram / 4;
 h.fw_running = 1; h.fw_started_at = h.now_us;
 h.fw_good = words == sizeof fw_nvram / 4 - 1 && (token >> 16) == (~words & 0xffff) &&
  !memcmp(&h.tcm[nvram], fw_nvram, sizeof fw_nvram) && h.tcm[nvram - 1] == 0xfeedc0deu && h.tcm[nvram - 2] == 0x100 &&
  h.tcm[nvram - 3] != 0 && h.tcm[nvram - 3] != h.tcm[nvram - 4] &&
  !memcmp(&h.tcm[RAM_BASE / 4], fw_code, sizeof fw_code) && ((uint8_t *)&h.tcm[RAM_BASE / 4])[sizeof fw_code] == 0 &&
  h.tcm[0] == h.tcm[RAM_BASE / 4] && h.resetctl[C_D11A] && h.resetctl[C_D11B] && h.wdog_resets == 1;
}
static void fw_tick(void) {
 if (!h.fw_running || h.fw_up || !h.fw_good || h.fw_never || h.reg_on_cycles < h.fw_boots_from_cycle) return;
 if (h.now_us - h.fw_started_at < 420000) return;
 uint32_t *sh = &h.tcm[SHARED_AT / 4], console = SHARED_AT + 0x100, text = SHARED_AT + 0x200;
 static const char banner[] = "\nRTE (PCIE-MSG_BUF) 18.41.117 (model) on BCM4375 r5 @ 37.4/160.0/160.0MHz\r\nwl0: Broadcom BCM4375 802.11 Wireless Controller 18.41.117\n";
 memset(sh, 0, 0x400);
 sh[0] = 0x10110000u | (uint32_t)(h.ipc_version ? h.ipc_version : 7); sh[5] = console; sh[8] = 511u << 16; sh[9] = 0;
 sh[10] = SHARED_AT + 0x80; sh[11] = SHARED_AT + 0x84; sh[12] = SHARED_AT + 0x90; sh[20] = 0x8; sh[21] = 0;
 h.tcm[console / 4 + 2] = text; h.tcm[console / 4 + 3] = 0x400; h.tcm[console / 4 + 4] = sizeof banner - 1;
 memcpy(&h.tcm[text / 4], banner, sizeof banner - 1);
 h.tcm[(RAM_BASE + RAM_SIZE) / 4 - 1] = SHARED_AT; h.fw_up = 1;
}
static int bp_core(uint32_t page, int *wrapper) {
 for (int i = 0; i < C_N; i++) {
  if (chip_core[i].base == page) { *wrapper = 0; return i; }
  if (chip_core[i].wrap && chip_core[i].wrap == page) { *wrapper = 1; return i; }
 }
 return -1;
}
static int bar_ok(int b, uint32_t off, const char *what) {
 uint32_t at = b == B2L_PCIE_BAR0 ? 0x14800000u : 0x14000000u, limit = b == B2L_PCIE_BAR0 ? 0x1000u : 0x400000u;
 if (!link_up() || !memory_ok() || (h.ep[b == B2L_PCIE_BAR0 ? 4 : 6] & ~0xfu) != at || h.ep[b == B2L_PCIE_BAR0 ? 5 : 7] || off >= limit) {
  fault(what, b, off); return 0; }
 if (b == B2L_PCIE_BAR0 && h.wdog_resets && h.now_us - h.chip_reset_at < 50000) { fault("backplane touched during the chip reset", b, off); return 0; }
 return 1;
}
static uint32_t bar0_read(uint32_t off) {
 int wrapper, c; uint32_t addr = h.win + off;
 h.bar0_accesses++;
 if (!bar_ok(B2L_PCIE_BAR0, off, "BAR0 read without link, window, address or decoding")) return 0xffffffffu;
 if (addr >= EROM_AT && addr < EROM_AT + erom_words * 4) return erom[(addr - EROM_AT) / 4];
 if ((c = bp_core(h.win, &wrapper)) < 0) { fault("backplane read of an address no core has", B2L_PCIE_BAR0, addr); return 0xffffffffu; }
 if (wrapper) return off == 0x408 ? h.ioctl[c] : off == 0x800 ? h.resetctl[c] : 0;
 if (c == C_CC) return off == 0 ? 0x17054375u : off == 4 ? 0x10000000u : off == 0xac ? 0x40 : off == 0xfc ? EROM_AT : off == 0x1e0 ? 0x30000 : 0;
 if (c == C_PMU) return off == 0x604 ? 0x0000001fu : off == 0x608 ? 0x2a : 0;
 if (c == C_CR4) return off == 0x04 ? 0x13 : off == 0x40 ? h.bankidx : off == 0x44 ? (h.bankidx < 4 ? 0x3f : 0) : 0;
 if (c == C_PCIE2) return off == 0x48 ? h.mailbox : off == 0x120 ? h.cfg_addr : off == 0x124 ? (h.cfg_addr == 0x4e0 ? 0x16 : 0) : 0;
 return 0;
}
static void bar0_write(uint32_t off, uint32_t v) {
 int wrapper, c; uint32_t addr = h.win + off;
 h.bar0_accesses++;
 if (!bar_ok(B2L_PCIE_BAR0, off, "BAR0 write without link, window, address or decoding")) return;
 if ((c = bp_core(h.win, &wrapper)) < 0) { fault("backplane write to an address no core has", B2L_PCIE_BAR0, addr); return; }
 if (wrapper && off == 0x408) h.ioctl[c] = v;
 else if (wrapper && off == 0x800) {
  int ran = arm_runs(); h.resetctl[c] = v & 1;
  if (c == C_CR4 && (v & 1)) h.fw_running = h.fw_up = 0;
  if (c == C_CR4 && !ran && arm_runs()) fw_start();
 }
 else if (c == C_CC && off == 0x80) {
  if (v != 4) fault("unexpected watchdog value", B2L_PCIE_BAR0, addr);
  h.wdog_resets++; h.chip_reset_at = h.now_us; chip_cores_reset();
  if (h.wdog_clears_bars) { h.ep[4] = 4; h.ep[6] = 4; h.ep[1] &= ~7u; }
 }
 else if (c == C_CR4 && off == 0x40) h.bankidx = v;
 else if (c == C_PCIE2 && off == 0x48) h.mailbox &= ~v;
 else if (c == C_PCIE2 && off == 0x120) h.cfg_addr = v;
 else if (c == C_PCIE2 && off == 0x124 && h.cfg_addr == 0x4e0) h.cfg_4e0 = v;
 else fault("unexpected backplane register written", B2L_PCIE_BAR0, addr);
}
static int tcm_ok(uint32_t off) { return off < 4 || (off >= RAM_BASE && off < RAM_BASE + RAM_SIZE); }
static uint32_t bar2_read(uint32_t off) {
 h.bar2_accesses++;
 if (!bar_ok(B2L_PCIE_BAR2, off, "BAR2 read without link, window, address or decoding")) return 0xffffffffu;
 if (!tcm_ok(off)) { fault("read outside the chip's RAM", B2L_PCIE_BAR2, off); return 0xffffffffu; }
 fw_tick(); return h.tcm[off / 4];
}
static void bar2_write(uint32_t off, uint32_t v) {
 h.bar2_accesses++;
 if (!bar_ok(B2L_PCIE_BAR2, off, "BAR2 write without link, window, address or decoding")) return;
 if (!tcm_ok(off)) { fault("write outside the chip's RAM", B2L_PCIE_BAR2, off); return; }
 if (arm_runs()) { fault("RAM written while the ARM runs", B2L_PCIE_BAR2, off); return; }
 h.tcm[off / 4] = v;
}

static uint32_t rd(void *ctx, enum b2l_pcie_block b, uint32_t off) {
 (void)ctx;
 if (!clocked(b)) { fault("read of a block that does not answer", b, off); return 0xdeadbeef; }
 if (b == B2L_PCIE_ELBI && off == ELBI_LINK_STATE) return 0x100 | ltssm();
 if (b == B2L_PCIE_DBI) {
  if (!link_up() && !(*R(B2L_PCIE_PCS, PCS_RX_ELECIDLE) & 8)) fault("DBI read, link down, idle not masked", b, off);
  if (off == DBI_ATU_VIEWPORT && h.unroll_core) return 0xffffffffu;
  if (off >= DBI_ATU_CR1 && off <= DBI_ATU_TARGET_HI) return ATU(*R(b, DBI_ATU_VIEWPORT) & 1, off);
 }
 if (b == B2L_PCIE_BAR0) return bar0_read(off);
 if (b == B2L_PCIE_BAR2) return bar2_read(off);
 if (b == B2L_PCIE_CFG) {
  h.cfg_reads++;
  if (!link_up() || !window_ok()) { fault("configuration read with no link or window", b, off); return 0xffffffffu; }
  return off < 0x100 ? ep_read(off) : 0;
 }
 return *R(b, off);
}
static void wr(void *ctx, enum b2l_pcie_block b, uint32_t off, uint32_t v) {
 (void)ctx; h.writes++;
 if (!clocked(b)) { fault("write to a block that does not answer", b, off); return; }
 int was_on = reg_on();
 if (b == B2L_PCIE_CFG) { if (!link_up() || !window_ok()) fault("configuration write with no link or window", b, off); else ep_write(off, v); return; }
 if (b == B2L_PCIE_DBI) {
  if (!link_up() && !(*R(B2L_PCIE_PCS, PCS_RX_ELECIDLE) & 8)) fault("DBI write, link down, idle not masked", b, off);
  int ro = (off == DBI_CLASS_REV || off == 0x7c);     /* class, link capabilities */
  if (ro && !(*R(B2L_PCIE_DBI, DBI_MISC_CONTROL_1) & 1)) return;
  if (off == DBI_ATU_VIEWPORT && h.one_viewport) v = 0;
  if (off >= DBI_ATU_CR1 && off <= DBI_ATU_TARGET_HI) { ATU(*R(b, DBI_ATU_VIEWPORT) & 1, off) = v; return; }
 }
 if (b == B2L_PCIE_BAR0) { bar0_write(off, v); return; }
 if (b == B2L_PCIE_BAR2) { bar2_write(off, v); return; }
 if (h.gate_stuck && b == B2L_PCIE_CMU_FSYS1 && off == FSYS1_GATE_DBI) return;
 if (b == B2L_PCIE_ELBI && off == ELBI_PHY_GLOBAL_RESET && v == 0) h.cmn_written = h.trsv_written = h.common_reset_after_tables = 0;
 if (b == B2L_PCIE_ELBI && off == ELBI_PHY_COMMON_RESET && v == 0) h.common_reset_after_tables = h.cmn_written == 48 && h.trsv_written == 80;
 if (b == B2L_PCIE_ELBI && off == ELBI_SOFT_CORE_RESET) {
  if (v == 0) { h.core_reset_done = 0; memset(h.atu, 0, sizeof h.atu); *R(B2L_PCIE_DBI, DBI_ATU_VIEWPORT) = 0; *R(B2L_PCIE_DBI, DBI_BUSES) = 0; *R(B2L_PCIE_DBI, DBI_PORT_LINK) = 0x00070120; }
  else h.core_reset_done = 1;
 }
 if (b == B2L_PCIE_ELBI && off == ELBI_LTSSM_ENABLE && (v & 1) && !(*R(b, off) & 1)) { h.ltssm_since = h.now_us; h.tries_seen++; h.trained = 0; }
 if (b == B2L_PCIE_PMA && off < PMA(48)) { if (v == b2l_pcie_pma_cmn[off / 4]) h.cmn_written++; }
 if (b == B2L_PCIE_PMA && off >= PMA(0x30) && off < PMA(0x30 + 80)) { if (v == b2l_pcie_pma_trsv[off / 4 - 0x30]) h.trsv_written++; }
 *R(b, off) = v;
 if (!was_on && reg_on()) { h.reg_on_since = h.now_us; h.reg_on_cycles++; chip_power_on(); }
}
static uint32_t random32(void *ctx) { (void)ctx; h.rnd = h.rnd * 1664525u + 1013904223u; return h.rnd | 1; }
static void delay_us(void *ctx, uint32_t us) { (void)ctx; h.now_us += us; }
static void logf_(void *ctx, const char *fmt, ...) {
 (void)ctx; va_list ap; va_start(ap, fmt);
 int n = vsnprintf(h.log + h.log_len, sizeof h.log - h.log_len, fmt, ap); va_end(ap);
 assert(n > 0 && fmt[strlen(fmt) - 1] == '\n');
 h.log_len += (size_t)n; assert(h.log_len < sizeof h.log);
}
static const struct b2l_pcie_io io = { NULL, rd, wr, delay_us, logf_, random32, NULL, NULL };

/* The phone as the bootloader leaves it: PCIe clocks gated, PHY isolated,
 * pins at their reset function (input, pulled down), DWC reset values. */
static void power_on_reset(int gates_on) {
 memset(&h, 0, sizeof h);
 uint32_t g = gates_on ? 0x00200000u : 0;
 *R(B2L_PCIE_CMU_TOP, TOP_GATE_FSYS1_PCIE) = g;
 static const uint16_t pcie_gates[] = { FSYS1_GATE_REFCLK, FSYS1_GATE_DBI, FSYS1_GATE_PHY_APB, FSYS1_GATE_MSTR, FSYS1_GATE_CTRL_APB, FSYS1_GATE_PCS_APB, FSYS1_GATE_SLV, FSYS1_GATE_IA };
 for (unsigned i = 0; i < 8; i++) *R(B2L_PCIE_CMU_FSYS1, pcie_gates[i]) = g;
 *R(B2L_PCIE_CMU_FSYS1, FSYS1_GATE_GPIO) = 0x00200000u;      /* the SD card's pins live there */
 *R(B2L_PCIE_CMU_FSYS1, FSYS1_GATE_SYSREG) = 0x00200000u;
 *R(B2L_PCIE_CMU_PERIC0, PERIC0_GATE_GPIO) = 0x00200000u;
 *R(B2L_PCIE_GPIO_FSYS1, GPF2 + 8) = 0x111; *R(B2L_PCIE_GPIO_FSYS1, GPF2 + 12) = 0x222;
 *R(B2L_PCIE_GPIO_PERIC0, GPG0) = 0x00020000; *R(B2L_PCIE_GPIO_PERIC0, GPG0 + 4) = 0x10; *R(B2L_PCIE_GPIO_PERIC0, GPG0 + 8) = 0x11111111;
 *R(B2L_PCIE_PMA, PMA_CMN_PWR) = 0xc1; *R(B2L_PCIE_PMA, PMA_TRSV_PWR) = 0xfe;
 *R(B2L_PCIE_PCS, PCS_REFCLK_OUT0) = 0x40; *R(B2L_PCIE_PCS, PCS_REFCLK_OUT1) = 0x80;
 *R(B2L_PCIE_ELBI, ELBI_QCH_SEL) = 0xfff; *R(B2L_PCIE_ELBI, ELBI_SW_WAKE) = 2;
 /* root port: Samsung id, capabilities 0x40 PM -> 0x50 MSI -> 0x70 express */
 *R(B2L_PCIE_DBI, DBI_ID) = 0xa575144d; *R(B2L_PCIE_DBI, DBI_CAP_PTR) = 0x40;
 *R(B2L_PCIE_DBI, 0x40) = 0x5001; *R(B2L_PCIE_DBI, 0x50) = 0x7005; *R(B2L_PCIE_DBI, 0x70) = 0x00420010;
 *R(B2L_PCIE_DBI, 0x7c) = 0x0003fc12; *R(B2L_PCIE_DBI, 0x80) = 0x10110000; *R(B2L_PCIE_DBI, 0xa0) = 0x00010002;
 *R(B2L_PCIE_DBI, DBI_PORT_LINK) = 0x00070120;
 /* endpoint: BCM4375 as the phone reports it, 64-bit BARs of 64 KiB and 4 MiB */
 h.ep[0] = 0x447514e4; h.ep[1] = 0x00100000; h.ep[2] = 0x02800005; h.ep[3] = 0; h.ep[0x2c / 4] = 0x437514e4;
 h.ep[4] = 0x4; h.ep[6] = 0x4; h.bar_mask[0] = 0xffff0000u; h.bar_mask[1] = 0xffffffffu; h.bar_mask[2] = 0xffc00000u; h.bar_mask[3] = 0xffffffffu;
 h.ep[0x34 / 4] = 0x48; h.ep[0x48 / 4] = 0x5801; h.ep[0x58 / 4] = 0xac05; h.ep[0xac / 4] = 0x00020010;
 h.ep[0xb8 / 4] = 0x0046dc12; h.ep[0xbc / 4] = 0x10110142;
}

static const uint32_t gpf2_mask = 0xf0f, gpg0_mask = 0xf00000;
static void expect_powered_down(void) {
 /* our three pins as found; chip unpowered, PERST# not driven high; PHY isolated */
 assert((*R(B2L_PCIE_GPIO_FSYS1, GPF2) & gpf2_mask) == 0 && (*R(B2L_PCIE_GPIO_FSYS1, GPF2 + 8) & gpf2_mask) == 0x101);
 assert((*R(B2L_PCIE_GPIO_FSYS1, GPF2 + 12) & gpf2_mask) == 0x202 && !(*R(B2L_PCIE_GPIO_FSYS1, GPF2 + 4) & 5));
 assert((*R(B2L_PCIE_GPIO_PERIC0, GPG0) & gpg0_mask) == 0 && (*R(B2L_PCIE_GPIO_PERIC0, GPG0 + 8) & gpg0_mask) == 0x100000);
 assert(!(*R(B2L_PCIE_GPIO_PERIC0, GPG0 + 4) & 0x20) && !reg_on() && !perst_released() && !iso_released());
 /* neighbours untouched: gpg0-4 function and level, gpf2-1 */
 assert((*R(B2L_PCIE_GPIO_PERIC0, GPG0) & 0xf0000) == 0x20000 && (*R(B2L_PCIE_GPIO_PERIC0, GPG0 + 4) & 0x10));
 assert((*R(B2L_PCIE_GPIO_FSYS1, GPF2 + 8) & 0xf0) == 0x10 && (*R(B2L_PCIE_GPIO_FSYS1, GPF2 + 12) & 0xf0) == 0x20);
 assert(!(*R(B2L_PCIE_ELBI, ELBI_LTSSM_ENABLE) & 1));
 assert(*R(B2L_PCIE_PMA, PMA_CMN_PWR) == 0xc1 && *R(B2L_PCIE_PMA, PMA_TRSV_PWR) == 0xfe);
}
#define NO_FAULT() do { if (h.faults) { fprintf(stderr, "fault: %s\n%s", h.fault, h.log); } assert(h.faults == 0); } while (0)

static void make_firmware(void) {
 for (unsigned i = 0; i < sizeof fw_code; i++) fw_code[i] = (uint8_t)(i * 7 + (i >> 8) + 1);
 fw_code[0x6c] = 0xfa;                                /* no RAM size magic */
 /* settings, NUL padding, then the length word: words below it, and their complement */
 unsigned n = (unsigned)snprintf((char *)fw_nvram, sizeof fw_nvram, "boardrev=0x1300%cboardtype=0x08a8%cccode=0", 0, 0) + 1;
 assert(n < sizeof fw_nvram - 4); memset(fw_nvram + n, 0, sizeof fw_nvram - n);
 uint32_t words = sizeof fw_nvram / 4 - 1, token = (~words << 16) | words; memcpy(fw_nvram + sizeof fw_nvram - 4, &token, 4);
}

int main(void) {
 struct b2l_pcie_result r;
 erom_build(); make_firmware();

 /* Stage 0 and 1 write nothing; stage 1 never touches a gated block. */
 for (int gates = 0; gates <= 1; gates++) for (unsigned stage = 0; stage <= 1; stage++) {
  power_on_reset(gates); b2l_pcie_run(&io, stage, NULL, &r);
  NO_FAULT(); assert(h.writes == 0 && r.writes == 0 && h.now_us == 0 && !r.fail && !r.link);
  assert((h.log_len != 0) == (stage == 1));
  if (stage) assert(strstr(h.log, "as found: clocks") && strstr(h.log, "controller not read") && strstr(h.log, "gpg0 con=0x20000"));
 }

 /* Stage 2 from the bootloader's state: link, identity, BARs, then all off. */
 for (int gates = 0; gates <= 1; gates++) {
  power_on_reset(gates); b2l_pcie_run(&io, 2, NULL, &r);
  NO_FAULT();
  assert(!r.fail && r.link && !r.link_left_up && r.tries == 1 && r.rc_id == 0xa575144d);
  assert(r.vendor == 0x14e4 && r.device == 0x4475 && r.class_rev == 0x02800005 && r.subsystem == 0x437514e4);
  assert(r.speed == 1 && r.width == 1 && r.ltssm == 0x11);
  assert(r.bar[0] == 4 && r.bar_size[0] == 0x10000 && r.bar[2] == 4 && r.bar_size[2] == 0x400000 && r.bar_size[4] == 0 && r.bar_size[1] == 0);
  assert(h.ep[4] == 4 && h.ep[5] == 0 && h.ep[6] == 4 && h.ep[7] == 0 && h.ep[1] == 0x00100000);   /* BARs put back, decoding off */
  assert(h.reg_on_cycles == 1 && h.tries_seen == 1 && r.writes == (uint32_t)h.writes);
  expect_powered_down();
  assert(h.now_us < 600000);
  /* root port as programmed: Gen1 target and capability, class bridge, read-only lock back on */
  assert((*R(B2L_PCIE_DBI, 0x7c) & 0xf) == 1 && !(*R(B2L_PCIE_DBI, 0x7c) & (1u << 10)) && ((*R(B2L_PCIE_DBI, 0x7c) >> 15) & 7) == 7);
  assert((*R(B2L_PCIE_DBI, 0xa0) & 0xf) == 1 && (*R(B2L_PCIE_DBI, DBI_CLASS_REV) >> 16) == 0x0604 && !(*R(B2L_PCIE_DBI, DBI_MISC_CONTROL_1) & 1));
  assert(*R(B2L_PCIE_DBI, DBI_AUX_CLK_FREQ) == 0x1a && *R(B2L_PCIE_DBI, DBI_L1_SUBSTATES) == 0xea);
  /* no interrupt source left enabled, idle masking off again */
  assert(*R(B2L_PCIE_ELBI, ELBI_IRQ_EN_PULSE) == 0 && *R(B2L_PCIE_ELBI, ELBI_IRQ_EN_LEVEL) == 0 && *R(B2L_PCIE_ELBI, ELBI_IRQ_EN_SPECIAL) == 0);
  assert(!(*R(B2L_PCIE_PCS, PCS_RX_ELECIDLE) & 8) && !(*R(B2L_PCIE_ELBI, ELBI_QCH_SEL) & 0xfff));
  assert(strstr(h.log, "endpoint 14e4:4475 class 0x028000") && strstr(h.log, "bar0 mem64 value 0x0000000000000004 size 0x10000"));
  assert(strstr(h.log, "bar2 mem64 value 0x0000000000000004 size 0x400000") && strstr(h.log, "training try 1: link up, ltssm 0x11 (L0), path 00>02>04>07>"));
  assert(strstr(h.log, "endpoint cap 0x10 at 0xac: link 1 lanes speed 1") && strstr(h.log, "powered down: clocks"));
  /* a second run on the same boot works the same way */
  h.log_len = 0; h.writes = 0; b2l_pcie_run(&io, 2, NULL, &r); NO_FAULT();
  assert(!r.fail && r.device == 0x4475 && h.reg_on_cycles == 2); expect_powered_down();
 }

 /* Stage 3 leaves the link up and the chip powered, with decoding still off. */
 power_on_reset(0); b2l_pcie_run(&io, 3, NULL, &r); NO_FAULT();
 assert(!r.fail && r.link && r.link_left_up && reg_on() && perst_released() && iso_released() && link_up() && h.ep[1] == 0x00100000);
 assert(strstr(h.log, "link left up") && !strstr(h.log, "powered down"));

 /* No chip (or no power to it): three bounded tries, no configuration access, all off. */
 power_on_reset(0); h.no_chip = 1; b2l_pcie_run(&io, 2, NULL, &r); NO_FAULT();
 assert(r.fail && !strcmp(r.fail, "the link did not train") && !r.link && r.tries == 3 && h.tries_seen == 3 && h.cfg_reads == 0 && h.cfg_writes == 0);
 assert(r.vendor == 0 && r.ltssm == 0x01 && h.now_us < 1000000 && strstr(h.log, "training try 3: NO LINK, ltssm 0x1 (detect.active), path 00>01"));
 expect_powered_down();
 /* ... and stage 3 does not leave a dead link powered. */
 power_on_reset(0); h.no_chip = 1; b2l_pcie_run(&io, 3, NULL, &r); NO_FAULT(); assert(r.fail && !r.link_left_up); expect_powered_down();

 /* The link that needs the second attempt (a full re-init with PERST# pulsed). */
 power_on_reset(0); h.link_on_try = 2; b2l_pcie_run(&io, 2, NULL, &r); NO_FAULT();
 assert(!r.fail && r.tries == 2 && r.device == 0x4475); expect_powered_down();

 /* The link that drops before the first configuration read: no read is made. */
 power_on_reset(0); h.drop_after_training = 1; b2l_pcie_run(&io, 2, NULL, &r); NO_FAULT();
 assert(r.fail && !strcmp(r.fail, "the link dropped after training") && h.cfg_reads == 0 && !r.link); expect_powered_down();

 /* An endpoint that only ever answers "retry": bounded, reported, all off. */
 power_on_reset(0); h.never_ready = 1; b2l_pcie_run(&io, 2, NULL, &r); NO_FAULT();
 assert(r.fail && !strcmp(r.fail, "the endpoint did not answer") && h.cfg_reads == 20 && h.cfg_writes == 0 && h.now_us < 1000000); expect_powered_down();

 /* A core without viewport registers: refused before any configuration read. */
 power_on_reset(0); h.unroll_core = 1; b2l_pcie_run(&io, 2, NULL, &r); NO_FAULT();
 assert(r.fail && !strcmp(r.fail, "the configuration window did not enable") && h.cfg_reads == 0); expect_powered_down();

 /* A clock gate that will not turn on: stop before any pin or controller access. */
 power_on_reset(0); h.gate_stuck = 1; b2l_pcie_run(&io, 2, NULL, &r); NO_FAULT();
 assert(r.fail && !strcmp(r.fail, "a clock gate did not turn on") && !reg_on() && h.reg_on_cycles == 0);
 assert(*R(B2L_PCIE_GPIO_PERIC0, GPG0) == 0x00020000 && *R(B2L_PCIE_GPIO_FSYS1, GPF2) == 0 && !iso_released());

 /* Stage 4: memory window, BARs, chip identity and the core table; nothing reset; all off afterwards. Twice. */
 power_on_reset(0);
 for (int pass = 0; pass < 2; pass++) {
  h.log_len = 0; h.writes = 0; b2l_pcie_run(&io, 4, &fw, &r); NO_FAULT();
  assert(!r.fail && r.link && !r.link_left_up && r.boots == 1 && r.chip == 0x4375 && r.chip_rev == 5 && r.cores == C_N);
  assert(r.ram_base == RAM_BASE && r.ram_size == RAM_SIZE && h.wdog_resets == 0 && h.bar2_accesses == 0 && r.shared == 0);
  assert(h.ioctl[C_CR4] == 1 && !h.resetctl[C_CR4] && r.writes == (uint32_t)h.writes);
  assert(*R(B2L_PCIE_DBI, DBI_MEMORY_RANGE) == 0x14f01400 && *R(B2L_PCIE_DBI, DBI_ATU_VIEWPORT) == 0);
  assert(strstr(h.log, "memory window: viewport 1 on, base 0x14000000 limit 0x14feffff"));
  assert(strstr(h.log, "bar0 at 0x14800000 (reads 0x14800004), bar2 at 0x14000000 (reads 0x14000004), command 0x0006"));
  assert(strstr(h.log, "first BAR0 access") && strstr(h.log, "chip id 0x17054375: BCM4375 rev 5 package 0, backplane type 1"));
  assert(strstr(h.log, "core 0: 0x800 chipcommon rev 63 base 0x18000000 wrapper 0x18100000"));
  assert(strstr(h.log, "core 3: 0x83e arm-cr4 rev 12 base 0x18003000 wrapper 0x18103000"));
  assert(strstr(h.log, "core 4: 0x83c pcie2 rev 24 base 0x18004000 wrapper 0x18104000"));
  assert(strstr(h.log, "core 6: 0x827 pmu rev 31 base 0x18012000 wrapper 0x00000000"));
  assert(strstr(h.log, "RAM 0x200000 bytes at 0x170000") && strstr(h.log, "powered down: clocks") && !strstr(h.log, "first BAR2"));
  expect_powered_down(); assert(h.now_us < (uint64_t)(pass + 1) * 700000);
 }

 /* Stage 5: the firmware is loaded, comes up on the first try and its shared structure is read; left up. */
 power_on_reset(0); b2l_pcie_run(&io, 5, &fw, &r); NO_FAULT();
 assert(!r.fail && r.link && r.link_left_up && r.boots == 1 && h.reg_on_cycles == 1 && h.wdog_resets == 1 && h.fw_up);
 assert(r.shared == SHARED_AT && r.shared_flags == 0x10110007 && r.chip == 0x4375 && r.ram_size == RAM_SIZE);
 assert(reg_on() && perst_released() && link_up() && arm_runs() && h.resetctl[C_D11A] && h.mailbox == 0);
 assert(h.tcm[0] == h.tcm[RAM_BASE / 4] && h.ep[0xbc / 4] == 0x10110142 && h.now_us < 3000000);
 assert(strstr(h.log, "chip reset by its watchdog; endpoint back, pcie2 rev 24 mailbox 0x300"));
 assert(strstr(h.log, "first BAR2 access: RAM at 0x170000 reads 0x00000000"));
 assert(strstr(h.log, "firmware at 0x170000 and NVRAM at 0x36fe3c verified, seed at 0x36fd34; last word 0xff8f0070; releasing the ARM"));
 assert(strstr(h.log, "firmware up after 450 ms: last word of RAM 0xff8f0070 -> 0x00330000"));
 assert(strstr(h.log, "shared structure at 0x00330000: flags 0x10110007, IPC version 7, DMA indices (2-byte), host-ready doorbell 1"));
 assert(strstr(h.log, "shared: max rx buffers 511,") && strstr(h.log, "fw: RTE (PCIE-MSG_BUF) 18.41.117 (model) on BCM4375"));
 assert(strstr(h.log, "fw: wl0: Broadcom BCM4375") && strstr(h.log, "link left up, firmware running") && !strstr(h.log, "powered down"));
 assert(h.cfg_4e0 == 0x16);
 /* ... and from there: powered down with the pins as found, then the whole of stage 5 once more. */
 { struct b2l_pcie_result off; b2l_pcie_off(&io, &r, &off); NO_FAULT(); expect_powered_down(); assert(strstr(h.log, "powered down: clocks"));
   h.log_len = 0; b2l_pcie_run(&io, 5, &fw, &r); NO_FAULT(); assert(!r.fail && r.link_left_up && r.shared == SHARED_AT && h.reg_on_cycles == 2); }

 /* A cold chip that misses its first window: one full power cycle, then up. */
 power_on_reset(0); h.fw_boots_from_cycle = 2; b2l_pcie_run(&io, 5, &fw, &r); NO_FAULT();
 assert(!r.fail && r.link_left_up && r.boots == 2 && h.reg_on_cycles == 2 && r.shared == SHARED_AT && h.now_us < 10000000);
 assert(strstr(h.log, "FIRMWARE NOT UP after 5000 ms: arm-cr4 ioctl 0x1 iost 0x0 reset 0x0"));
 assert(strstr(h.log, "boot 1: the firmware did not come up; powering the chip off for one more try"));

 /* A firmware that never comes up: two tries, then everything off. */
 power_on_reset(0); h.fw_never = 1; b2l_pcie_run(&io, 5, &fw, &r); NO_FAULT();
 assert(r.fail && !strcmp(r.fail, "the firmware did not come up") && r.boots == 2 && !r.link_left_up && h.now_us < 16000000);
 expect_powered_down();

 /* No firmware in the image: said before any core is touched, all off. */
 power_on_reset(0); b2l_pcie_run(&io, 5, NULL, &r); NO_FAULT();
 assert(r.fail && strstr(r.fail, "no firmware in this boot image") && h.wdog_resets == 0 && h.bar2_accesses == 0 && r.chip == 0x4375);
 expect_powered_down();
 { struct b2l_wifi_fw odd = fw; odd.nvram_bytes -= 2; power_on_reset(0); b2l_pcie_run(&io, 5, &odd, &r); NO_FAULT();
   assert(r.fail && strstr(r.fail, "no firmware") && h.bar2_accesses == 0); expect_powered_down(); }

 /* A chip reset that also clears the BARs and the command register: put back before BAR0 is used again. */
 power_on_reset(0); h.wdog_clears_bars = 1; b2l_pcie_run(&io, 5, &fw, &r); NO_FAULT();
 assert(!r.fail && r.link_left_up && strstr(h.log, "the chip reset cleared the BARs or the command register"));

 /* The link dies while the firmware starts: seen in the link state, no access over it, all off. */
 power_on_reset(0); h.drop_in_fw_wait = 1; b2l_pcie_run(&io, 5, &fw, &r); NO_FAULT();
 assert(r.fail && !strcmp(r.fail, "the link dropped while the firmware started") && !r.link && !r.link_left_up && r.boots == 1);
 assert(strstr(h.log, "LINK DOWN before a look at the firmware's marker")); expect_powered_down();

 /* A firmware of an IPC version we do not speak: reported, all off. */
 power_on_reset(0); h.ipc_version = 4; b2l_pcie_run(&io, 5, &fw, &r); NO_FAULT();
 assert(r.fail && !strcmp(r.fail, "the firmware speaks an IPC version outside 5..7") && (r.shared_flags & 0xff) == 4 && r.boots == 1);
 expect_powered_down();

 /* A root port with one viewport only: no BAR is ever touched. */
 power_on_reset(0); h.one_viewport = 1; b2l_pcie_run(&io, 4, &fw, &r); NO_FAULT();
 assert(r.fail && !strcmp(r.fail, "the memory window did not enable") && h.bar0_accesses == 0 && h.ep[4] == 4); expect_powered_down();

 /* A firmware image too large for the RAM is refused before BAR2. */
 { static uint8_t big[RAM_SIZE]; struct b2l_wifi_fw huge = { big, fw_nvram, sizeof big, sizeof fw_nvram, NULL, 0 };
   power_on_reset(0); b2l_pcie_run(&io, 5, &huge, &r); NO_FAULT();
   assert(r.fail && !strcmp(r.fail, "firmware and NVRAM do not fit the RAM") && h.bar2_accesses == 0); expect_powered_down(); }

 /* Stages 2 and 3 never touch a BAR. */
 power_on_reset(0); b2l_pcie_run(&io, 3, &fw, &r); NO_FAULT(); assert(h.bar0_accesses == 0 && h.bar2_accesses == 0 && h.ep[1] == 0x00100000);

 /* The model itself: a block behind a gated clock faults, so the checks above mean something. */
 power_on_reset(0); (void)rd(NULL, B2L_PCIE_ELBI, ELBI_LINK_STATE); assert(h.faults == 1);
 power_on_reset(1); *R(B2L_PCIE_PMU, PMU_PCIE_PHY_CONTROL) = 1; (void)rd(NULL, B2L_PCIE_DBI, 0); assert(h.faults == 1);
 power_on_reset(1); *R(B2L_PCIE_PMU, PMU_PCIE_PHY_CONTROL) = 1; (void)rd(NULL, B2L_PCIE_CFG, 0); assert(h.faults == 1);

 /* ... and so does a BAR without decoding, and RAM written under a running ARM. */
 power_on_reset(0); b2l_pcie_run(&io, 5, &fw, &r); NO_FAULT();
 bar2_write(RAM_BASE, 0); assert(h.faults == 1); h.faults = 0; h.ep[1] &= ~2u; (void)bar0_read(0); assert(h.faults == 1);

 puts("pcie: ok");
 return 0;
}
'''

def test_pcie():
    with tempfile.TemporaryDirectory() as tmp:
        src = Path(tmp) / 'pcie_test.c'; exe = Path(tmp) / 'pcie_test'
        src.write_text(TEST)
        subprocess.run(['cc', '-std=c11', '-Wall', '-Wextra', '-Werror', '-g', '-fsanitize=address,undefined',
                        '-I', str(ROOT / 'common/wifi'), '-I', str(ROOT / 'common/boot'), str(src), '-o', str(exe)], check=True)
        out = subprocess.run([str(exe)], check=True, capture_output=True, text=True).stdout
        assert out.strip() == 'pcie: ok', out

def test_header_is_cxx_clean():
    """The kernel includes the header from C++."""
    with tempfile.TemporaryDirectory() as tmp:
        src = Path(tmp) / 'pcie_cxx.cpp'
        src.write_text('#include "b2l_pcie.h"\nint main() { struct b2l_pcie_result r; (void)r; (void)&b2l_pcie_run; return 0; }\n')
        subprocess.run(['c++', '-std=gnu++20', '-Wall', '-Wextra', '-Werror', '-Wno-unused-function', '-pedantic-errors', '-fsyntax-only',
                        '-I', str(ROOT / 'common/wifi'), '-I', str(ROOT / 'common/boot'), str(src)], check=True)

def test_wired_into_the_kernel():
    files = (ROOT / 'patches/0072-b2l-wifi-pcie.patch').read_text()
    assert '+iokit/Kernel/arm/B2LWifi.cpp optional iokitcpp b2l' in files
    prepare = (ROOT / 'scripts/prepare-xnu.sh').read_text()
    assert '0072-b2l-wifi-pcie.patch' in prepare and 'common/wifi/' in prepare
    glue = (ROOT / 'xnu-overlay/iokit/Kernel/arm/B2LWifi.cpp').read_text()
    assert '#define B2L_WIFI_DEFAULT_STAGE 2' in glue and 'b2l,wifi-firmware' in glue and 'PE_parse_boot_argn("b2l_wifi"' in glue
    assert 'b2l_wifi_start();' in (ROOT / 'xnu-overlay/iokit/Kernel/arm/B2LPlatformExpert.cpp').read_text()

if __name__ == '__main__':
    test_pcie(); test_header_is_cxx_clean(); test_wired_into_the_kernel(); print('ok')
