#!/usr/bin/env python3
"""Run the shared watchdog sequences against a simulated WDT and PMU.

The simulator enforces what the hardware needs: calibration never enables the
reset, the PMU enable and the count are in place before the reset is enabled,
neighbouring PMU bits survive, and a fed watchdog never expires.
"""
from pathlib import Path
import subprocess, tempfile
ROOT = Path(__file__).resolve().parents[1]
TEST = r'''
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "b2l_wdt.h"
static uint32_t wdt[4], pmu[0x2000 / 4];
static int expired;
static uint32_t wr_(void *c, uint32_t o) { (void)c; assert(o < 16 && !(o & 3)); return wdt[o / 4]; }
static void ww(void *c, uint32_t o, uint32_t v) {
 (void)c; assert(o < 16 && !(o & 3));
 if (o == B2L_WDT_WTCON && (v & B2L_WDT_RSTEN)) {
  assert(pmu[B2L_PMU_NONCPU_INT_EN / 4] & B2L_PMU_WDT_INT_EN);
  assert(wdt[B2L_WDT_WTCNT / 4] && wdt[B2L_WDT_WTCNT / 4] == wdt[B2L_WDT_WTDAT / 4]);
  assert(!(v & B2L_WDT_INTEN));
 }
 wdt[o / 4] = v;
}
static uint32_t pr(void *c, uint32_t o) { (void)c; assert(o < sizeof pmu && !(o & 3)); return pmu[o / 4]; }
static void pw(void *c, uint32_t o, uint32_t v) { (void)c; assert(o < sizeof pmu && !(o & 3)); pmu[o / 4] = v; }
static const struct b2l_wdt_io io = { NULL, wr_, ww, pr, pw };
/* Advance the counter by ticks; a counting, reset-enabled WDT reaching 0 fires. */
static void tick(uint32_t n) {
 if (!(wdt[0] & B2L_WDT_ENABLE)) return;
 if (wdt[2] <= n) { wdt[2] = 0; if (wdt[0] & B2L_WDT_RSTEN) expired++; return; }
 wdt[2] -= n;
}
int main(void) {
 memset(wdt, 0, sizeof wdt); pmu[B2L_PMU_NONCPU_INT_EN / 4] = 0x80000001u;
 uint32_t start = b2l_wdt_calibrate_begin(&io);
 assert(wdt[0] == B2L_WDT_COUNTING && !(wdt[0] & B2L_WDT_RSTEN));
 tick(159);
 uint32_t cal = b2l_wdt_calibrate_end(&io, start);
 assert(cal == 159 && wdt[0] == 0 && !expired);
 /* A counter that never moves (gated clock, secure-only block) is rejected. */
 start = b2l_wdt_calibrate_begin(&io); assert(b2l_wdt_calibrate_end(&io, start) == 0);
 assert(b2l_wdt_count(0, 60) == 0);
 assert(b2l_wdt_count(B2L_WDT_CAL_MIN - 1, 60) == 0 && b2l_wdt_count(B2L_WDT_CAL_MAX + 1, 60) == 0);
 assert(b2l_wdt_count(159, 0) == 0);
 assert(b2l_wdt_count(159, 60) == 47700 && b2l_wdt_count(159, 80) == 63600);
 assert(b2l_wdt_count(238, 80) == 0 && "beyond 16 bits must refuse, not wrap");
 uint32_t count = b2l_wdt_count(cal, 60);
 pmu[B2L_PMU_INFORM2 / 4] = 0xaa11bb22u; pmu[B2L_PMU_INFORM3 / 4] = 0;
 b2l_wdt_reason_recovery(&io);
 assert(pmu[B2L_PMU_INFORM2 / 4] == ((0xaa11bb22u & ~B2L_REBOOT_MASK) | (B2L_REBOOT_NORMAL << B2L_REBOOT_SHIFT)));
 assert(pmu[B2L_PMU_INFORM3 / 4] == B2L_RESET_RECOVERY);
 b2l_wdt_arm(&io, count);
 assert(b2l_wdt_armed(&io) && pmu[B2L_PMU_NONCPU_INT_EN / 4] == (0x80000001u | B2L_PMU_WDT_INT_EN));
 /* Fed every 5 s at ~795 Hz for ten minutes: never expires. */
 for (int i = 0; i < 120; i++) { tick(cal * 5 * 5); b2l_wdt_pet(&io, count); }
 assert(!expired);
 /* Unfed: expires within the timeout. */
 tick(count - 1); assert(!expired); tick(1); assert(expired == 1);
 /* Stopped: never expires. */
 expired = 0; b2l_wdt_arm(&io, count); b2l_wdt_stop(&io); tick(0xffff); assert(!expired && !b2l_wdt_armed(&io));
 puts("Watchdog: calibration, rejection, bounds, arming order, feeding, expiry and stop passed");
 return 0;
}
'''
with tempfile.TemporaryDirectory() as tmp:
    src = Path(tmp) / 't.c'; exe = Path(tmp) / 't'
    src.write_text(TEST)
    subprocess.run(['clang', '-std=c11', '-Wall', '-Wextra', '-Werror', '-fsanitize=address,undefined',
                    '-I', str(ROOT / 'common/power'), str(src), '-o', str(exe)], check=True)
    subprocess.run([str(exe)], check=True)
