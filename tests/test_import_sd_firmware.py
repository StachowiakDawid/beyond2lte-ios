#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause
"""scripts/import-sd-firmware.py against a synthetic firmware tree.

The tree and the "upstream" driver commit are made up here: only the anchors
the script relies on are present. No firmware source is included.
"""
from pathlib import Path
import subprocess
import sys
import tempfile

REPO = Path(__file__).resolve().parents[1]
SCRIPT = REPO / "scripts/import-sd-firmware.py"
DRIVER = "Silicon/Samsung/SamsungPkg/Drivers/MshcDxe"
FILES = {
    f"{DRIVER}/MshcDxe.c": ('#include "MshcDxe.h"\n'
                           "UINT32 Tune(void){\n  if (Passed == 0) {\n    return 0;\n  }\n}\n"
                           "EFI_STATUS Configure(void){\n  Status = MshcSetTiming (&Instance->Controller, "
                           "Host->ClkSelTimingSdr104, MSHC_CLK_200M);\n}\n"
                           "EFI_STATUS Detect(void){\n  return MshcConfigureCard (Instance);\n}\n"
                           "void Entry(void){\n    Instance->Signature              = MSHC_INSTANCE_SIGNATURE;\n}\n"),
    f"{DRIVER}/MshcHost.c": ("VOID\nMshcInitDma (IN OUT MSHC_CONTROLLER *Ctrl)\n{\n"
                            "  UINT32     Security = MmioRead32 (Host->BaseAddress + MSHCI_MPSECURITY);\n\n"
                            "  Ctrl->DmaUsable = FALSE;\n\n  Probe ();\n}\n"
                            "VOID\nMshcDeinitDma (VOID)\n{\n  Ctrl->DmaUsable = FALSE;\n}\n"),
    "Silicon/Samsung/SamsungPkg/Include/Library/MshcHostBridge.h": "bridge\n",
}
for name in ("MshcDxe.h", "MshcDxe.inf", "MshcDxe_CMD.h", "MshcHost.h", "MshcMmc.c", "Source.txt"):
    FILES[f"{DRIVER}/{name}"] = name + "\n"
TREE = {
    "Silicon/Samsung/SamsungPkg/SamsungPkg.dsc.inc": "[Components]\n  SamsungPkg/Drivers/UfsDxe/UfsDxe.inf\n",
    "Silicon/Samsung/S5E9820Pkg/S5E9820Pkg.dsc.inc":
        "[LibraryClasses]\n  PlatformUfsLib|S5E9820Pkg/Library/PlatformUfsLib/PlatformUfsLib.inf\n",
    "Platforms/Samsung/beyond2ltePkg/Include/DXE.inc":
        "  INF SamsungPkg/Drivers/PmicDxe/PmicDxe.inf\n  INF SamsungPkg/Drivers/UfsDxe/UfsDxe.inf\n",
    "Platforms/Samsung/beyond2ltePkg/Include/APRIORI.inc":
        "  INF SamsungPkg/Drivers/PmicDxe/PmicDxe.inf\n  INF SamsungPkg/Drivers/UfsDxe/UfsDxe.inf\n",
    "Platforms/Samsung/beyond2ltePkg/Library/MemoryMapLib/MemoryMapLib.c":
        '  {"UFS UniPro",         0x13D50000, 0x00008000, AddDev, MMAP_IO, UNCACHEABLE, MmIO,   NS_DEVICE},\n',
}


def git(root, *args):
    return subprocess.run(["git", "-C", str(root), "-c", "user.name=t", "-c", "user.email=t@example.invalid", *args],
                          check=True, capture_output=True, text=True).stdout.strip()


def run(root, commit, *extra):
    return subprocess.run([sys.executable, str(SCRIPT), "--mu", str(root), "--upstream-commit", commit, *extra],
                          capture_output=True, text=True)


def snapshot(root):
    return {p.relative_to(root).as_posix(): p.read_text() for p in sorted(root.rglob("*"))
            if p.is_file() and ".git" not in p.parts}


def main():
    with tempfile.TemporaryDirectory(prefix="b2l-sd-import-") as td:
        root = Path(td) / "Mu"
        (root / "Mu_Basecore").mkdir(parents=True)
        git(root, "init", "-q")
        for name, text in TREE.items():
            (root / name).parent.mkdir(parents=True, exist_ok=True)
            (root / name).write_text(text)
        git(root, "add", "-A"); git(root, "commit", "-q", "-m", "pinned")
        pinned = git(root, "rev-parse", "HEAD")
        for name, text in FILES.items():
            (root / name).parent.mkdir(parents=True, exist_ok=True)
            (root / name).write_text(text)
        git(root, "add", "-A"); git(root, "commit", "-q", "-m", "upstream driver")
        upstream = git(root, "rev-parse", "HEAD")
        git(root, "checkout", "-q", pinned)
        assert not (root / DRIVER).exists()
        before = snapshot(root)
        # The driver must come from the named commit; nothing is written otherwise.
        bad = run(root, pinned)
        assert bad.returncode != 0 and "not available" in bad.stderr and snapshot(root) == before
        ok = run(root, upstream)
        assert ok.returncode == 0, ok.stderr
        after = snapshot(root)
        dxe = after[f"{DRIVER}/MshcDxe.c"]
        assert dxe.count("Instance->SkipUhs                = TRUE;") == 1 and "SkipUhs                = FALSE" not in dxe
        # The board library hears about every tuning run and the final mode.
        assert dxe.index("VOID B2lSdNoteCard (") < dxe.index("UINT32 Tune(void)")
        assert dxe.index("B2lSdNoteTuning (&Instance->Controller.Host, Passed);") < dxe.index("  if (Passed == 0) {")
        assert ("  Status = MshcConfigureCard (Instance);\n  B2lSdNoteCard (&Instance->Controller.Host, Status, "
                "Instance->CardInfo.SupportsUhs, Instance->CardInfo.BusAt1V8);\n  return Status;\n") in dxe
        # High speed build: the SDR104 request is upstream's (never reached).
        assert "Host->ClkSelTimingSdr104, MSHC_CLK_200M);" in dxe
        host = after[f"{DRIVER}/MshcHost.c"]
        assert "MmioRead32 (Host->BaseAddress + MSHCI_MPSECURITY)" not in host
        # Only the allocation routine returns early, before it probes anything.
        init, deinit = host.split("MshcDeinitDma")
        assert init.index("if (!Ctrl->DmaUsable) {\n    return;") < init.index("Probe ()") and "return;" not in deinit
        for key in ("DXE.inc", "APRIORI.inc"):
            lines = after[f"Platforms/Samsung/beyond2ltePkg/Include/{key}"].splitlines()
            assert lines.index("  INF SamsungPkg/Drivers/MshcDxe/MshcDxe.inf") == lines.index("  INF SamsungPkg/Drivers/UfsDxe/UfsDxe.inf") + 1
            assert lines.index("  INF SamsungPkg/Drivers/PmicDxe/PmicDxe.inf") < lines.index("  INF SamsungPkg/Drivers/MshcDxe/MshcDxe.inf")
        assert "  SamsungPkg/Drivers/MshcDxe/MshcDxe.inf\n" in after["Silicon/Samsung/SamsungPkg/SamsungPkg.dsc.inc"]
        assert "  PlatformMshcLib|S5E9820Pkg/Library/PlatformMshcLib/PlatformMshcLib.inf\n" in after["Silicon/Samsung/S5E9820Pkg/S5E9820Pkg.dsc.inc"]
        memory = after["Platforms/Samsung/beyond2ltePkg/Library/MemoryMapLib/MemoryMapLib.c"]
        assert memory.count('{"MSHC",               0x13D00000, 0x00002000,') == 1
        assert memory.count('{"CMU FSYS1",          0x13C00000, 0x00004000,') == 1 and "0x13C40000" not in memory
        board = "Silicon/Samsung/S5E9820Pkg/Library/PlatformMshcLib"
        for source in (REPO / "uefi/S5E9820PlatformMshcLib").iterdir():
            if source.name != "B2lSdPolicy.h":
                assert after[f"{board}/{source.name}"] == source.read_text()
        assert "#define B2L_SD_PROBE_ONLY  0" in after[f"{board}/B2lSdPolicy.h"]
        assert "#define B2L_SD_ENABLE_UHS  0" in after[f"{board}/B2lSdPolicy.h"]
        # Idempotent, and the probe switch goes both ways.
        assert run(root, upstream).returncode == 0 and snapshot(root) == after
        assert run(root, upstream, "--probe-only").returncode == 0
        probe = snapshot(root)
        assert "#define B2L_SD_PROBE_ONLY  1" in probe[f"{board}/B2lSdPolicy.h"]
        assert {k: v for k, v in probe.items() if not k.endswith("B2lSdPolicy.h")} == \
               {k: v for k, v in after.items() if not k.endswith("B2lSdPolicy.h")}
        assert run(root, upstream).returncode == 0 and snapshot(root) == after
        # UHS-I build: the voltage switch is allowed, SDR104 asks for 208 MHz,
        # the board offers 1.8 V; nothing else differs, and it switches back.
        assert run(root, upstream, "--uhs").returncode == 0
        uhs = snapshot(root)
        udxe = uhs[f"{DRIVER}/MshcDxe.c"]
        assert "Instance->SkipUhs                = FALSE;" in udxe and "SkipUhs                = TRUE" not in udxe
        assert "Host->ClkSelTimingSdr104, 208000000);" in udxe and "MSHC_CLK_200M" not in udxe
        assert udxe.count("B2lSdNoteCard (&Instance") == 1 and udxe.count("B2lSdNoteTuning (&Instance") == 1
        assert "#define B2L_SD_ENABLE_UHS  1" in uhs[f"{board}/B2lSdPolicy.h"]
        assert {k for k in uhs if uhs[k] != after[k]} == {f"{DRIVER}/MshcDxe.c", f"{board}/B2lSdPolicy.h"}
        assert run(root, upstream, "--uhs").returncode == 0 and snapshot(root) == uhs
        assert run(root, upstream).returncode == 0 and snapshot(root) == after
        # A changed anchor is refused before anything is written.
        target = root / "Platforms/Samsung/beyond2ltePkg/Include/APRIORI.inc"
        git(root, "checkout", "-q", "--", "."); git(root, "clean", "-qfd")
        (root / "Mu_Basecore").mkdir(exist_ok=True)
        target.write_text("  INF SamsungPkg/Drivers/PmicDxe/PmicDxe.inf\n")
        before = snapshot(root)
        refused = run(root, upstream)
        assert refused.returncode != 0 and "apriori list" in refused.stderr and snapshot(root) == before
        assert run(Path(td), upstream).returncode != 0
    print("SD firmware import: pinned source, anchors, wiring, idempotence and refusals passed")


if __name__ == "__main__":
    main()
