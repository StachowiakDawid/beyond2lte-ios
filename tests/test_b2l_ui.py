#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause
"""scripts/b2l-ui.py against a stand-in adb: parts put together, colours, order of commands, cut-off pictures."""
from pathlib import Path
import os, struct, subprocess, sys, tempfile, zlib
ROOT = Path(__file__).resolve().parents[1]
W, H = 100, 90                                   # 18000 bytes: two parts
FAKE = r'''#!%s
import struct, sys, os
assert sys.argv[1:4] == ['-s', 'S1', 'exec-out'], sys.argv
c = sys.argv[4]; open(os.environ['LOG'], 'a').write(c + '\n')
pic = struct.pack('<9000H', *([0xf800] + [0x07e0] * 8998 + [0x001f]))
if os.environ.get('CUT'): pic_sent = pic[:16384]
else: pic_sent = pic
if c.startswith('screen'): print('no picture, error 5' if os.environ.get('NONE') else 'screen 100 90 rgb565 18000 bytes, frames 7')
elif c.startswith('pixels '):
    o = int(c[7:]); sys.stdout.buffer.write(pic_sent[o:o + 16384])
else: print('ok')
''' % sys.executable


def run(tmp, *args, **env):
    log = Path(tmp) / 'log'; log.write_text('')
    r = subprocess.run([sys.executable, ROOT / 'scripts/b2l-ui.py', '--serial', 'S1', *args], capture_output=True, text=True,
                       env={**os.environ, 'PATH': tmp + ':' + os.environ['PATH'], 'LOG': str(log), **env})
    return r, log.read_text().split('\n')[:-1]


with tempfile.TemporaryDirectory() as tmp:
    adb = Path(tmp) / 'adb'; adb.write_text(FAKE); adb.chmod(0o755)
    out = Path(tmp) / 'o.png'
    r, log = run(tmp, 'do', 'key home', 'tap 1 2', '-o', str(out))
    assert r.returncode == 0, r.stderr
    assert log == ['key home', 'tap 1 2', 'screen 3', 'pixels 0', 'pixels 16384'], log
    b = out.read_bytes()
    assert b[:8] == b'\x89PNG\r\n\x1a\n' and struct.unpack('>II', b[16:24]) == (W, H)
    at = b.index(b'IDAT'); n = struct.unpack('>I', b[at - 4:at])[0]
    rows = zlib.decompress(b[at + 4:at + 4 + n])
    assert len(rows) == H * (1 + W * 3) and rows[:7] == bytes((0, 255, 0, 0, 0, 255, 0)) and rows[-3:] == bytes((0, 0, 255))
    out.unlink()
    r, log = run(tmp, 'shot', str(out), '4', CUT='1')
    assert r.returncode and 'ended at 16384 of 18000' in r.stderr and not out.exists() and log[0] == 'screen 4'
    r, log = run(tmp, 'shot', str(out), NONE='1')
    assert r.returncode and 'no picture' in r.stderr and not out.exists()
print('b2l-ui tests passed')
