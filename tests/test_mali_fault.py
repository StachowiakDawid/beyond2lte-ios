#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause
"""The report of a failed GPU job chain (b2l_mali_fault.h), on the host.

It must find the job that faulted behind ones that are done, show the shader
its renderer state names, and stay inside the client's buffers whatever the
chain says: loops, wild pointers, a payload cut off by the end of its buffer.
"""
from pathlib import Path
import subprocess, tempfile
ROOT = Path(__file__).resolve().parents[1]
CORE = ROOT / "xnu-overlay/iokit/Kernel/arm"
TEST = r'''
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "b2l_mali_fault.h"
#define DATA 0x44000000ull
#define CODE 0x45000000ull
#define BYTES 8192u
static uint32_t data[BYTES / 4], code[BYTES / 4];
static unsigned lines, code_lines, state_lines, job_lines, data_lines, reads;
static char last[64]; static uint64_t code_va, first_job;
static int rd(void *ctx, uint64_t va, void *out, uint32_t bytes) {
 (void)ctx; reads++;
 if (va >= DATA && va - DATA + bytes <= BYTES) { memcpy(out, (char *)data + (va - DATA), bytes); return B2L_MALI_FAULT_MAPPED; }
 if (va >= CODE && va - CODE + bytes <= BYTES) { memcpy(out, (char *)code + (va - CODE), bytes); return B2L_MALI_FAULT_MAPPED | B2L_MALI_FAULT_CODE; }
 return 0;
}
static void ln(void *ctx, const char *label, uint64_t va, const uint32_t *w, unsigned n) {
 (void)ctx; assert(n <= 8 && (n == 0 || w)); lines++; snprintf(last, sizeof last, "%s", label);
 if (!strcmp(label, "code")) { if (!code_lines++) code_va = va; for (unsigned i = 0; i < n; i++) assert(w[i] == code[(va - CODE) / 4 + i]); }
 if (!strcmp(label, "state")) state_lines++;
 if (!strcmp(label, "data")) { data_lines++; for (unsigned i = 0; i < n; i++) assert(w[i] == data[(va - DATA) / 4 + i]); }
 if (!strcmp(label, "job")) { if (!job_lines++) first_job = va; }
}
static const struct b2l_mali_fault_ops ops = { NULL, rd, ln };
static void job(uint32_t at, uint32_t status, uint64_t next) {
 uint32_t *j = data + at / 4; memset(j, 0, 0x180); j[0] = status; j[4] = 1 | (4 << 1); j[6] = (uint32_t)next; j[7] = (uint32_t)(next >> 32);
}
static unsigned go(uint64_t va) { lines = code_lines = state_lines = job_lines = data_lines = reads = 0; code_va = first_job = 0; return b2l_mali_fault_report(&ops, va); }
int main(void) {
 for (unsigned i = 0; i < BYTES / 4; i++) code[i] = 0xc0de0000u + i;
 /* done, faulted (0x51), not started: the second one is shown, with its shader through the state */
 job(0, 1, DATA + 0x400); job(0x400, 0x51, DATA + 0x800); job(0x800, 0, 0);
 data[(0x400 + 0x60) / 4] = (uint32_t)(DATA + 0x1000);
 memset(data + 0x1000 / 4, 0, 64);
 data[0x1000 / 4] = (uint32_t)(CODE + 0x240) | 5; /* tag bits */
 assert(go(DATA) == 2 && first_job == DATA + 0x400 && job_lines == 12 && code_lines == 2 && state_lines == 2 && code_va == CODE + 0x240);
 /* the fault pointer itself points at code: shown first, and only once */
 data[(0x400 + 8) / 4] = (uint32_t)(CODE + 0x240);
 assert(go(DATA) == 2 && code_lines == 2 && state_lines == 0);
 assert(data_lines == 0);
 /* it points at data: 128 bytes from the 64-byte line it is in, less at the end of the buffer, nothing outside */
 uint32_t was = data[(0x400 + 8) / 4];
 data[(0x400 + 8) / 4] = (uint32_t)(DATA + 0x1020); assert(go(DATA) == 2 && data_lines == 4);
 data[(0x400 + 8) / 4] = (uint32_t)(DATA + BYTES - 32); assert(go(DATA) == 2 && data_lines == 2);
 data[(0x400 + 8) / 4] = 0x70000000; assert(go(DATA) == 2 && data_lines == 0);
 data[(0x400 + 8) / 4] = was;
 /* many shaders: bounded */
 for (unsigned i = 0; i < 8; i++) data[(0x400 + 0x80) / 4 + 2 * i] = (uint32_t)(CODE + 0x400 + 0x40 * i);
 assert(go(DATA) == 2 && code_lines == 2 * B2L_MALI_FAULT_SHADERS);
 /* nothing failed; a chain that loops; one that leaves memory; a misaligned one */
 job(0, 1, 0); assert(go(DATA) == 1 && lines == 1 && !strncmp(last, "no job", 6));
 job(0, 1, DATA); assert(go(DATA) == B2L_MALI_FAULT_JOBS && lines == 1);
 job(0, 1, 0x7000000000ull); assert(go(DATA) == 1 && !strcmp(last, "job not mapped"));
 job(0, 1, DATA + 0x404); assert(go(DATA) == 1 && lines == 1);
 assert(go(0) == 0 && lines == 1);
 /* the faulting job at the very end of its buffer: what there is of it */
 memset(data + (BYTES - 64) / 4, 0, 64); data[(BYTES - 64) / 4] = 0x58;
 assert(go(DATA + BYTES - 64) == 1 && job_lines == 2 && code_lines == 0);
 /* garbage everywhere: ends, and shows no more than it may */
 unsigned seed = 1;
 for (unsigned round = 0; round < 2000; round++) {
  for (unsigned i = 0; i < BYTES / 4; i++) { seed = seed * 1103515245u + 12345u; data[i] = (seed >> 3) & 1 ? (uint32_t)DATA + ((seed >> 8) & 0x3fff) : (seed >> 4) & 1 ? (uint32_t)CODE + ((seed >> 8) & 0x3fff) : (seed >> 5) & 1 ? 0 : seed; }
  assert(go(DATA + ((seed >> 7) & 0x1fc0)) <= B2L_MALI_FAULT_JOBS && code_lines <= 2 * B2L_MALI_FAULT_SHADERS && lines < 44);
 }
 puts("PASS");
 return 0;
}
'''
with tempfile.TemporaryDirectory() as tmp:
    src = Path(tmp) / "fault_test.c"
    src.write_text(TEST)
    exe = Path(tmp) / "fault_test"
    subprocess.run(["clang", "-std=gnu11", "-g", "-Wall", "-Wextra", "-Werror", "-fsanitize=address,undefined",
                    "-I", str(CORE), str(src), "-o", str(exe)], check=True)
    run = subprocess.run([str(exe)], capture_output=True, text=True, timeout=120)
    assert run.returncode == 0 and run.stdout.strip() == "PASS", run.stdout + run.stderr[-2500:]
print("mali fault report tests passed")
