#!/usr/bin/env python3
"""Print what the kernel kept in memory up to a freeze or panic.

usage: b2l-retained.py [--raw FILE] [--save FILE] [--text BYTES]

Without --raw it reads /proc/last_kmsg of the phone in the recovery system
(its adb serial in B2L_SERIAL), where the record of the last XNU start is
until the next start of any system. Layout: xnu-overlay/osfmk/arm64/b2l_retained.h.
Addresses are the kernel's own; it runs without a slide.
"""
import argparse
import os
import re
import struct
import subprocess
import sys

MAGIC = 0x31305445524C3242
BYTES, TEXT = 0x40000, 0x200 * 8
DEVICES = ["gpu", "acpm", "display", "sd", "pcie", "usb", "touch", "battery", "pmu", "watchdog"]


def find(raw):
    """The record, also when the buffer was copied from its middle on; None if there is none."""
    ring = raw + raw[:BYTES]
    at = ring.find(struct.pack("<Q", MAGIC))
    if at < 0 or at + BYTES > len(ring):
        return None
    return ring[at:at + BYTES]


def report(rec, text_bytes):
    w = struct.unpack("<512Q", rec[:4096])
    freq, start, nxt = w[1], w[2], w[3]
    if not freq:
        raise ValueError("no clock frequency in the record")
    cpus = [w[0x20 + 16 * i:0x30 + 16 * i] for i in range(8)]
    devs = [w[0xC0 + 4 * i:0xC4 + 4 * i] for i in range(len(DEVICES))]
    last = max([start] + [t for c in cpus for t in (c[0], c[6], c[7])] + [t for d in devs for t in (d[0], d[2])])
    ago = lambda t: f"{(last - t) / freq * 1000:10.3f} ms before the end" if t else "never"
    out = [f"last sign of life {(last - start) / freq:.3f} s after the recorder started"]
    for i, c in enumerate(cpus):
        busy = "in the interrupt" if c[0] > c[6] else "idle since" if c[7] > c[0] else "running"
        when = ago(c[7]) if busy == "idle since" else ""
        out.append(f"cpu{i}: last interrupt {c[4] & 0xffffffff} {ago(c[0])}, pc=0x{c[1]:x} lr=0x{c[2]:x} sp=0x{c[3]:x} "
                   f"cpsr=0x{c[4] >> 32:x} thread=0x{c[5]:x}; {busy} {when}".rstrip())
    for name, d in zip(DEVICES, devs):
        if d[0]:
            state = "NOT FINISHED" if d[0] > d[2] else "finished"
            out.append(f"{name}: {'write' if d[1] >> 40 & 1 else 'read'} 0x{d[1] & 0xffffffff:x} (part {d[1] >> 32 & 0xff}) "
                       f"by MPIDR 0x{d[1] >> 48:x} {ago(d[0])}, {state}")
    ring = rec[TEXT:]
    if nxt <= len(ring):
        text = ring[:nxt]
    else:
        cut = nxt % len(ring)
        text = ring[cut:] + ring[:cut]
    out.append(f"--- the last {min(text_bytes, len(text))} of {nxt} bytes of log ---")
    return "\n".join(out) + "\n" + text[-text_bytes:].decode("latin-1")


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument("--raw")
    p.add_argument("--save")
    p.add_argument("--text", type=int, default=6000)
    a = p.parse_args()
    if a.raw:
        raw = open(a.raw, "rb").read()
    else:
        serial = os.environ.get("B2L_SERIAL")
        if not serial:
            sys.exit("set B2L_SERIAL to the adb serial of the phone (see `adb devices`)")
        raw = subprocess.run(["adb", "-s", serial, "exec-out", "cat /proc/last_kmsg"],
                             check=True, stdout=subprocess.PIPE).stdout
    if a.save:
        open(a.save, "wb").write(raw)
    rec = find(raw)
    if rec is None:
        sys.exit(f"no record in {len(raw)} bytes")
    print(report(rec, a.text))


if __name__ == "__main__":
    main()
