#!/usr/bin/env python3
"""Drive the device-side ADB core as the adb host would: connect, one-shot and
interactive shells, flow control across WRTE/OKAY, reboot, an upload stream
(adb exec-in), unknown services and malformed transfers."""
from pathlib import Path
import subprocess, tempfile
ROOT = Path(__file__).resolve().parents[1]
TEST = r'''
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "b2l_adb.h"
static struct b2l_adb_msg sent[64]; static char sent_data[64][B2L_ADB_MAXDATA + 1]; static unsigned nsent;
static int rebooted = -1;
static int tx(void *c, const struct b2l_adb_msg *m, const void *p) {
 (void)c; assert(nsent < 64); assert(m->magic == (m->command ^ 0xffffffffu));
 sent[nsent] = *m; memset(sent_data[nsent], 0, sizeof sent_data[0]);
 if (p) { assert(m->length <= B2L_ADB_MAXDATA); memcpy(sent_data[nsent], p, m->length); assert(m->check == b2l_adb_checksum(p, m->length)); }
 nsent++; return 0;
}
static size_t run(void *c, const char *line, char *out, size_t cap) {
 (void)c;
 if (!strcmp(line, "big")) { size_t n = cap < 10000 ? cap : 10000; memset(out, 'x', n); return n; }
 return (size_t)snprintf(out, cap, "ran[%s]\n", line);
}
static void reboot(void *c, enum b2l_adb_reboot how) { (void)c; rebooted = (int)how; }
static char up[64]; static size_t up_len; static int up_begun, up_ended, up_lost;
static int upload(void *c, int what, const void *data, size_t n) {
 (void)c;
 if (what == B2L_ADB_UPLOAD_BEGIN) { if (strcmp((const char *)data, "bootimg")) return 0; assert(n == 7); up_begun++; up_len = 0; return 1; }
 if (what == B2L_ADB_UPLOAD_DATA) { assert(up_len + n <= sizeof up); memcpy(up + up_len, data, n); up_len += n; }
 if (what == B2L_ADB_UPLOAD_END) up_ended++;
 if (what == B2L_ADB_UPLOAD_LOST) up_lost++;
 return 0;
}
static const struct b2l_adb_ops ops = { NULL, tx, run, reboot, upload };
static struct b2l_adb a;
static void put32(unsigned char *p, uint32_t v) { for (int i = 0; i < 4; i++) p[i] = (unsigned char)(v >> (8 * i)); }
static void host(uint32_t cmd, uint32_t a0, uint32_t a1, const char *data, size_t n, int split) {
 unsigned char buf[24 + 512];
 put32(buf, cmd); put32(buf + 4, a0); put32(buf + 8, a1); put32(buf + 12, (uint32_t)n);
 put32(buf + 16, 0); put32(buf + 20, cmd ^ 0xffffffffu);
 if (split) { assert(!b2l_adb_receive(&a, buf, 24)); if (n) assert(!b2l_adb_receive(&a, (const unsigned char *)data, n)); }
 else { memcpy(buf + 24, data, n); assert(!b2l_adb_receive(&a, buf, 24 + n)); }
}
int main(void) {
 b2l_adb_init(&a, &ops);
 /* Connect: banner back, no AUTH. */
 host(B2L_ADB_CNXN, 0x01000001, 256 * 1024, "host::\0", 7, 1);
 assert(nsent == 1 && sent[0].command == B2L_ADB_CNXN && sent[0].arg0 == B2L_ADB_VERSION && sent[0].arg1 == B2L_ADB_MAXDATA_IN);
 assert(!memcmp(sent_data[0], "device::", 8));
 /* One-shot shell: OKAY, WRTE with the output, then CLSE after the host's OKAY. */
 nsent = 0; host(B2L_ADB_OPEN, 7, 0, "shell:echo hi\0", 14, 1);
 assert(nsent == 2 && sent[0].command == B2L_ADB_OKAY && sent[0].arg1 == 7);
 uint32_t local = sent[0].arg0;
 assert(sent[1].command == B2L_ADB_WRTE && sent[1].arg0 == local && sent[1].arg1 == 7 && !strcmp(sent_data[1], "ran[echo hi]\n"));
 nsent = 0; host(B2L_ADB_OKAY, 7, local, NULL, 0, 0);
 assert(nsent == 1 && sent[0].command == B2L_ADB_CLSE && sent[0].arg0 == local);
 /* Output larger than one packet: three WRTEs, each only after an OKAY. */
 nsent = 0; host(B2L_ADB_OPEN, 8, 0, "exec:big", 8, 0);
 local = sent[0].arg0; assert(nsent == 2 && sent[1].length == B2L_ADB_MAXDATA);
 nsent = 0; host(B2L_ADB_OKAY, 8, local, NULL, 0, 0); assert(nsent == 1 && sent[0].length == B2L_ADB_MAXDATA);
 nsent = 0; host(B2L_ADB_OKAY, 8, local, NULL, 0, 0); assert(nsent == 1 && sent[0].length == 10000 - 2 * B2L_ADB_MAXDATA);
 nsent = 0; host(B2L_ADB_OKAY, 8, local, NULL, 0, 0); assert(nsent == 1 && sent[0].command == B2L_ADB_CLSE);
 /* Interactive shell: prompt, a line typed in two writes, exit closes. */
 nsent = 0; host(B2L_ADB_OPEN, 9, 0, "shell:\0", 7, 1);
 local = sent[0].arg0; assert(nsent == 2 && !strcmp(sent_data[1], "b2l$ "));
 nsent = 0; host(B2L_ADB_OKAY, 9, local, NULL, 0, 0); assert(nsent == 0);
 host(B2L_ADB_WRTE, 9, local, "uptim", 5, 0); assert(nsent == 1 && sent[0].command == B2L_ADB_OKAY);
 nsent = 0; host(B2L_ADB_WRTE, 9, local, "e\r\n", 3, 0);
 assert(nsent == 2 && sent[1].command == B2L_ADB_WRTE && !strcmp(sent_data[1], "ran[uptime]\nb2l$ "));
 nsent = 0; host(B2L_ADB_OKAY, 9, local, NULL, 0, 0);
 host(B2L_ADB_WRTE, 9, local, "exit\n", 5, 0);
 assert(nsent == 2 && sent[1].command == B2L_ADB_CLSE);
 /* Host-side close of an open interactive stream is answered. */
 nsent = 0; host(B2L_ADB_OPEN, 10, 0, "shell:", 6, 0); local = sent[0].arg0;
 nsent = 0; host(B2L_ADB_CLSE, 10, local, NULL, 0, 0); assert(nsent == 1 && sent[0].command == B2L_ADB_CLSE);
 /* An upload (adb exec-in bootimg): opened, not run; every write handed over and acknowledged; the host's
  * close ends it and is answered. Other commands on exec: still run. */
 nsent = 0; host(B2L_ADB_OPEN, 14, 0, "exec:bootimg", 12, 1); local = sent[0].arg0;
 assert(nsent == 1 && sent[0].command == B2L_ADB_OKAY && up_begun == 1);
 nsent = 0; host(B2L_ADB_WRTE, 14, local, "ANDROID!", 8, 1); host(B2L_ADB_WRTE, 14, local, "rest", 4, 0);
 assert(nsent == 2 && sent[0].command == B2L_ADB_OKAY && sent[1].command == B2L_ADB_OKAY && up_len == 12 && !memcmp(up, "ANDROID!rest", 12));
 nsent = 0; host(B2L_ADB_CLSE, 14, local, NULL, 0, 0);
 assert(nsent == 1 && sent[0].command == B2L_ADB_CLSE && up_ended == 1 && up_lost == 0);
 nsent = 0; host(B2L_ADB_WRTE, 14, local, "late", 4, 0); assert(nsent == 0 && up_len == 12);
 nsent = 0; host(B2L_ADB_OPEN, 15, 0, "exec:bootimg2", 13, 0); assert(up_begun == 1 && nsent == 2 && !strcmp(sent_data[1], "ran[bootimg2]\n"));
 host(B2L_ADB_OKAY, 15, sent[0].arg0, NULL, 0, 0);
 /* An upload cut off by the link going away is reported as lost, not as ended. */
 host(B2L_ADB_OPEN, 16, 0, "shell:bootimg", 13, 0); assert(up_begun == 2);
 b2l_adb_reset(&a); assert(up_lost == 1 && up_ended == 1);
 host(B2L_ADB_CNXN, 0x01000001, 256 * 1024, "host::\0", 7, 1);
 /* Reboot services. */
 nsent = 0; host(B2L_ADB_OPEN, 11, 0, "reboot:recovery", 15, 0);
 assert(rebooted == B2L_ADB_REBOOT_RECOVERY && sent[0].command == B2L_ADB_OKAY && sent[1].command == B2L_ADB_CLSE);
 host(B2L_ADB_OPEN, 12, 0, "reboot:", 7, 0); assert(rebooted == B2L_ADB_REBOOT_NORMAL);
 /* Unknown service: refused with CLSE(0, remote). */
 nsent = 0; host(B2L_ADB_OPEN, 13, 0, "sync:", 5, 0); assert(nsent == 1 && sent[0].command == B2L_ADB_CLSE && sent[0].arg0 == 0 && sent[0].arg1 == 13);
 /* Stream table full: the fifth open is refused. */
 for (uint32_t i = 0; i < B2L_ADB_STREAMS; i++) host(B2L_ADB_OPEN, 20 + i, 0, "shell:", 6, 0);
 nsent = 0; host(B2L_ADB_OPEN, 30, 0, "shell:", 6, 0); assert(nsent == 1 && sent[0].command == B2L_ADB_CLSE);
 /* Malformed: short, bad magic, payload length mismatch, OPEN before CNXN. */
 unsigned char bad[24] = {0}; assert(b2l_adb_receive(&a, bad, 23) == -1);
 put32(bad, B2L_ADB_OKAY); put32(bad + 20, 0); assert(b2l_adb_receive(&a, bad, 24) == -1);
 put32(bad, B2L_ADB_OPEN); put32(bad + 12, 5); put32(bad + 20, B2L_ADB_OPEN ^ 0xffffffffu);
 assert(!b2l_adb_receive(&a, bad, 24)); assert(b2l_adb_receive(&a, bad, 3) == -1);
 b2l_adb_reset(&a); nsent = 0;
 unsigned char op[24 + 6]; put32(op, B2L_ADB_OPEN); put32(op + 4, 1); put32(op + 8, 0); put32(op + 12, 6); put32(op + 16, 0);
 put32(op + 20, B2L_ADB_OPEN ^ 0xffffffffu); memcpy(op + 24, "shell:", 6); assert(b2l_adb_receive(&a, op, 30) == -1 && nsent == 0);
 puts("ADB core: connect, one-shot and interactive shells, flow control, reboot, upload, refusals and malformed input passed");
 return 0;
}
'''
with tempfile.TemporaryDirectory() as tmp:
    src = Path(tmp) / 't.c'; exe = Path(tmp) / 't'
    src.write_text(TEST)
    subprocess.run(['clang', '-std=c11', '-Wall', '-Wextra', '-Werror', '-fsanitize=address,undefined',
                    '-I', str(ROOT / 'common/usb'), str(src), '-o', str(exe)], check=True)
    subprocess.run([str(exe)], check=True)
