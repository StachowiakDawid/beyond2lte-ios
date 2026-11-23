#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""The card's b2llog partition: the actual kernel-side C code under ASan/UBSan
writes a partition image, and scripts/pull-b2l-log.py --raw has to read it.
Synthetic data only; no device is accessed."""
import hashlib
import json
import os
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
PULL = ROOT / "scripts/pull-b2l-log.py"
MIB = 1024 * 1024


def pull(*args, ok=True):
    result = subprocess.run([sys.executable, str(PULL), *map(str, args)],
                            stdout=subprocess.PIPE, stderr=subprocess.PIPE)
    assert (result.returncode == 0) == ok, result.stderr.decode()
    return result


def main():
    arm, dev = ROOT / "xnu-overlay/osfmk/arm64", ROOT / "xnu-overlay/bsd/dev"
    with tempfile.TemporaryDirectory() as temp:
        temp = Path(temp)
        subprocess.run([os.environ.get("CC", "clang"), "-std=c11", "-Wall", "-Wextra", "-Werror", "-g",
                        "-fsanitize=address,undefined", "-DB2L_UFS_HOST_TEST",
                        "-DB2L_LOG_TEXT_CAPACITY=256", f"-I{arm}", f"-I{dev}",
                        str(ROOT / "tests/test-sd-log.c"), str(dev / "b2l_sd_log.c"),
                        str(dev / "b2l_ufs_core.c"), str(arm / "b2l_log_core.c"),
                        "-o", str(temp / "sd-log")], check=True)
        image = temp / "b2llog.img"
        print(subprocess.check_output([str(temp / "sd-log"), str(image)], text=True).strip())
        image.chmod(0o400)
        before = hashlib.sha256(image.read_bytes()).hexdigest()

        listing = json.loads(pull("--raw", image, "--list").stdout)
        assert listing["slots"] == 3 and listing["partition_bytes"] == image.stat().st_size
        assert listing["device_writes"] is False
        # Boot 3's superblock was torn in the fixture; 4 and 5 are intact.
        assert sorted(listing["superblocks"]) == [4, 5] and listing["current_boot"] == 5
        boots = {b["boot"]: b for b in listing["boots"]}
        assert sorted(boots) == [3, 4, 5]
        assert (boots[3]["slot"], boots[4]["slot"], boots[5]["slot"]) == (2, 0, 1)
        assert all(b["logging"] and not b["missing_positions"] for b in boots.values())
        # Slot 0 still holds 400 records of boot 1; none of them is boot 4's.
        assert boots[4]["valid_records"] == 2 and boots[4]["ignored_pages"] == 4092
        # Boot 5 overran its region: every page is its own, the oldest text is gone.
        assert boots[5]["valid_records"] == 4094 and boots[5]["first_sequence"] == 10 * 200
        assert boots[5]["end_sequence"] == (4094 + 10) * 200

        out = temp / "all.txt"
        summary = json.loads(pull("--raw", image, "--output", out).stdout)
        assert summary["boots"] == listing["boots"]
        text = out.read_bytes()
        marks = [line for line in text.split(b"\n") if line.startswith(b"===== B2L boot ")]
        assert [m.split()[3] for m in marks] == [b"3", b"4", b"5"]
        assert b"boot 3 line\nboot 3 line\nboot 3 line\n" in text
        assert text.count(b"boot 4 reuses slot 0\n") == 2 and b"boot 1 says" not in text
        assert b"[B2L LOG: earlier console bytes unavailable]" in text
        assert b"sequence gap" not in text and b"missing byte" not in text
        # An existing output is never replaced.
        assert b"already exists" in pull("--raw", image, "--output", out, ok=False).stderr

        last = pull("--raw", image, "--boot", "last")
        assert last.stdout.startswith(b"===== B2L boot 5 (slot 1, ") and b"boot 4" not in last.stdout
        assert json.loads(last.stderr)["current_boot"] == 5
        one = pull("--raw", image, "--boot", "4").stdout
        assert one == b"===== B2L boot 4 (slot 0, 42 bytes) =====\n" + b"boot 4 reuses slot 0\n" * 2
        assert b"not in the log" in pull("--raw", image, "--boot", "1", ok=False).stderr
        assert pull("--raw", image, "--serial", "x", ok=False).returncode
        assert hashlib.sha256(image.read_bytes()).hexdigest() == before

        # Both superblocks gone: the slots still decode, with a warning.
        data = bytearray(image.read_bytes())
        data[0:8192] = bytes(8192)
        (temp / "nosuper.img").write_bytes(data)
        result = pull("--raw", temp / "nosuper.img", "--list")
        assert b"no valid b2llog superblock" in result.stderr
        assert [b["boot"] for b in json.loads(result.stdout)["boots"]] == [3, 4, 5]
        # A blank partition and a wrong size.
        with (temp / "blank.img").open("wb") as f:
            f.truncate(33 * MIB)
        assert json.loads(pull("--raw", temp / "blank.img", "--list").stdout)["boots"] == []
        with (temp / "short.img").open("wb") as f:
            f.truncate(16 * MIB)
        assert b"not a b2llog partition" in pull("--raw", temp / "short.img", "--list", ok=False).stderr
    print("pull-b2l-log.py --raw: boots, stale records, region wrap, read-only: PASS")


if __name__ == "__main__":
    main()
