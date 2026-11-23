#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause
"""Set the GPT name of one partition, e.g. b2lroot for the SD card root.

The kernel and the loader find the card's root by GPT partition name. macOS
diskutil leaves that name empty for an HFS partition and its gpt(8) refuses
to write labels, so this tool rewrites just the name field of one entry and
the four checksums that cover it (primary and backup table and header).

Without --write it only prints what it found and what it would change. Both
GPT copies must be valid and identical first; nothing else on the disk is
read or written. Run it on an unmounted card (diskutil unmountDisk) or on an
image file. It refuses whole-disk sizes that do not match the GPT.

  scripts/label-gpt-partition.py /dev/rdiskN 2 b2lroot            # dry run
  sudo scripts/label-gpt-partition.py /dev/rdiskN 2 b2lroot --write
"""
import argparse
import os
import struct
import sys
import zlib

SECTOR = 512


class Refused(Exception):
    pass


def read(fd, lba, count):
    data = os.pread(fd, count * SECTOR, lba * SECTOR)
    if len(data) != count * SECTOR:
        raise Refused(f"short read at block {lba}")
    return data


def header(block, own, what):
    if block[:8] != b"EFI PART" or struct.unpack_from("<I", block, 8)[0] != 0x00010000:
        raise Refused(f"{what} GPT header missing")
    size, crc = struct.unpack_from("<II", block, 12)
    if size != 92 or zlib.crc32(block[:16] + b"\0\0\0\0" + block[20:size]) != crc:
        raise Refused(f"{what} GPT header checksum")
    this, other, first, last = struct.unpack_from("<QQQQ", block, 24)
    table, = struct.unpack_from("<Q", block, 72)
    entries, entry_size, table_crc = struct.unpack_from("<III", block, 80)
    if this != own or entry_size != 128 or not 1 <= entries <= 256 or first > last:
        raise Refused(f"{what} GPT header geometry")
    return {"other": other, "first": first, "last": last, "table": table,
            "entries": entries, "table_crc": table_crc, "guid": block[56:72]}


def name_of(entry):
    return entry[56:128].decode("utf-16-le").split("\0", 1)[0]


def plan(fd, index, name):
    """Validate both copies; return (writes, description lines)."""
    primary_block = read(fd, 1, 1)
    primary = header(primary_block, 1, "primary")
    backup_lba = primary["other"]
    backup_block = read(fd, backup_lba, 1)
    backup = header(backup_block, backup_lba, "backup")
    if backup["other"] != 1 or any(primary[k] != backup[k] for k in ("first", "last", "entries", "table_crc", "guid")):
        raise Refused("primary and backup GPT disagree")
    sectors = (primary["entries"] * 128 + SECTOR - 1) // SECTOR
    if primary["table"] != 2 or backup["table"] != backup_lba - sectors:
        raise Refused("unexpected GPT table position")
    table = bytearray(read(fd, 2, sectors))
    used = primary["entries"] * 128
    if bytes(table) != read(fd, backup["table"], sectors) or zlib.crc32(table[:used]) != primary["table_crc"]:
        raise Refused("GPT tables differ or fail their checksum")
    if not 1 <= index <= primary["entries"]:
        raise Refused("no such partition entry")
    at = (index - 1) * 128
    entry = bytes(table[at:at + 128])
    if entry[:16] == bytes(16):
        raise Refused(f"partition {index} is unused")
    encoded = name.encode("utf-16-le")
    if not name or len(encoded) > 70 or not all(32 < ord(c) < 127 for c in name):
        raise Refused("name must be 1-35 printable ASCII characters without spaces")
    lines = []
    for i in range(primary["entries"]):
        other = bytes(table[i * 128:(i + 1) * 128])
        if other[:16] == bytes(16):
            continue
        first, last = struct.unpack_from("<QQ", other, 32)
        lines.append(f"  {i + 1:3d}  first {first:>12d}  blocks {last - first + 1:>12d}  name \"{name_of(other)}\"")
        if i + 1 != index and name_of(other).lower() == name.lower():
            raise Refused(f"partition {i + 1} already carries the name {name}")
    table[at + 56:at + 128] = encoded.ljust(72, b"\0")
    crc = zlib.crc32(table[:used])
    writes = [(2, bytes(table)), (backup["table"], bytes(table))]
    for lba, block in ((1, primary_block), (backup_lba, backup_block)):
        block = bytearray(block)
        struct.pack_into("<I", block, 88, crc)
        struct.pack_into("<I", block, 16, 0)
        struct.pack_into("<I", block, 16, zlib.crc32(block[:92]))
        writes.append((lba, bytes(block)))
    lines.append(f"partition {index}: name \"{name_of(entry)}\" -> \"{name}\"")
    return writes, lines, backup_lba


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("disk", help="Whole-disk device (e.g. /dev/rdisk9) or image file with 512-byte sectors")
    parser.add_argument("index", type=int, help="One-based GPT entry number")
    parser.add_argument("name")
    parser.add_argument("--write", action="store_true", help="Apply the change; default is a dry run")
    args = parser.parse_args()
    fd = os.open(args.disk, os.O_RDWR if args.write else os.O_RDONLY)
    try:
        writes, lines, backup_lba = plan(fd, args.index, args.name)
        print("\n".join(lines))
        if not args.write:
            print("dry run: nothing written (add --write)")
            return 0
        for lba, data in writes:
            if os.pwrite(fd, data, lba * SECTOR) != len(data):
                raise Refused(f"short write at block {lba}; check the disk before using it")
        os.fsync(fd)
        # Prove the result with the same validation that guarded the change.
        _, after, _ = plan(fd, args.index, args.name)
        if not after[-1].endswith(f'"{args.name}" -> "{args.name}"'):
            raise Refused("verification after the write failed")
        print(f"written and verified: primary table and header, backup at block {backup_lba}")
        return 0
    except Refused as error:
        print(f"refused: {error}", file=sys.stderr)
        return 1
    finally:
        os.close(fd)


if __name__ == "__main__":
    sys.exit(main())
