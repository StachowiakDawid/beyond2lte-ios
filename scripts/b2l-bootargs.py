#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause
"""Show or set the extra boot arguments on the SD card's b2largs partition.

The loader appends the text of that partition to its compiled-in command line
(common/boot/b2l_card_args.h has the format and the rules). This tool is the
writer; it is meant to run under Linux on the phone, or anywhere on an image
file. Python 3 standard library only.

  b2l-bootargs.py --dev /dev/disk/by-partlabel/b2largs                 # show
  b2l-bootargs.py --dev ... --set "b2l_gles=1 b2l_gles_flags=256"      # replace all
  b2l-bootargs.py --dev ... --add b2l_gpu_coherency=31                 # add or change one
  b2l-bootargs.py --dev ... --remove b2l_gles_flags                    # drop one
  b2l-bootargs.py --dev ... --clear                                    # no arguments
  b2l-bootargs.py --check "b2l_gles=1"                                 # rules only, no device

Without --set, --add, --remove or --clear the device is opened read-only.

A write touches the first 1024 bytes of the partition and nothing else. It is
refused unless the target is a regular file or a Linux block device whose GPT
name is b2largs, at least 4 KiB and at most 64 MiB, and unless what is there
now is blank or a block of this format (--init accepts anything else, for a
partition that held other data). The block is read back and compared.
"""
import argparse
import os
import re
import stat
import struct
import sys
import zlib

BLOCK = 1024
HEADER = 32
MAX_TEXT = 400
MAGIC = b"B2LARGS1"
MARKER = "b2l_card_args"
# Prefixes the loader refuses (b2l_card_args_reserved).
RESERVED = (
    "b2l_root", "b2l_unsealed", "b2l_native_cache", "b2l_cache_", "b2l_ufs_",
    "b2l_pacga", "b2l_arm64e", "b2l_precompiled", "b2l_userspace_bootstrap",
    "b2l_system_log", "b2l_sd_log", "b2l_wdt_", "b2l_run", MARKER,
)
NAME = re.compile(r"b2l_[a-z0-9_]+\Z")
VALUE = re.compile(r"[A-Za-z0-9_.,:+-]+\Z")
MIN_PARTITION = 4096
MAX_PARTITION = 64 << 20


class Refused(Exception):
    pass


def check_text(text):
    """Raise Refused unless the loader would accept this text."""
    if not text or len(text) > MAX_TEXT:
        raise Refused(f"the text must be 1..{MAX_TEXT} characters, this is {len(text)}")
    bad = sorted(set(re.findall(r"[^A-Za-z0-9_.,:+= -]", text)))
    if bad:
        raise Refused("characters not allowed: " + " ".join(repr(c) for c in bad))
    seen = set()
    for word in text.split(" "):
        name, eq, value = word.partition("=")
        if not word or not name:
            raise Refused("words are separated by single spaces, with none at either end")
        if not NAME.match(name):
            raise Refused(f"{name}: a name is b2l_ followed by a-z, 0-9 or _")
        if name.startswith(RESERVED):
            raise Refused(f"{name}: reserved, the card cannot set it")
        if eq and (not value or not VALUE.match(value)):
            raise Refused(f"{word}: a value is one or more of A-Z a-z 0-9 _ . , : + -")
        if name in seen:
            raise Refused(f"{name}: given twice")
        seen.add(name)
    return text


def encode(text):
    data = check_text(text).encode("ascii")
    block = MAGIC + struct.pack("<II", len(data), zlib.crc32(data) & 0xFFFFFFFF) + bytes(16) + data
    return block + bytes(BLOCK - len(block))


def decode(block):
    """('blank', None), ('valid', text) or ('invalid', reason)."""
    if len(block) != BLOCK:
        return "invalid", "short read"
    if not any(block):
        return "blank", None
    if block[:8] != MAGIC:
        return "invalid", "no B2LARGS1 block (other data)"
    length, crc = struct.unpack_from("<II", block, 8)
    if not 1 <= length <= MAX_TEXT:
        return "invalid", f"length {length}"
    if any(block[16:HEADER]) or any(block[HEADER + length:]):
        return "invalid", "bytes outside the text are not zero"
    data = block[HEADER:HEADER + length]
    if zlib.crc32(data) & 0xFFFFFFFF != crc:
        return "invalid", "checksum"
    try:
        return "valid", check_text(data.decode("ascii"))
    except (Refused, UnicodeDecodeError) as error:
        return "invalid", str(error)


def partition_name(path):
    """GPT name of a Linux block device from sysfs, or None if unknown."""
    try:
        status = os.stat(path)
        uevent = f"/sys/dev/block/{os.major(status.st_rdev)}:{os.minor(status.st_rdev)}/uevent"
        with open(uevent, encoding="ascii", errors="replace") as handle:
            for line in handle:
                if line.startswith("PARTNAME="):
                    return line.strip().split("=", 1)[1]
    except OSError:
        pass
    return None


def target_check(path, fd, writing):
    status = os.fstat(fd)
    size = os.lseek(fd, 0, os.SEEK_END)
    if stat.S_ISBLK(status.st_mode):
        name = partition_name(path)
        if name is None or name.lower() != "b2largs":
            raise Refused(f"{path}: block device whose GPT name is {name!r}, not b2largs")
    elif not stat.S_ISREG(status.st_mode):
        raise Refused(f"{path}: neither a block device nor a regular file")
    if size < MIN_PARTITION or (writing and size > MAX_PARTITION):
        raise Refused(f"{path}: {size} bytes; a b2largs partition is 4 KiB to 64 MiB")
    return size


def merge(text, add, remove):
    words = text.split(" ") if text else []
    for name in remove:
        if not any(w.partition("=")[0] == name for w in words):
            raise Refused(f"{name}: not set")
        words = [w for w in words if w.partition("=")[0] != name]
    for word in add:
        name = word.partition("=")[0]
        if any(w.partition("=")[0] == name for w in words):
            words = [word if w.partition("=")[0] == name else w for w in words]
        else:
            words.append(word)
    return " ".join(words)


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--dev", help="the b2largs partition (block device) or an image file")
    parser.add_argument("--set", metavar="TEXT", help="replace the arguments with TEXT")
    parser.add_argument("--add", metavar="NAME[=VALUE]", action="append", default=[],
                        help="add one argument, or change its value (repeatable)")
    parser.add_argument("--remove", metavar="NAME", action="append", default=[], help="drop one argument (repeatable)")
    parser.add_argument("--clear", action="store_true", help="write a blank block: no arguments")
    parser.add_argument("--init", action="store_true",
                        help="with a write: accept a partition that holds data of another kind")
    parser.add_argument("--check", metavar="TEXT", help="only check TEXT against the rules")
    args = parser.parse_args()
    try:
        if args.check is not None:
            check_text(args.check)
            print(f"ok: {len(args.check)} of {MAX_TEXT} characters")
            return 0
        if not args.dev:
            parser.error("--dev is required")
        writing = args.set is not None or args.add or args.remove or args.clear
        if sum([args.set is not None, bool(args.add or args.remove), args.clear]) > 1:
            parser.error("--set, --add/--remove and --clear exclude each other")
        if args.init and not writing:
            parser.error("--init goes with a write")
        fd = os.open(args.dev, (os.O_RDWR | getattr(os, "O_SYNC", 0)) if writing else os.O_RDONLY)
        try:
            target_check(args.dev, fd, writing)
            state, detail = decode(os.pread(fd, BLOCK, 0))
            if not writing:
                if state == "valid":
                    print(detail)
                    return 0
                print("no arguments set (blank)" if state == "blank" else f"invalid block, the loader ignores it: {detail}",
                      file=sys.stderr)
                return 0 if state == "blank" else 1
            if state == "invalid" and not args.init:
                raise Refused(f"{args.dev} holds something else ({detail}); --init overwrites its first 1024 bytes")
            if args.clear:
                block, text = bytes(BLOCK), ""
            else:
                if args.set is not None:
                    text = check_text(args.set)     # an empty --set is refused: --clear says it
                else:
                    text = merge(detail if state == "valid" else "", args.add, args.remove)
                block = encode(text) if text else bytes(BLOCK)
            if os.pwrite(fd, block, 0) != BLOCK:
                raise Refused("short write")
            os.fsync(fd)
            if os.pread(fd, BLOCK, 0) != block:
                raise Refused("read back differs from what was written")
            print(f"written: {text}" if text else "written: blank (no arguments)")
            return 0
        finally:
            os.close(fd)
    except Refused as error:
        print(f"refused: {error}", file=sys.stderr)
        return 2
    except OSError as error:
        print(f"error: {error}", file=sys.stderr)
        return 2


if __name__ == "__main__":
    sys.exit(main())
