#!/usr/bin/env python3
"""Parse test plans with the kernel's own parser: valid plans, every bound,
and coordinate and placement arithmetic."""
from pathlib import Path
import subprocess, tempfile
ROOT = Path(__file__).resolve().parents[1]
TEST = r'''
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "b2l_plan.h"
static struct b2l_plan p;
static uint32_t parse(const char *t) { return b2l_plan_parse(t, (uint32_t)strlen(t), &p); }
int main(void) {
 const char *ok =
  "B2LPLAN1 7\n"
  "# boot to the lock screen\n"
  "frames 1 180000\n"
  "settle 2000 60000   # quiet for 2 s\n"
  "shot lock\n"
  "swipe 720 2850 720 900 300\n"
  "tap 100 200\n"
  "hold 5 6 700\n"
  "key home\n"
  "key power 3000\n"
  "sleep 1500\n"
  "shot settings-1\n"
  "restart\n";
 assert(parse(ok) == 0 && p.seq == 7 && p.count == 11);
 assert(p.step[0].op == B2L_OP_FRAMES && p.step[0].a[0] == 1 && p.step[0].a[1] == 180000 && p.step[0].line == 3);
 assert(p.step[1].op == B2L_OP_SETTLE && p.step[1].a[0] == 2000);
 assert(p.step[2].op == B2L_OP_SHOT && !strcmp(p.step[2].name, "lock"));
 assert(p.step[3].op == B2L_OP_SWIPE && p.step[3].a[3] == 900 && p.step[3].a[4] == 300);
 assert(p.step[6].op == B2L_OP_KEY && p.step[6].a[0] == 3 && p.step[6].a[1] == 100);
 assert(p.step[7].a[0] == 0 && p.step[7].a[1] == 3000);
 assert(p.step[10].op == B2L_OP_RESTART);
 /* CRLF and a NUL ending early are accepted; bytes after the NUL are ignored. */
 assert(b2l_plan_parse("B2LPLAN1 3\r\ntap 1 2\r\nrestart\r\n\0garbage", 40, &p) == 0 && p.count == 2);
 /* Every malformed line is reported by number and empties the plan. */
 struct { const char *t; uint32_t line; } bad[] = {
  {"", 1}, {"B2LPLAN2 1\nrestart\n", 1}, {"B2LPLAN1 0\nrestart\n", 1}, {"B2LPLAN1 x\nrestart\n", 1},
  {"B2LPLAN1 1\ntap 1\nrestart\n", 2}, {"B2LPLAN1 1\ntap 1 2 3\nrestart\n", 2},
  {"B2LPLAN1 1\ntap -1 2\nrestart\n", 2}, {"B2LPLAN1 1\ntap 1 2x\nrestart\n", 2},
  {"B2LPLAN1 1\nfly 1\nrestart\n", 2}, {"B2LPLAN1 1\nkey menu\nrestart\n", 2},
  {"B2LPLAN1 1\nkey home 0\nrestart\n", 2}, {"B2LPLAN1 1\nshot Bad\nrestart\n", 2},
  {"B2LPLAN1 1\nshot abcdefghijklmnop\nrestart\n", 2}, {"B2LPLAN1 1\nsleep 600001\nrestart\n", 2},
  {"B2LPLAN1 1\nsettle 5000 4000\nrestart\n", 2}, {"B2LPLAN1 1\ntap 1 2\n", 3},
  {"B2LPLAN1 1\nrestart\ntap 1 2\n", 3}, {"B2LPLAN1 1\ntap 1234567890 2\nrestart\n", 2},
 };
 for (unsigned i = 0; i < sizeof bad / sizeof bad[0]; i++) {
  uint32_t got = parse(bad[i].t);
  if (got != bad[i].line) { printf("case %u: line %u, expected %u\n", i, got, bad[i].line); return 1; }
  assert(p.count == 0);
 }
 /* Traces: names as p_comm, at most four, counted in the plan. */
 assert(parse("B2LPLAN1 2\ntrace PosterBoard\ntrace com.apple.X\nrestart\n") == 0 && p.traces == 2 &&
        p.step[0].op == B2L_OP_TRACE && !strcmp(p.step[0].name, "PosterBoard"));
 assert(parse("B2LPLAN1 2\ntrace a\ntrace b\ntrace c\ntrace d\ntrace e\nrestart\n") == 6);
 assert(parse("B2LPLAN1 2\ntrace ClockPosterExten\nrestart\n") == 0 && parse("B2LPLAN1 2\ntrace ClockPosterExtens\nrestart\n") == 2);
 assert(parse("B2LPLAN1 2\ntrace bad/name\nrestart\n") == 2 && parse("B2LPLAN1 2\nshot Upper\nrestart\n") == 2);
 /* Boot arguments: KEY=NUMBER only, at most four. */
 assert(parse("B2LPLAN1 2\nbootarg b2l_gpu_ui=0\nrestart\n") == 0 && p.bootargs == 1 && !strcmp(p.step[0].name, "b2l_gpu_ui=0"));
 const char *badargs[] = {"bootarg b2l=x", "bootarg =1", "bootarg b2l=", "bootarg B2L=1", "bootarg a b",
                          "bootarg a=1=2", "bootarg abcdefghijklmnopqrstuvwxyz_1234=1"};
 for (unsigned i = 0; i < sizeof badargs / sizeof badargs[0]; i++) {
  char t[128]; snprintf(t, sizeof t, "B2LPLAN1 2\n%s\nrestart\n", badargs[i]);
  if (parse(t) != 2) { printf("bootarg case %u accepted\n", i); return 1; }
 }
 assert(parse("B2LPLAN1 2\nbootarg a=1\nbootarg b=1\nbootarg c=1\nbootarg d=1\nbootarg e=1\nrestart\n") == 6);
 /* Step limit. */
 static char big[16384]; size_t n = (size_t)snprintf(big, sizeof big, "B2LPLAN1 1\n");
 for (unsigned i = 0; i < B2L_PLAN_MAX_STEPS; i++) n += (size_t)snprintf(big + n, sizeof big - n, "sleep 1\n");
 snprintf(big + n, sizeof big - n, "restart\n"); assert(parse(big) == B2L_PLAN_MAX_STEPS + 2);
 /* Coordinates: edges map to the full digitizer range. */
 assert(b2l_plan_axis(0, 1440) == 0 && b2l_plan_axis(1439, 1440) == 4095 && b2l_plan_axis(5000, 1440) == 4095);
 assert(b2l_plan_axis(-3, 1440) == 0 && b2l_plan_axis(720, 1440) == 2049);
 /* Placement: 1 GiB gap after the volume, inside the partition. */
 uint64_t hfs = 34359738368ull, part = 119126622208ull;
 assert(b2l_capture_offset(hfs, part) == hfs + (1ull << 30));
 assert(b2l_capture_offset(hfs, hfs + (2ull << 30) - 1) == 0);
 assert(b2l_capture_offset(hfs, hfs + (2ull << 30)) == hfs + (1ull << 30));
 assert(b2l_capture_offset(0, part) == 0 && b2l_capture_offset(hfs + 5, part) % (1u << 20) == 0);
 puts("Test plans: parsing, bounds, error lines, coordinates and region placement passed");
 return 0;
}
'''
with tempfile.TemporaryDirectory() as tmp:
    src = Path(tmp) / 't.c'; exe = Path(tmp) / 't'
    src.write_text(TEST)
    subprocess.run(['clang', '-std=c11', '-Wall', '-Wextra', '-Werror', '-fsanitize=address,undefined',
                    '-I', str(ROOT / 'common/test'), str(src), '-o', str(exe)], check=True)
    subprocess.run([str(exe)], check=True)
