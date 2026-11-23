#!/usr/bin/env python3
"""SD card boot arguments: the writer (scripts/b2l-bootargs.py) against the
loader's checker (common/boot/b2l_card_args.h), and how both are wired in."""
import importlib.util
import os
import re
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
TOOL = ROOT / "scripts/b2l-bootargs.py"
spec = importlib.util.spec_from_file_location("b2l_bootargs", TOOL)
tool = importlib.util.module_from_spec(spec)
spec.loader.exec_module(tool)

header = (ROOT / "common/boot/b2l_card_args.h").read_text()
loader = (ROOT / "uefi/XnuLoader/XnuLoader.c").read_text()

# One format, two implementations: the constants agree.
for name, value in (("BLOCK", tool.BLOCK), ("HEADER", tool.HEADER), ("MAX", tool.MAX_TEXT)):
    assert int(re.search(rf"#define B2L_CARD_ARGS_{name}\s+(\d+)U", header)[1]) == value, name
table = header[header.index("static const char *const prefixes[]"):]
table = table[:table.index("};")].replace("B2L_CARD_ARGS_MARKER", '"b2l_card_args"')
assert tuple(re.findall(r'"([a-z0-9_]+)"', table)) == tool.RESERVED

# The loader's line, as compiled in. Its names are what the card cannot set
# again, and the longest line must leave room for the longest block.
literal = "".join(re.findall(r'"((?:[^"\\]|\\.)*)"', loader[loader.index('"-v debug=0x14e'):loader.index('SdRoot ? "b2l-sd"')]))
run = re.search(r'AsciiSPrint\(RunArgs, sizeof\(RunArgs\), "([^"]+)"', loader)[1]
longest = literal.replace("%a", "b2l-userdata") + run.replace("%u", "4294967295")
assert len(longest) + len(" b2l_card_args=0 ") + tool.MAX_TEXT + 1 <= 1024, len(longest)
assert int(re.search(r"CHAR8 RunArgs\[(\d+)\]", loader)[1]) > len(run.replace("%u", "4294967295"))
fixed = [word.partition("=")[0] for word in longest.split()]
# After the run arguments, last on the line, and only with a card handed over.
tail = loader[loader.index("Status = AsciiStrCatS(Args->command_line, sizeof(Args->command_line), RunArgs);"):]
assert tail.index("if (SdBlocks) {") < tail.index("b2l_card_args_apply(Args->command_line, sizeof(Args->command_line)") < tail.index("Entry = Base + Mach.entry")
assert "AsciiStrCatS(Args->command_line" not in tail[tail.index("b2l_card_args_apply"):]
# The loader only reads the card.
sd = (ROOT / "uefi/XnuLoader/SdCard.c").read_text()
assert "WriteDisk" not in sd and "WriteBlocks" not in sd and "WriteDisk" not in loader
assert 'L"b2largs"' in sd and "mArgsCount != 1" in sd and "mArgsBytes < 4096" in sd
assert "B2L_CARD_ARGS_BLOCK, Block)" in sd
# Both builds get the header; the kernel reports the outcome in its log.
assert 'common/boot/' in (ROOT / "scripts/build-efi.sh").read_text()
assert '"$repo_root/common/boot/"*' in (ROOT / "scripts/prepare-xnu.sh").read_text()
assert "b2l_card_args.h" in (ROOT / "uefi/XnuLoader/XnuLoader.inf").read_text()
expert = (ROOT / "xnu-overlay/iokit/Kernel/arm/B2LPlatformExpert.cpp").read_text()
assert "b2l_card_args_find(PE_boot_args(), &text, &length)" in expert
assert 'B2L ARGS: card arguments applied: %.*s' in expert
assert expert.index("b2l_card_args_report();") < expert.index("b2l_power_init();\n\tb2l_usb_start")

with tempfile.TemporaryDirectory() as tmp:
    tmp = Path(tmp)
    exe = tmp / "card_args_test"
    subprocess.run(["clang", "-std=c11", "-Wall", "-Wextra", "-Werror", "-fsanitize=address,undefined",
                    str(ROOT / "tests/card_args_test.c"), "-o", str(exe)], check=True)
    assert subprocess.run([str(exe)], capture_output=True, text=True).stdout.strip() == "card arguments: PASS"

    def loader_says(block, line="-v rd=b2l-sd"):
        path = tmp / "block.bin"
        path.write_bytes(block)
        out = subprocess.run([str(exe), str(path), line], capture_output=True, text=True, check=True).stdout.split("\n")
        return int(out[0]), out[1]

    def raw(text):
        """A block with a correct header whatever the text, as a careless writer would make it."""
        data = text.encode("latin-1")
        import struct, zlib
        block = b"B2LARGS1" + struct.pack("<II", len(data), zlib.crc32(data) & 0xFFFFFFFF) + bytes(16) + data
        return block + bytes(max(0, 1024 - len(block)))

    good = ["b2l_gles=1", "b2l_gles=1 b2l_gles_flags=256", "b2l_gpu_coherency=31 b2l_gpu_pt_sh=3",
            "b2l_gles=1 b2l_gles_flags=240 b2l_gpu_idle_ms=500 b2l_gles_heap_mb=64", "b2l_diag",
            "b2l_x=A-b_c.d,e:f+1", "b2l_x=" + "a" * (tool.MAX_TEXT - 6)]
    bad = ["", " b2l_gles=1", "b2l_gles=1 ", "b2l_gles=1  b2l_x=1", "b2l_gles=", "=1", "b2l_x=1=2", "debug=0x14e",
           "-v", "rd=md0", "B2L_gles=1", "b2l_=1", "b2l=1", "b2l_gles=1 b2l_gles=0", "b2l_x=a/b", "b2l_x=1\n",
           "b2l_x=é", "b2l_root_rw=0", "b2l_wdt_count=1", "b2l_run=1", "b2l_card_args=0", "b2l_cache_reclaim=1",
           "b2l_native_cache=0", "b2l_sd_log=0", "b2l_pacga_keyless=0", "b2l_x=" + "a" * (tool.MAX_TEXT - 5)]
    for text in good:
        assert tool.check_text(text) == text
        status, line = loader_says(tool.encode(text))
        assert status == 0 and line == "-v rd=b2l-sd b2l_card_args=0 " + text, (text, status)
        assert tool.decode(tool.encode(text)) == ("valid", text)
    for text in bad:
        try:
            tool.check_text(text)
        except tool.Refused:
            pass
        else:
            raise AssertionError(f"writer accepts {text!r}")
        if text and len(text.encode("latin-1", "replace")) <= 992:
            status, line = loader_says(raw(text))
            assert status not in (0, 1) and line == f"-v rd=b2l-sd b2l_card_args={status}", (text, status, line)
            assert tool.decode(raw(text))[0] == "invalid", text
    # Every name on the loader's real line is refused by the loader when the card repeats it.
    for name in fixed:
        if name.startswith("b2l_") and not name.startswith(tool.RESERVED):
            status, _ = loader_says(tool.encode(name + "=1"), longest)
            assert status == 10, name
    # ... and the arguments this channel exists for are not among them.
    for name in ("b2l_gles", "b2l_gles_flags", "b2l_gles_retry", "b2l_gles_heap_mb", "b2l_gles_bo_mb", "b2l_gpu_coherency",
                 "b2l_gpu_pt_sh", "b2l_gpu_as_flush", "b2l_gpu_idle_ms", "b2l_gpu_ui", "b2l_gpu", "b2l_gpu_khz"):
        assert name not in fixed, name
    status, line = loader_says(tool.encode("b2l_gles=1 b2l_gles_flags=256 b2l_gpu_coherency=31"), longest)
    assert status == 0 and line.endswith(" b2l_card_args=0 b2l_gles=1 b2l_gles_flags=256 b2l_gpu_coherency=31") and len(line) < 1024
    assert loader_says(bytes(1024)) == (1, "-v rd=b2l-sd b2l_card_args=1")

    # The command line tool on an image file.
    image = tmp / "b2largs.img"
    image.write_bytes(bytes(1 << 20))

    def run(*args, dev=image):
        return subprocess.run([sys.executable, str(TOOL)] + (["--dev", str(dev)] if dev else []) + list(args),
                              capture_output=True, text=True)

    r = run()
    assert r.returncode == 0 and "no arguments set" in r.stderr and not r.stdout
    r = run("--set", "b2l_gles=1 b2l_gles_flags=256")
    assert r.returncode == 0 and r.stdout.strip() == "written: b2l_gles=1 b2l_gles_flags=256", r.stderr
    data = image.read_bytes()
    assert len(data) == 1 << 20 and not any(data[1024:]) and loader_says(data[:1024])[0] == 0
    assert run().stdout.strip() == "b2l_gles=1 b2l_gles_flags=256"
    assert run("--add", "b2l_gpu_coherency=31", "--add", "b2l_gles_flags=0").stdout.strip() == \
        "written: b2l_gles=1 b2l_gles_flags=0 b2l_gpu_coherency=31"
    assert run("--remove", "b2l_gles_flags").stdout.strip() == "written: b2l_gles=1 b2l_gpu_coherency=31"
    r = run("--remove", "b2l_gles_flags")
    assert r.returncode == 2 and "not set" in r.stderr
    before = image.read_bytes()
    for refused in (["--set", "b2l_root_rw=0"], ["--set", "debug=1"], ["--add", "b2l_gles=1 x"], ["--set", ""],
                    ["--add", "b2l_wdt_count=1"]):
        r = run(*refused)
        assert r.returncode == 2 and r.stderr.startswith("refused:"), (refused, r.stderr)
        assert image.read_bytes() == before, refused
    assert run("--remove", "b2l_gles", "--remove", "b2l_gpu_coherency").stdout.strip() == "written: blank (no arguments)"
    assert not any(image.read_bytes())
    assert run("--set", "b2l_gles=1").returncode == 0 and run("--clear").returncode == 0 and not any(image.read_bytes())
    assert run("--set", "b2l_gles=1", "--clear").returncode == 2        # argparse error
    # Showing opens read-only: it works on a file nobody may write.
    assert run("--set", "b2l_gles=1").returncode == 0
    os.chmod(image, 0o444)
    assert run().stdout.strip() == "b2l_gles=1"
    if os.geteuid() != 0:
        assert run("--clear").returncode == 2
    os.chmod(image, 0o644)
    # Data of another kind is left alone unless --init says otherwise; a
    # damaged block is shown as invalid.
    foreign = tmp / "foreign.img"
    foreign.write_bytes(b"H+\x00\x04" + bytes(range(256)) * 16)
    before = foreign.read_bytes()
    r = run("--set", "b2l_gles=1", dev=foreign)
    assert r.returncode == 2 and "--init" in r.stderr and foreign.read_bytes() == before
    r = run(dev=foreign)
    assert r.returncode == 1 and "invalid block" in r.stderr
    assert run("--set", "b2l_gles=1", "--init", dev=foreign).returncode == 0
    after = foreign.read_bytes()
    assert after[1024:] == before[1024:] and loader_says(after[:1024])[0] == 0
    assert run("--init", dev=foreign).returncode == 2
    # Size: not a partition of this kind.
    small = tmp / "small.img"
    small.write_bytes(bytes(1024))
    assert run(dev=small).returncode == 2
    large = tmp / "large.img"
    with open(large, "wb") as handle:
        handle.truncate((64 << 20) + 4096)
    assert run("--set", "b2l_gles=1", dev=large).returncode == 2 and run(dev=large).returncode == 0
    # A device node that is not a b2largs partition is refused before any read.
    r = run("--set", "b2l_gles=1", dev=Path("/dev/null"))
    assert r.returncode == 2
    # Rules only.
    assert run("--check", "b2l_gles=1", dev=None).returncode == 0
    assert run("--check", "rd=md0", dev=None).returncode == 2
print("card argument tests passed")
