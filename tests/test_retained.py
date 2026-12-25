#!/usr/bin/env python3
"""The kernel's own record functions write into plain memory; the reader must find what they wrote."""
import importlib.util
import pathlib
import subprocess
import tempfile

ROOT = pathlib.Path(__file__).resolve().parent.parent
SRC = r'''
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
static uint64_t now;
static uint64_t reg(const char *n) { return n[0] == 'M' ? 0x81000100 : n[3] == 'F' ? 26000000 : now; }
#define __builtin_arm_rsr64(n) reg(n)
#define __builtin_arm_dsb(n) ((void)0)
#include "b2l_retained.h"
typedef uintptr_t vm_offset_t;
static uint8_t memory[B2L_RET_BYTES] __attribute__((aligned(16)));
static uintptr_t ml_io_map(uint64_t pa, uint64_t n) { if (pa != B2L_RET_PA || n != B2L_RET_BYTES) abort(); return (uintptr_t)memory; }
static int PE_parse_boot_argn(const char *n, void *p, int s) { (void)n; (void)p; (void)s; return 0; }
static void b2l_early_trace(const char *f, ...) { (void)f; }
#include "body.c"
int main(int argc, char **argv) {
	(void)argc;
	b2l_ret_enter(B2L_RET_SD, 1); b2l_retained_char('x');          /* before the start: nothing */
	now = 1000; b2l_retained_init();
	for (int i = 0; i < 300000; ++i) b2l_retained_char((uint8_t)('a' + i % 26));
	for (const char *p = "last line\n"; *p; ++p) b2l_retained_char((uint8_t)*p);
	now = 26001000; b2l_ret_irq_enter(2, 0xfffffff007123456, 0xfffffff007aaaaaa, 0x10, 0x604000c4, 27, 0x77);
	now += 26; b2l_ret_irq_leave(2); b2l_ret_irq_enter(9, 1, 1, 1, 1, 1, 1);
	b2l_ret_enter(B2L_RET_SD, 0x48); now += 26; b2l_ret_leave(B2L_RET_SD); now += 26; b2l_ret_idle(3);
	now += 26000; b2l_ret_enter(B2L_RET_PCIE, 5ull << 32 | 0x1234 | 1ull << 40);
	FILE *f = fopen(argv[1], "wb"); fwrite(memory, 1, sizeof memory, f); return fclose(f);
}
'''


def main():
    spec = importlib.util.spec_from_file_location("ret", ROOT / "scripts/b2l-retained.py")
    ret = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(ret)
    src = ROOT / "xnu-overlay/osfmk/arm64"
    with tempfile.TemporaryDirectory() as d:
        d = pathlib.Path(d)
        (d / "body.c").write_text("".join(l + "\n" for l in (src / "b2l_retained.c").read_text().splitlines() if not l.startswith("#include")))
        (d / "t.c").write_text(SRC)
        subprocess.run(["cc", "-Wall", "-Wextra", "-Werror", "-fsanitize=address,undefined", "-I", d, "-I", src, d / "t.c", "-o", d / "t"], check=True)
        subprocess.run([d / "t", d / "out"], check=True)
        rec = (d / "out").read_bytes()
    size = 2 << 20
    for turn in (0, 0x100000, 0x100000 + 100, size - 64):  # copied from its start, or from anywhere in it
        raw = bytearray(b"\x11" * size)
        raw[0x100000:0x100000 + len(rec)] = rec
        raw = bytes(raw[turn:] + raw[:turn])
        text = ret.report(ret.find(raw), 60)
        for want in ("last sign of life 1.001", "cpu2: last interrupt 27", "pc=0xfffffff007123456", "cpu3: last interrupt 0 never",
                     "idle since", "sd: read 0x48 (part 0) by MPIDR 0x100", "pcie: write 0x1234 (part 5)", "NOT FINISHED"):
            assert want in text, (turn, want, text)
        assert text.endswith("last line\n") and "x" not in text.split("---")[-1].replace("vwxyz", ""), text
        assert text.count("NOT FINISHED") == 1
    assert ret.find(b"\0" * size) is None
    print("retained record tests passed")


if __name__ == "__main__":
    main()
