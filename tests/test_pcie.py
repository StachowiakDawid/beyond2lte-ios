#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause
"""Run common/wifi/b2l_pcie.h against a model of the Exynos 9820's GEN2 PCIe
controller, its clocks, pins and PHY, with a BCM4375 behind the link. The
model is strict where the hardware punishes mistakes: a block read with its
clock gated, the DBI touched with the link down and electrical idle not
masked, a configuration read without a trained link or an enabled window.
Each of those is counted as a fault, and no test tolerates one."""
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
 char log[16384]; size_t log_len;
} h;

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
 case B2L_PCIE_CFG: return gate(B2L_PCIE_CMU_FSYS1, FSYS1_GATE_SLV) && gate(B2L_PCIE_CMU_FSYS1, FSYS1_GATE_MSTR);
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
 return h.ep[off / 4];
}
static void ep_write(uint32_t off, uint32_t v) {
 h.cfg_writes++;
 if (off >= 0x10 && off < 0x28) { unsigned i = (off - 0x10) / 4; h.ep[off / 4] = (v & h.bar_mask[i]) | (h.ep[off / 4] & ~h.bar_mask[i]); }
 else fault("endpoint register other than a BAR written", B2L_PCIE_CFG, off);
}
static int window_ok(void) {
 return (*R(B2L_PCIE_DBI, DBI_ATU_CR2) >> 31) && *R(B2L_PCIE_DBI, DBI_ATU_CR1) == 4 &&
  *R(B2L_PCIE_DBI, DBI_ATU_BASE_LO) == 0x14FFE000u && *R(B2L_PCIE_DBI, DBI_ATU_LIMIT) == 0x14FFFFFFu &&
  *R(B2L_PCIE_DBI, DBI_ATU_TARGET_LO) == 0x01000000u && (*R(B2L_PCIE_DBI, DBI_COMMAND) & 6) == 6;
}

static uint32_t rd(void *ctx, enum b2l_pcie_block b, uint32_t off) {
 (void)ctx;
 if (!clocked(b)) { fault("read of a block that does not answer", b, off); return 0xdeadbeef; }
 if (b == B2L_PCIE_ELBI && off == ELBI_LINK_STATE) return 0x100 | ltssm();
 if (b == B2L_PCIE_DBI) {
  if (!link_up() && !(*R(B2L_PCIE_PCS, PCS_RX_ELECIDLE) & 8)) fault("DBI read, link down, idle not masked", b, off);
  if (off == DBI_ATU_VIEWPORT && h.unroll_core) return 0xffffffffu;
 }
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
 }
 if (h.gate_stuck && b == B2L_PCIE_CMU_FSYS1 && off == FSYS1_GATE_DBI) return;
 if (b == B2L_PCIE_ELBI && off == ELBI_PHY_GLOBAL_RESET && v == 0) h.cmn_written = h.trsv_written = h.common_reset_after_tables = 0;
 if (b == B2L_PCIE_ELBI && off == ELBI_PHY_COMMON_RESET && v == 0) h.common_reset_after_tables = h.cmn_written == 48 && h.trsv_written == 80;
 if (b == B2L_PCIE_ELBI && off == ELBI_SOFT_CORE_RESET) {
  if (v == 0) { h.core_reset_done = 0; memset(&h.reg[B2L_PCIE_DBI][0x900 / 4], 0, 0x20); *R(B2L_PCIE_DBI, DBI_BUSES) = 0; *R(B2L_PCIE_DBI, DBI_PORT_LINK) = 0x00070120; }
  else h.core_reset_done = 1;
 }
 if (b == B2L_PCIE_ELBI && off == ELBI_LTSSM_ENABLE && (v & 1) && !(*R(b, off) & 1)) { h.ltssm_since = h.now_us; h.tries_seen++; h.trained = 0; }
 if (b == B2L_PCIE_PMA && off < PMA(48)) { if (v == b2l_pcie_pma_cmn[off / 4]) h.cmn_written++; }
 if (b == B2L_PCIE_PMA && off >= PMA(0x30) && off < PMA(0x30 + 80)) { if (v == b2l_pcie_pma_trsv[off / 4 - 0x30]) h.trsv_written++; }
 *R(b, off) = v;
 if (!was_on && reg_on()) { h.reg_on_since = h.now_us; h.reg_on_cycles++; }
}
static void delay_us(void *ctx, uint32_t us) { (void)ctx; h.now_us += us; }
static void logf_(void *ctx, const char *fmt, ...) {
 (void)ctx; va_list ap; va_start(ap, fmt);
 int n = vsnprintf(h.log + h.log_len, sizeof h.log - h.log_len, fmt, ap); va_end(ap);
 assert(n > 0 && fmt[strlen(fmt) - 1] == '\n');
 h.log_len += (size_t)n; assert(h.log_len < sizeof h.log);
}
static const struct b2l_pcie_io io = { NULL, rd, wr, delay_us, logf_ };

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
 /* endpoint: BCM4375, 64-bit BARs of 32 KiB and 8 MiB */
 h.ep[0] = 0x447514e4; h.ep[1] = 0x00100000; h.ep[2] = 0x02800004; h.ep[3] = 0; h.ep[0x2c / 4] = 0x447514e4;
 h.ep[4] = 0x4; h.ep[6] = 0x4; h.bar_mask[0] = 0xffff8000u; h.bar_mask[1] = 0xffffffffu; h.bar_mask[2] = 0xff800000u; h.bar_mask[3] = 0xffffffffu;
 h.ep[0x34 / 4] = 0x48; h.ep[0x48 / 4] = 0x5801; h.ep[0x58 / 4] = 0xac05; h.ep[0xac / 4] = 0x00020010;
 h.ep[0xb8 / 4] = 0x0046dc12; h.ep[0xbc / 4] = 0x10110000;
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

int main(void) {
 struct b2l_pcie_result r;

 /* Stage 0 and 1 write nothing; stage 1 never touches a gated block. */
 for (int gates = 0; gates <= 1; gates++) for (unsigned stage = 0; stage <= 1; stage++) {
  power_on_reset(gates); b2l_pcie_run(&io, stage, &r);
  NO_FAULT(); assert(h.writes == 0 && r.writes == 0 && h.now_us == 0 && !r.fail && !r.link);
  assert((h.log_len != 0) == (stage == 1));
  if (stage) assert(strstr(h.log, "as found: clocks") && strstr(h.log, "controller not read") && strstr(h.log, "gpg0 con=0x20000"));
 }

 /* Stage 2 from the bootloader's state: link, identity, BARs, then all off. */
 for (int gates = 0; gates <= 1; gates++) {
  power_on_reset(gates); b2l_pcie_run(&io, 2, &r);
  NO_FAULT();
  assert(!r.fail && r.link && !r.link_left_up && r.tries == 1 && r.rc_id == 0xa575144d);
  assert(r.vendor == 0x14e4 && r.device == 0x4475 && r.class_rev == 0x02800004 && r.subsystem == 0x447514e4);
  assert(r.speed == 1 && r.width == 1 && r.ltssm == 0x11);
  assert(r.bar[0] == 4 && r.bar_size[0] == 0x8000 && r.bar[2] == 4 && r.bar_size[2] == 0x800000 && r.bar_size[4] == 0 && r.bar_size[1] == 0);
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
  assert(strstr(h.log, "endpoint 14e4:4475 class 0x028000") && strstr(h.log, "bar0 mem64 value 0x0000000000000004 size 0x8000"));
  assert(strstr(h.log, "bar2 mem64 value 0x0000000000000004 size 0x800000") && strstr(h.log, "training try 1: link up, ltssm 0x11 (L0), path 00>02>04>07>"));
  assert(strstr(h.log, "endpoint cap 0x10 at 0xac: link 1 lanes speed 1") && strstr(h.log, "powered down: clocks"));
  /* a second run on the same boot works the same way */
  h.log_len = 0; h.writes = 0; b2l_pcie_run(&io, 2, &r); NO_FAULT();
  assert(!r.fail && r.device == 0x4475 && h.reg_on_cycles == 2); expect_powered_down();
 }

 /* Stage 3 leaves the link up and the chip powered, with decoding still off. */
 power_on_reset(0); b2l_pcie_run(&io, 3, &r); NO_FAULT();
 assert(!r.fail && r.link && r.link_left_up && reg_on() && perst_released() && iso_released() && link_up() && h.ep[1] == 0x00100000);
 assert(strstr(h.log, "link left up") && !strstr(h.log, "powered down"));

 /* No chip (or no power to it): three bounded tries, no configuration access, all off. */
 power_on_reset(0); h.no_chip = 1; b2l_pcie_run(&io, 2, &r); NO_FAULT();
 assert(r.fail && !strcmp(r.fail, "the link did not train") && !r.link && r.tries == 3 && h.tries_seen == 3 && h.cfg_reads == 0 && h.cfg_writes == 0);
 assert(r.vendor == 0 && r.ltssm == 0x01 && h.now_us < 1000000 && strstr(h.log, "training try 3: NO LINK, ltssm 0x1 (detect.active), path 00>01"));
 expect_powered_down();
 /* ... and stage 3 does not leave a dead link powered. */
 power_on_reset(0); h.no_chip = 1; b2l_pcie_run(&io, 3, &r); NO_FAULT(); assert(r.fail && !r.link_left_up); expect_powered_down();

 /* The link that needs the second attempt (a full re-init with PERST# pulsed). */
 power_on_reset(0); h.link_on_try = 2; b2l_pcie_run(&io, 2, &r); NO_FAULT();
 assert(!r.fail && r.tries == 2 && r.device == 0x4475); expect_powered_down();

 /* The link that drops before the first configuration read: no read is made. */
 power_on_reset(0); h.drop_after_training = 1; b2l_pcie_run(&io, 2, &r); NO_FAULT();
 assert(r.fail && !strcmp(r.fail, "the link dropped after training") && h.cfg_reads == 0 && !r.link); expect_powered_down();

 /* An endpoint that only ever answers "retry": bounded, reported, all off. */
 power_on_reset(0); h.never_ready = 1; b2l_pcie_run(&io, 2, &r); NO_FAULT();
 assert(r.fail && !strcmp(r.fail, "the endpoint did not answer") && h.cfg_reads == 20 && h.cfg_writes == 0 && h.now_us < 1000000); expect_powered_down();

 /* A core without viewport registers: refused before any configuration read. */
 power_on_reset(0); h.unroll_core = 1; b2l_pcie_run(&io, 2, &r); NO_FAULT();
 assert(r.fail && !strcmp(r.fail, "the configuration window did not enable") && h.cfg_reads == 0); expect_powered_down();

 /* A clock gate that will not turn on: stop before any pin or controller access. */
 power_on_reset(0); h.gate_stuck = 1; b2l_pcie_run(&io, 2, &r); NO_FAULT();
 assert(r.fail && !strcmp(r.fail, "a clock gate did not turn on") && !reg_on() && h.reg_on_cycles == 0);
 assert(*R(B2L_PCIE_GPIO_PERIC0, GPG0) == 0x00020000 && *R(B2L_PCIE_GPIO_FSYS1, GPF2) == 0 && !iso_released());

 /* The model itself: a block behind a gated clock faults, so the checks above mean something. */
 power_on_reset(0); (void)rd(NULL, B2L_PCIE_ELBI, ELBI_LINK_STATE); assert(h.faults == 1);
 power_on_reset(1); *R(B2L_PCIE_PMU, PMU_PCIE_PHY_CONTROL) = 1; (void)rd(NULL, B2L_PCIE_DBI, 0); assert(h.faults == 1);
 power_on_reset(1); *R(B2L_PCIE_PMU, PMU_PCIE_PHY_CONTROL) = 1; (void)rd(NULL, B2L_PCIE_CFG, 0); assert(h.faults == 1);

 puts("pcie: ok");
 return 0;
}
'''

def test_pcie():
    with tempfile.TemporaryDirectory() as tmp:
        src = Path(tmp) / 'pcie_test.c'; exe = Path(tmp) / 'pcie_test'
        src.write_text(TEST)
        subprocess.run(['cc', '-std=c11', '-Wall', '-Wextra', '-Werror', '-g', '-fsanitize=address,undefined',
                        '-I', str(ROOT / 'common/wifi'), str(src), '-o', str(exe)], check=True)
        out = subprocess.run([str(exe)], check=True, capture_output=True, text=True).stdout
        assert out.strip() == 'pcie: ok', out

def test_header_is_cxx_clean():
    """The kernel includes the header from C++."""
    with tempfile.TemporaryDirectory() as tmp:
        src = Path(tmp) / 'pcie_cxx.cpp'
        src.write_text('#include "b2l_pcie.h"\nint main() { struct b2l_pcie_result r; (void)r; (void)&b2l_pcie_run; return 0; }\n')
        subprocess.run(['c++', '-std=gnu++20', '-Wall', '-Wextra', '-Werror', '-Wno-unused-function', '-pedantic-errors', '-fsyntax-only',
                        '-I', str(ROOT / 'common/wifi'), str(src)], check=True)

def test_wired_into_the_kernel():
    files = (ROOT / 'patches/0072-b2l-wifi-pcie.patch').read_text()
    assert '+iokit/Kernel/arm/B2LWifi.cpp optional iokitcpp b2l' in files
    prepare = (ROOT / 'scripts/prepare-xnu.sh').read_text()
    assert '0072-b2l-wifi-pcie.patch' in prepare and 'common/wifi/' in prepare
    glue = (ROOT / 'xnu-overlay/iokit/Kernel/arm/B2LWifi.cpp').read_text()
    assert '#define B2L_WIFI_DEFAULT_STAGE 2' in glue and 'PE_parse_boot_argn("b2l_wifi"' in glue
    assert 'b2l_wifi_start();' in (ROOT / 'xnu-overlay/iokit/Kernel/arm/B2LPlatformExpert.cpp').read_text()

if __name__ == '__main__':
    test_pcie(); test_header_is_cxx_clean(); test_wired_into_the_kernel(); print('ok')
