#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause
"""The PMIC clock reader (b2l_rtc.h) against a simulated ACPM firmware, and its calendar against Python's."""
import calendar
import random
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
TEST = r'''
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "b2l_rtc.h"
static uint32_t sram[B2L_ACPM_SRAM_BYTES / 4];
#define S(o) sram[(o) / 4]
enum { TABLE = 0x8000, Q = 0x1000, TX = 0x9000, RX = 0xa000, LEN = 4 };
static uint8_t counters[7] = { 41, 7, 21, 3, 22, 12, 26 }, latched[7], update = 0x16 | 0x20;
static unsigned writes, silent, fail_at, calls;
static uint32_t rd(void *c, uint32_t o) { (void)c; assert(o < B2L_ACPM_SRAM_BYTES && !(o & 3)); return S(o); }
static void wr(void *c, uint32_t o, uint32_t v) { (void)c; assert(o < B2L_ACPM_SRAM_BYTES && !(o & 3)); S(o) = v; }
static void dl(void *c, uint32_t us) { (void)c; (void)us; }
static void mb(void *c, uint32_t o, uint32_t v) {
 (void)c;
 if (o != B2L_ACPM_INTGR0 || silent) return;
 assert(v == (1u << 2) << 16);
 uint32_t r = S(Q), m[4]; memcpy(m, &S(TX + r * 16), 16); S(Q) = (r + 1) % LEN;
 uint32_t reg = m[0] & 0xff, func = m[1] & 0xff, arg = m[1] >> 8 & 0xff;
 assert((m[0] >> 8 & 0xf) == B2L_RTC_TYPE && (m[0] >> 12 & 0xf) == 0);
 m[1] = func;
 if (func == B2L_PMIC_READ) { assert(reg == 2); m[1] |= (uint32_t)update << 8; }
 else if (func == B2L_PMIC_WRITE) {
  /* Only the latch: every other update bit off, unrelated bits kept, the time registers never written. */
  assert(reg == 2 && arg == (0x20 | B2L_RTC_RUDR)); writes++; memcpy(latched, counters, 7);
 } else {
  assert(func == B2L_PMIC_BULK_READ && reg == 5 && arg == 7);
  for (int i = 0; i < 7; i++) m[2 + i / 4] |= (uint32_t)latched[i] << (8 * (i % 4));
 }
 if (++calls == fail_at) m[1] |= 1u << 24;
 uint32_t f = S(Q + 12); memcpy(&S(RX + f * 16), m, 16); S(Q + 12) = (f + 1) % LEN;
}
static const struct b2l_acpm_io io = { NULL, rd, wr, mb, dl };
int main(void) {
 uint32_t c = TABLE + 2 * B2L_ACPM_CHANNEL_BYTES; uint8_t d[7];
 assert(b2l_rtc_read(&io, d) == 1);     /* no channel table */
 S(B2L_ACPM_INITDATA + B2L_ACPM_FW_CHANNELS) = TABLE; S(B2L_ACPM_INITDATA + B2L_ACPM_FW_AP_MAX) = 12;
 S(c) = 2; S(c + 16) = Q; S(c + 20) = Q + 4; S(c + 24) = TX; S(c + 40) = Q + 8; S(c + 44) = Q + 12; S(c + 48) = RX;
 S(c + 52) = LEN; S(c + 56) = 16;
 /* Stale replies that carry our first sequence numbers must not be taken for answers. */
 for (int i = 0; i < 3; i++) { S(RX + i * 16) = (uint32_t)(i + 1) << 16; S(RX + i * 16 + 4) = 0xee00; }
 S(Q + 12) = 3;
 assert(b2l_rtc_read(&io, d) == 0 && !memcmp(d, counters, 7) && writes == 1);
 assert(b2l_rtc_to_epoch(d) == 1797973661);
 for (unsigned k = 1; k <= 3; k++) { calls = 0; fail_at = k; assert(b2l_rtc_read(&io, d) == (int)k + 2); }
 fail_at = 0; silent = 1; assert(b2l_rtc_read(&io, d) == 3);
 uint8_t bad[][7] = { {60,0,0,0,1,1,26}, {0,60,0,0,1,1,26}, {0,0,24,0,1,1,26}, {0,0,0,0,0,1,26}, {0,0,0,0,1,0,26}, {0,0,0,0,1,13,26}, {0} };
 for (unsigned i = 0; i < sizeof(bad) / 7; i++) assert(b2l_rtc_to_epoch(bad[i]) == 0);
 unsigned v[6]; long long want;
 while (scanf("%u %u %u %u %u %u %lld", v, v + 1, v + 2, v + 3, v + 4, v + 5, &want) == 7) {
  uint8_t t[7] = { v[5], v[4], v[3], 0, v[2], v[1], v[0] };
  assert(b2l_rtc_to_epoch(t) == want);
 }
 puts("PASS"); return 0;
}
'''
random.seed(9820)
dates = []
for year in range(100):
    for month in range(1, 13):
        for day in (1, 28, calendar.monthrange(2000 + year, month)[1]):
            h, m, s = random.randrange(24), random.randrange(60), random.randrange(60)
            dates.append('%d %d %d %d %d %d %d' % (year, month, day, h, m, s, calendar.timegm((2000 + year, month, day, h, m, s))))
with tempfile.TemporaryDirectory() as tmp:
    src, exe = Path(tmp) / 't.c', Path(tmp) / 't'
    src.write_text(TEST)
    subprocess.run(['clang', '-std=gnu11', '-Wall', '-Wextra', '-Werror', '-fsanitize=address,undefined',
                    '-I', str(ROOT / 'xnu-overlay/iokit/Kernel/arm'), str(src), '-o', str(exe)], check=True)
    run = subprocess.run([str(exe)], input='\n'.join(dates), capture_output=True, text=True, timeout=60)
    assert run.returncode == 0 and run.stdout.strip() == 'PASS', run.stdout + run.stderr[-1500:]
print(f'rtc tests passed ({len(dates)} dates)')
