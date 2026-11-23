#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause
"""Add microSD support to a disposable external Mu firmware work tree.

Mu-Silicium gained a DesignWare SD driver (SamsungPkg/Drivers/MshcDxe) after
the revision this port pins. This script takes that driver's files from one
pinned upstream commit of the same repository (they must already be fetched
into the work tree's object store; scripts/setup-firmware-tree.sh does that),
installs this repository's Exynos 9820 board library next to it and wires both
into the beyond2lte platform. No upstream driver source is stored here.

Upstream lines are changed at exact anchors: the firmware driver uses
programmed I/O (no DMA, and no read of the controller's security block); it
reports its tuning runs and the bus mode it reached to the board library
(B2lSdNoteTuning, B2lSdNoteCard: the record XnuLoader prints and hands to the
kernel); and, unless --uhs is given, the card is kept at 3.3 V class
signalling (no UHS voltage switch). With --uhs the voltage switch is allowed,
the board library supplies 1.8 V, and SDR104 asks for its 208 MHz limit so
that the board's divider lands on 201.5 MHz instead of half of it. Run it
again to switch --probe-only or --uhs on or off; every edit is applied once.
No device is accessed.
"""
import argparse
from pathlib import Path
import subprocess
import sys

UPSTREAM_COMMIT = "cc64daf0e05b7533995e4fd01e0f5043ec26c137"
DRIVER = "Silicon/Samsung/SamsungPkg/Drivers/MshcDxe"
DRIVER_FILES = ("MshcDxe.c", "MshcDxe.h", "MshcDxe.inf", "MshcDxe_CMD.h",
                "MshcHost.c", "MshcHost.h", "MshcMmc.c", "Source.txt")
BRIDGE = "Silicon/Samsung/SamsungPkg/Include/Library/MshcHostBridge.h"
BOARD = "Silicon/Samsung/S5E9820Pkg/Library/PlatformMshcLib"
MARK = "B2L SD"


class Refused(Exception):
    pass


def once(text, anchor, replacement, what):
    """Replace an anchor that must occur exactly once, or keep a prior edit."""
    if replacement in text:
        return text
    if text.count(anchor) != 1:
        raise Refused(f"{what}: expected exactly one anchor, found {text.count(anchor)}")
    return text.replace(anchor, replacement)


def upstream(root, commit, path):
    result = subprocess.run(["git", "-C", str(root), "show", f"{commit}:{path}"],
                            stdout=subprocess.PIPE, stderr=subprocess.DEVNULL)
    if result.returncode:
        raise Refused(f"{path} is not available at {commit}; fetch that commit into the work tree "
                      "(scripts/setup-firmware-tree.sh)")
    return result.stdout.decode()


def driver_policy(name, text, uhs=False):
    if name == "MshcDxe.c":
        anchor = "    Instance->Signature              = MSHC_INSTANCE_SIGNATURE;\n"
        if uhs:
            text = once(text, anchor, anchor +
                        f"    // {MARK}: UHS-I allowed; the board library supplies 1.8 V.\n"
                        "    Instance->SkipUhs                = FALSE;\n", "UHS policy")
            anchor = "Host->ClkSelTimingSdr104, MSHC_CLK_200M);"
            text = once(text, anchor, "Host->ClkSelTimingSdr104, 208000000); "
                        f"// {MARK}: SDR104 limit; the board divider gives 201.5 MHz", "SDR104 rate")
        else:
            text = once(text, anchor, anchor +
                        f"    // {MARK}: 3.3 V class signalling only; no UHS voltage switch is attempted.\n"
                        "    Instance->SkipUhs                = TRUE;\n", "UHS policy")
        anchor = '#include "MshcDxe.h"\n'
        text = once(text, anchor, anchor +
                    f"\n// {MARK}: outcome records kept by the board library (PlatformMshcLib).\n"
                    "VOID B2lSdNoteTuning (IN MSHC_HOST *Host, IN UINT32 Passed);\n"
                    "VOID B2lSdNoteCard (IN MSHC_HOST *Host, IN EFI_STATUS Status, IN BOOLEAN Offered, IN BOOLEAN At1V8);\n",
                    "note prototypes")
        anchor = "  if (Passed == 0) {\n"
        text = once(text, anchor, f"  B2lSdNoteTuning (&Instance->Controller.Host, Passed); // {MARK}\n\n" + anchor,
                    "tuning note")
        anchor = "  return MshcConfigureCard (Instance);\n"
        text = once(text, anchor,
                    f"  // {MARK}: the board library records the mode and clock reached.\n"
                    "  Status = MshcConfigureCard (Instance);\n"
                    "  B2lSdNoteCard (&Instance->Controller.Host, Status, Instance->CardInfo.SupportsUhs, "
                    "Instance->CardInfo.BusAt1V8);\n"
                    "  return Status;\n", "card note")
    if name == "MshcHost.c":
        text = once(text, "  UINT32     Security = MmioRead32 (Host->BaseAddress + MSHCI_MPSECURITY);\n",
                    f"  UINT32     Security = 0; // {MARK}: the security block is not read.\n", "security block read")
        begin = text.index("MshcInitDma (")
        anchor = "  Ctrl->DmaUsable = FALSE;\n"
        at = text.index(anchor, begin) + len(anchor)
        addition = (f"\n  // {MARK}: programmed I/O only in this bring-up.\n"
                    "  if (!Ctrl->DmaUsable) {\n    return;\n  }\n")
        if not text.startswith(addition, at):
            text = text[:at] + addition + text[at:]
    return text


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--mu", type=Path, required=True, help="Disposable Mu-Silicium build tree")
    parser.add_argument("--upstream-commit", default=UPSTREAM_COMMIT)
    parser.add_argument("--probe-only", action="store_true",
                        help="Board library only prints clock, pin and regulator state; the slot is left untouched")
    parser.add_argument("--uhs", action="store_true",
                        help="Allow the UHS-I voltage switch (SDR104/SDR50 at 1.8 V); default: high speed at 3.3 V")
    args = parser.parse_args()
    root = args.mu.resolve()
    repo = Path(__file__).resolve().parents[1]
    board_source = repo / "uefi/S5E9820PlatformMshcLib"
    platform = root / "Platforms/Samsung/beyond2ltePkg"
    paths = {
        "samsung": root / "Silicon/Samsung/SamsungPkg/SamsungPkg.dsc.inc",
        "soc": root / "Silicon/Samsung/S5E9820Pkg/S5E9820Pkg.dsc.inc",
        "dxe": platform / "Include/DXE.inc",
        "apriori": platform / "Include/APRIORI.inc",
        "memory": platform / "Library/MemoryMapLib/MemoryMapLib.c",
    }
    try:
        if root.name == "UEFI_beyond2lte" or not (root / "Mu_Basecore").is_dir():
            raise Refused("--mu must be a disposable Mu-Silicium build tree, not the reference repository")
        for path in paths.values():
            if not path.is_file():
                raise Refused(f"missing input: {path}")
        # Compute every result before the first write.
        writes = {}
        for name in DRIVER_FILES:
            writes[root / DRIVER / name] = driver_policy(name, upstream(root, args.upstream_commit, f"{DRIVER}/{name}"),
                                                         args.uhs)
        writes[root / BRIDGE] = upstream(root, args.upstream_commit, BRIDGE)
        for source in sorted(board_source.iterdir()):
            if source.is_file():
                writes[root / BOARD / source.name] = source.read_text()
        policy = root / BOARD / "B2lSdPolicy.h"
        writes[policy] = once(writes[policy], "#define B2L_SD_PROBE_ONLY  0",
                              f"#define B2L_SD_PROBE_ONLY  {int(args.probe_only)}", "probe policy")
        writes[policy] = once(writes[policy], "#define B2L_SD_ENABLE_UHS  0",
                              f"#define B2L_SD_ENABLE_UHS  {int(args.uhs)}", "UHS policy")
        inf = "  SamsungPkg/Drivers/MshcDxe/MshcDxe.inf\n"
        anchor = "  SamsungPkg/Drivers/UfsDxe/UfsDxe.inf\n"
        writes[paths["samsung"]] = once(paths["samsung"].read_text(), anchor, anchor + inf, "SamsungPkg components")
        anchor = "  PlatformUfsLib|S5E9820Pkg/Library/PlatformUfsLib/PlatformUfsLib.inf\n"
        writes[paths["soc"]] = once(paths["soc"].read_text(), anchor, anchor +
                                    f"  PlatformMshcLib|{BOARD.split('Samsung/', 1)[1]}/PlatformMshcLib.inf\n",
                                    "S5E9820 library classes")
        # After PmicDxe, SpeedyDxe and GpioDxe in dispatch order, next to UfsDxe.
        anchor = "  INF SamsungPkg/Drivers/UfsDxe/UfsDxe.inf\n"
        for key in ("dxe", "apriori"):
            writes[paths[key]] = once(paths[key].read_text(), anchor, anchor + "  INF" + inf[1:], f"{key} list")
        # The controller, and the clock controller its divider lives in. The
        # pin controllers are mapped by GpioDxe and must not be listed here.
        anchor = '  {"UFS UniPro",         0x13D50000,'
        writes[paths["memory"]] = once(
            paths["memory"].read_text(), anchor,
            f'  // {MARK}\n'
            '  {"MSHC",               0x13D00000, 0x00002000, AddDev, MMAP_IO, UNCACHEABLE, MmIO,   NS_DEVICE},\n'
            '  {"CMU FSYS1",          0x13C00000, 0x00004000, AddDev, MMAP_IO, UNCACHEABLE, MmIO,   NS_DEVICE},\n'
            + anchor, "memory map")
    except Refused as error:
        parser.error(str(error))
    for path, text in writes.items():
        path.parent.mkdir(parents=True, exist_ok=True)
        if not path.is_file() or path.read_text() != text:
            path.write_text(text)
    print(f"SD firmware support installed from Mu-Silicium {args.upstream_commit[:12]}"
          f"{' (probe only)' if args.probe_only else ''}{' (UHS-I)' if args.uhs else ' (high speed)'}: {root}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
