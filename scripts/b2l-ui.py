#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause
"""See and drive a running iOS over the kernel's ADB shell.

  b2l-ui.py [--serial S] shot OUT.png [DIV]    the screen at 1/DIV of its size (2-8, default 3)
  b2l-ui.py [--serial S] do COMMAND ... [-o OUT.png]
                                               shell commands in order ("tap 720 1400",
                                               "key home", "sleep 800"), then a picture
Coordinates are pixels of the 1440x2904 display: those of a picture times DIV.
"""
import argparse, re, struct, subprocess, zlib


def adb(serial, command, raw=False):
    out = subprocess.run(['adb', '-s', serial, 'exec-out', command], capture_output=True, timeout=90, check=True).stdout
    return out if raw else out.decode('utf-8', 'replace').strip()


def png(path, w, h, rgb565):
    v = struct.unpack('<%dH' % (w * h), rgb565)
    rows = bytearray()
    for y in range(h):
        rows.append(0)
        for p in v[y * w:(y + 1) * w]:
            r, g, b = p >> 11, p >> 5 & 63, p & 31
            rows += bytes((r << 3 | r >> 2, g << 2 | g >> 4, b << 3 | b >> 2))

    def chunk(kind, data):
        return struct.pack('>I', len(data)) + kind + data + struct.pack('>I', zlib.crc32(kind + data))
    with open(path, 'wb') as f:
        f.write(b'\x89PNG\r\n\x1a\n' + chunk(b'IHDR', struct.pack('>IIBBBBB', w, h, 8, 2, 0, 0, 0)) +
                chunk(b'IDAT', zlib.compress(bytes(rows), 6)) + chunk(b'IEND', b''))


def shot(serial, path, div=3):
    said = adb(serial, 'screen %d' % div)
    m = re.match(r'screen (\d+) (\d+) rgb565 (\d+) bytes', said)
    if not m:
        raise SystemExit('no picture: ' + said)
    w, h, size = map(int, m.groups())
    data = b''
    while len(data) < size:
        part = adb(serial, 'pixels %d' % len(data), raw=True)
        if not part:
            raise SystemExit('the picture ended at %d of %d bytes' % (len(data), size))
        data += part
    if len(data) != size or size != w * h * 2:
        raise SystemExit('wrong picture size %d for %dx%d' % (len(data), w, h))
    png(path, w, h, data)
    print(path, said)


if __name__ == '__main__':
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument('--serial', default='b2l-beyond2lte')
    sub = p.add_subparsers(dest='what', required=True)
    s = sub.add_parser('shot'); s.add_argument('out'); s.add_argument('div', nargs='?', type=int, default=3)
    s = sub.add_parser('do'); s.add_argument('commands', nargs='+'); s.add_argument('-o', '--out')
    a = p.parse_args()
    if a.what == 'do':
        for c in a.commands:
            print(c, '->', adb(a.serial, c))
    if a.out:
        shot(a.serial, a.out, getattr(a, 'div', 3))
