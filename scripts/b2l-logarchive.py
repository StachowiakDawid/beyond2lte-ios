#!/usr/bin/env python3
"""Make iOS's unified log, copied from the card, readable for the Mac's `log`.

usage: b2l-logarchive.py DIR.logarchive

DIR holds what iOS keeps in /private/var/db: the contents of `diagnostics`
(Persist, Special, timesync, version.plist, ...) and the directory `uuidtext`.
Moves the uuidtext files to where an archive has them and writes Info.plist.
Then:

  /usr/bin/log show --archive DIR.logarchive --start '2026-12-25 00:10:00' \\
      --info --debug --style compact --predicate 'process == "SpringBoard"'

(the full path matters in zsh, which has a `log` of its own). Such a log can
hold private information: keep it out of git.
"""
import datetime
import glob
import os
import plistlib
import struct
import sys
import uuid

BOOT, SYNC = 0xBBB0, 0x207354
SPARE_S = 1800  # the last time record is older than the last message


def boots(data):
    """[uuid, numerator, denominator, first wall time, last wall time, last ticks] per start."""
    out, at = [], 0
    while at + 32 <= len(data):
        if struct.unpack_from("<H", data, at)[0] == BOOT:
            size = struct.unpack_from("<H", data, at + 2)[0]
            num, den, wall = struct.unpack_from("<IIq", data, at + 24)
            if size < 40 or not num or not den:
                raise ValueError(f"bad start record at {at}")
            out.append([uuid.UUID(bytes=data[at + 8:at + 24]), num, den, wall, wall, 0])
            at += size
        elif struct.unpack_from("<I", data, at)[0] == SYNC and out:
            out[-1][5], out[-1][4] = struct.unpack_from("<Qq", data, at + 8)
            at += 32
        else:
            raise ValueError(f"unknown time record at {at}")
    if not out:
        raise ValueError("no start in the time records")
    return out


def info(all_boots, source):
    first, last = all_boots[0], all_boots[-1]
    ticks = SPARE_S * 1_000_000_000 * last[2] // last[1]
    oldest = {"ContinuousTime": 0, "UUID": str(first[0]).upper(), "WallTime": first[3]}
    out = {
        "OSArchiveVersion": 5,
        "ArchiveIdentifier": str(uuid.uuid4()).upper(),
        "SourceIdentifier": source,
        "EndTimeRef": {"ContinuousTime": last[5] + ticks, "UUID": str(last[0]).upper(),
                       "WallTime": last[4] + SPARE_S * 1_000_000_000},
    }
    for kind in ("Live", "Persist", "Special", "Signpost", "HighVolume"):
        out[kind + "Metadata"] = {"OldestTimeRef": oldest}
    return out


def main():
    if len(sys.argv) != 2:
        sys.exit(__doc__)
    top = sys.argv[1]
    data = b"".join(open(p, "rb").read() for p in sorted(glob.glob(top + "/timesync/*.timesync")))
    found = boots(data)
    with open(top + "/version.plist", "rb") as f:
        source = plistlib.load(f)["Identifier"]
    text = top + "/uuidtext"
    if os.path.isdir(text):
        for name in os.listdir(text):
            if os.path.exists(f"{top}/{name}"):
                sys.exit(f"{top}/{name} exists already")
        for name in os.listdir(text):
            os.rename(f"{text}/{name}", f"{top}/{name}")
        os.rmdir(text)
    with open(top + "/Info.plist", "wb") as f:
        plistlib.dump(info(found, source), f)
    for b in found[-5:]:
        print(b[0], *(datetime.datetime.fromtimestamp(t / 1e9).strftime("%F %T") for t in b[3:5]))


if __name__ == "__main__":
    main()
