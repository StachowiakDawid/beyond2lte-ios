#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause
"""Staging the GLES compositor library into a prepared root.

Runs the real helper of scripts/prepare-ios-root.py on a scratch directory:
the library lands at the path the kernel looks for (b2l_gles_seed.h), with
the mode the kernel insists on, --dry-run writes nothing, --verify accepts
only the same bytes and metadata, and something that is not an arm64e dylib
is refused. Ownership is this user's here; the script uses root's.
"""
from pathlib import Path
import importlib.util, os, re, stat, tempfile
ROOT = Path(__file__).resolve().parents[1]
spec = importlib.util.spec_from_file_location('prepare', ROOT / 'scripts/prepare-ios-root.py')
prepare = importlib.util.module_from_spec(spec)
spec.loader.exec_module(prepare)
seed = (ROOT / 'xnu-overlay/bsd/kern/b2l_gles_seed.h').read_text()
assert '/' + prepare.GLES_LIBRARY == re.search(r'#define B2L_GLES_ROOT_LIBRARY\s+"([^"]+)"', seed)[1]
uid, gid = os.getuid(), os.getgid()
# cputype ARM64, subtype arm64e with the ABI bit, filetype dylib.
header = bytes.fromhex('cffaedfe') + (0x0100000c).to_bytes(4, 'little') + (0x80000002).to_bytes(4, 'little') + \
    (6).to_bytes(4, 'little') + bytes(16)
library_bytes = header + bytes(range(256)) * 16


def expect_refusal(action):
    try:
        action()
    except ValueError:
        return
    raise AssertionError('accepted')


with tempfile.TemporaryDirectory() as tmp:
    tmp = Path(tmp)
    image = tmp / 'root'
    (image / 'usr').mkdir(parents=True)
    os.chmod(image / 'usr', 0o755)
    library = tmp / 'libb2l-gles.dylib'
    library.write_bytes(library_bytes)
    target = image / prepare.GLES_LIBRARY

    dry = prepare.Root(image, dry_run=True)
    assert prepare.gles_library(dry, library, uid, gid) == len(library_bytes)
    assert not (image / 'usr/local').exists()
    assert [a['action'] for a in dry.actions] == ['directory', 'directory', 'file']

    real = prepare.Root(image)
    # directory() makes root-owned directories; here they are ours.
    real.directory = lambda relative, uid_=uid, gid_=gid, mode=0o755: prepare.Root.directory(real, relative, uid, gid, mode)
    prepare.gles_library(real, library, uid, gid)
    assert target.read_bytes() == library_bytes and stat.S_IMODE(target.stat().st_mode) == 0o755
    assert not [p for p in target.parent.iterdir() if p.name.startswith('.b2l-')]
    # Again: replaced in place, same result.
    prepare.gles_library(real, library, uid, gid)
    assert target.read_bytes() == library_bytes

    def verify():
        check = prepare.Root(image, verify=True)
        check.directory = lambda relative, uid_=uid, gid_=gid, mode=0o755: prepare.Root.directory(check, relative, uid, gid, mode)
        prepare.gles_library(check, library, uid, gid)

    verify()
    target.write_bytes(library_bytes[:-1] + b'\x00')
    os.chmod(target, 0o755)
    expect_refusal(verify)
    target.write_bytes(library_bytes)
    os.chmod(target, 0o775)                     # group-writable: the kernel would refuse it too
    expect_refusal(verify)
    os.chmod(target, 0o755)
    verify()

    for wrong in (b'', b'not a library at all, just text ' * 4,
                  header[:8] + (0x80000000).to_bytes(4, 'little') + header[12:] + bytes(64),   # plain arm64
                  header[:12] + (2).to_bytes(4, 'little') + header[16:] + bytes(64)):          # an executable
        library.write_bytes(wrong)
        expect_refusal(lambda: prepare.gles_library(prepare.Root(image, dry_run=True), library, uid, gid))
print('prepare gles library tests passed')
