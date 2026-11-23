#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause
"""Run common/usb/b2l_muic.h against a model of the MAX77705's USB-C
microcontroller (opcode at 0x21, commit at 0x41, answer at 0x51 after a
delay), and common/usb/b2l_usb_desc.h against the USB 2.0 rules a host
checks."""
from pathlib import Path
import subprocess, tempfile
ROOT = Path(__file__).resolve().parents[1]
TEST = r'''
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "b2l_muic.h"
#include "b2l_usb_desc.h"

/* The chip: registers, a pending command that completes after latency_ms. */
static struct chip {
 uint8_t reg[0x80], ctrl1;
 int pending, pending_ms, latency_ms;
 int nack, read_fails, deaf, read_only;          /* fault switches */
 unsigned writes, ctrl1_writes, int_reads, other_writes, waited_ms;
} c;
static void chip_reset(uint8_t ctrl1) { memset(&c, 0, sizeof c); c.ctrl1 = ctrl1; c.latency_ms = 20; c.reg[0x51] = 0x33; c.reg[0x52] = 0x77; }
static void chip_run(void) {
 uint8_t op = c.reg[0x21];
 if (c.deaf) return;
 if (op == 0x05) { c.reg[0x51] = op; c.reg[0x52] = c.ctrl1; }
 else if (op == 0x06) { if (!c.read_only) c.ctrl1 = c.reg[0x22]; c.ctrl1_writes++; c.reg[0x51] = op; c.reg[0x52] = 0; }
 else { c.reg[0x51] = 0xff; }
}
static int wr(void *ctx, const uint8_t *b, unsigned n) {
 (void)ctx; assert(n >= 2 && n <= 8);
 if (c.nack) return -1;
 c.writes++;
 if (b[0] == 0x21) { memcpy(c.reg + 0x21, b + 1, n - 1); return 0; }
 if (b[0] == 0x41) { assert(n == 2 && b[1] == 0); c.pending = 1; c.pending_ms = c.latency_ms; return 0; }
 c.other_writes++; return 0;
}
static int rdr(void *ctx, uint8_t reg, uint8_t *out, unsigned n) {
 (void)ctx; assert(n >= 1 && n <= 8 && reg + n <= sizeof c.reg);
 if (c.nack || c.read_fails) return -1;
 if (reg <= 0x05 && reg + n > 0x02) c.int_reads++;   /* clear-on-read interrupt block */
 memcpy(out, c.reg + reg, n); return 0;
}
static void wait_ms(void *ctx, unsigned ms) {
 (void)ctx; c.waited_ms += ms;
 if (c.pending && (c.pending_ms -= (int)ms) <= 0) { c.pending = 0; chip_run(); }
}
static const struct b2l_muic_io io = { NULL, wr, rdr, wait_ms };

static void descriptors(void) {
 uint8_t d[B2L_USB_DESC_MAX];
 /* Device: USB 2.0, EP0 of 64, one configuration, all three strings. */
 assert(b2l_usb_get_descriptor(0x0100, true, d) == 18 && d[0] == 18 && d[1] == 1 && d[2] == 0 && d[3] == 2 && d[7] == 64 && d[17] == 1);
 assert(d[14] && d[15] && d[16]);
 for (int high = 0; high <= 1; high++) for (int other = 0; other <= 1; other++) {
  uint32_t n = b2l_usb_get_descriptor(other ? 0x0700 : 0x0200, high, d);
  unsigned mps = (high != other) ? 512 : 64;
  assert(n == 32 && d[0] == 9 && d[1] == (other ? 7 : 2) && d[2] == 32 && d[3] == 0 && d[4] == 1 && d[5] == 1);
  /* What adb matches: vendor class, subclass 0x42, protocol 1, two bulk endpoints. */
  assert(d[9] == 9 && d[10] == 4 && d[13] == 2 && d[14] == 0xff && d[15] == 0x42 && d[16] == 0x01);
  assert(d[18] == 7 && d[19] == 5 && d[20] == 0x01 && d[21] == 2 && (unsigned)(d[22] | d[23] << 8) == mps);
  assert(d[25] == 7 && d[26] == 5 && d[27] == 0x81 && d[28] == 2 && (unsigned)(d[29] | d[30] << 8) == mps);
  assert(b2l_usb_bulk_mps(high) == (high ? 512u : 64u));
 }
 assert(b2l_usb_get_descriptor(0x0600, true, d) == 10 && d[1] == 6 && d[7] == 64 && d[8] == 1);
 assert(b2l_usb_get_descriptor(0x0300, true, d) == 4 && d[2] == 0x09 && d[3] == 0x04);
 for (unsigned i = 1; i <= 4; i++) {
  uint32_t n = b2l_usb_get_descriptor((uint16_t)(0x0300 | i), false, d);
  assert(n >= 4 && n <= B2L_USB_DESC_MAX && d[0] == n && d[1] == 3 && n % 64 != 0);   /* never needs a zero-length packet */
 }
 assert(b2l_usb_get_descriptor(0x0305, true, d) == 0 && b2l_usb_get_descriptor(0x0f00, true, d) == 0);
 assert(b2l_usb_get_descriptor(0x2100, true, d) == 0);
 assert(b2l_usb_speed_is_high(0) && !b2l_usb_speed_is_high(1) && !b2l_usb_speed_is_high(3) && !b2l_usb_speed_is_high(4));
 assert(b2l_usb_physical_ep(0x0000) == 0 && b2l_usb_physical_ep(0x0080) == 1);
 assert(b2l_usb_physical_ep(0x0001) == 2 && b2l_usb_physical_ep(0x0081) == 3);
 assert(b2l_usb_physical_ep(0x0002) == -1 && b2l_usb_physical_ep(0x0082) == -1 && b2l_usb_physical_ep(0x0101) == -1);
 assert(b2l_usb_physical_ep(0x0011) == -1);
}

int main(void) {
 struct b2l_muic_result r;
 assert(B2L_MUIC_ADDR == 0x25 && B2L_MUIC_COM_USB == 0x09 && B2L_MUIC_COM_OPEN == 0x3f);

 /* After a warm reset: open. One write, read back, confirmed. */
 chip_reset(0x3f); b2l_muic_route_usb(&io, true, &r);
 assert(r.outcome == B2L_MUIC_SWITCHED && r.before_valid && r.before == 0x3f && r.after_valid && r.after == 0x09);
 assert(c.ctrl1 == 0x09 && c.ctrl1_writes == 1 && c.reg[0x22] == 0x09);
 /* Already on AP USB: nothing is written to CTRL1. */
 b2l_muic_route_usb(&io, true, &r);
 assert(r.outcome == B2L_MUIC_ALREADY_USB && r.before == 0x09 && c.ctrl1_writes == 1);
 /* Only the opcode and commit registers were ever written, and the
  * clear-on-read interrupt registers were never read. */
 assert(c.other_writes == 0 && c.int_reads == 0);

 /* Any other value (UART, CP, half-open) is replaced too. */
 for (unsigned v = 0; v < 256; v++) {
  if (v == 0x09) continue;
  chip_reset((uint8_t)v); b2l_muic_route_usb(&io, true, &r);
  assert(r.outcome == B2L_MUIC_SWITCHED && r.before == v && c.ctrl1 == 0x09 && c.ctrl1_writes == 1 && c.int_reads == 0);
 }

 /* Read-only mode: reported, not touched. */
 chip_reset(0x3f); b2l_muic_route_usb(&io, false, &r);
 assert(r.outcome == B2L_MUIC_LEFT_ALONE && r.before_valid && r.before == 0x3f && c.ctrl1 == 0x3f && c.ctrl1_writes == 0);

 /* A slow answer (250 ms): the stale response is not taken for the value;
  * the retry gets the real one. */
 chip_reset(0x3f); c.latency_ms = 250; c.reg[0x51] = 0x06; c.reg[0x52] = 0x09;   /* stale: looks like a write echo */
 b2l_muic_route_usb(&io, true, &r);
 assert(r.outcome == B2L_MUIC_SWITCHED && r.before == 0x3f && c.ctrl1 == 0x09);
 /* The read of a value answered within the first wait is exact even when
  * the previous response carried the same opcode. */
 chip_reset(0x3f); c.reg[0x51] = 0x05; c.reg[0x52] = 0x09;                        /* stale read response claiming USB */
 b2l_muic_route_usb(&io, true, &r);
 assert(r.outcome == B2L_MUIC_SWITCHED && r.before == 0x3f && c.ctrl1 == 0x09);

 /* The microcontroller never answers: the write still goes out, unconfirmed. */
 chip_reset(0x3f); c.deaf = 1; b2l_muic_route_usb(&io, true, &r);
 assert(r.outcome == B2L_MUIC_WRITTEN_BLIND && !r.before_valid && !r.after_valid && c.reg[0x21] == 0x05);
 /* Reads fail, writes work: written blind, and it took effect. */
 chip_reset(0x3f); c.read_fails = 1; b2l_muic_route_usb(&io, true, &r);
 assert(r.outcome == B2L_MUIC_WRITTEN_BLIND && !r.before_valid && !r.after_valid && c.ctrl1 == 0x09);
 /* The chip refuses the value: reported as unconfirmed with what it holds. */
 chip_reset(0x3f); c.read_only = 1; b2l_muic_route_usb(&io, true, &r);
 assert(r.outcome == B2L_MUIC_WRITTEN_BLIND && r.after_valid && r.after == 0x3f);
 /* No bus at all. */
 chip_reset(0x3f); c.nack = 1; b2l_muic_route_usb(&io, true, &r);
 assert(r.outcome == B2L_MUIC_NO_BUS && !r.before_valid && c.ctrl1 == 0x3f && c.writes == 0);
 chip_reset(0x3f); c.nack = 1; b2l_muic_route_usb(&io, false, &r);
 assert(r.outcome == B2L_MUIC_LEFT_ALONE && !r.before_valid);
 /* A whole check stays well under a second of waiting. */
 chip_reset(0x3f); c.deaf = 1; b2l_muic_route_usb(&io, true, &r); assert(c.waited_ms <= 900);
 for (int o = B2L_MUIC_ALREADY_USB; o <= B2L_MUIC_NO_BUS; o++) assert(strlen(b2l_muic_outcome_name((enum b2l_muic_outcome)o)) > 4);

 descriptors();
 puts("USB switch and descriptors: open/other/USB states, read-only mode, slow, deaf and failing chip, speed-dependent configuration PASS");
 return 0;
}
'''
with tempfile.TemporaryDirectory() as tmp:
    src = Path(tmp) / 't.c'; exe = Path(tmp) / 't'
    src.write_text(TEST)
    for compiler, std in (('clang', '-std=c11'), ('clang++', '-std=c++17')):
        subprocess.run([compiler, std, '-x', 'c++' if compiler == 'clang++' else 'c', '-Wall', '-Wextra', '-Werror',
                        '-fsanitize=address,undefined', '-I', str(ROOT / 'common/usb'), str(src), '-o', str(exe)], check=True)
        subprocess.run([str(exe)], check=True)
