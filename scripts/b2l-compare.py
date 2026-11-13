#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause
"""Compare the screenshots of two test-plan runs, typically GPU and CPU-only.

    b2l-compare.py RUN_A RUN_B --output DIR [--threshold 24]

RUN_A and RUN_B are `b2l-device.py results` directories. For every shot name
present in both, writes A | B | difference side by side and reports the number
of differing pixels, their bounding box, and these known artifact signatures:

  band    a full-width run of black rows, 16-row aligned, in only one image
          (one Mali tile row left unwritten)
  blank   an image that is a single color where the other is not

Differences from timing (a blinking cursor, a status that loaded later) are
expected; the report says where to look, the images say what it is.
"""
import argparse, json, sys
from pathlib import Path
from PIL import Image, ImageChops


def dark_bands(img, other):
    """Full-width rows (sampled every 32 px) that are black here but not there."""
    w, h = img.size
    px, ox = img.load(), other.load()
    rows = [y for y in range(h)
            if all(max(px[x, y]) < 16 for x in range(0, w, 32))
            and not all(max(ox[x, y]) < 16 for x in range(0, w, 32))]
    bands, start = [], None
    for i, y in enumerate(rows):
        if start is None:
            start = y
        if i + 1 == len(rows) or rows[i + 1] != y + 1:
            if y - start + 1 >= 4:
                bands.append({"rows": [start, y], "height": y - start + 1,
                              "tile_aligned": start % 16 == 0 and (y + 1) % 16 == 0})
            start = None
    return bands


def single_color(img):
    return img.getcolors(1) is not None


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument("a", type=Path)
    p.add_argument("b", type=Path)
    p.add_argument("--output", type=Path, required=True)
    p.add_argument("--threshold", type=int, default=24, help="per-channel difference that counts")
    a = p.parse_args()
    ra = json.loads((a.a / "results.json").read_text())
    rb = json.loads((a.b / "results.json").read_text())
    shots_a = {s["file"].split("-", 1)[1]: s["file"] for s in ra["shots"]}
    shots_b = {s["file"].split("-", 1)[1]: s["file"] for s in rb["shots"]}
    a.output.mkdir(parents=True, exist_ok=True)
    report = []
    for name in [n for n in shots_a if n in shots_b]:
        ia = Image.open(a.a / shots_a[name]).convert("RGB")
        ib = Image.open(a.b / shots_b[name]).convert("RGB")
        if ia.size != ib.size:
            report.append({"shot": name, "error": f"sizes differ {ia.size} {ib.size}"})
            continue
        diff = ImageChops.difference(ia, ib)
        mask = diff.convert("L").point(lambda v: 255 if v > a.threshold else 0)
        count = mask.histogram()[255]
        entry = {"shot": name, "differing_pixels": count, "bbox": mask.getbbox(),
                 "bands_a": dark_bands(ia, ib), "bands_b": dark_bands(ib, ia),
                 "blank_a": single_color(ia) and not single_color(ib),
                 "blank_b": single_color(ib) and not single_color(ia)}
        w, h = ia.size
        sheet = Image.new("RGB", (w * 3 + 40, h), "white")
        sheet.paste(ia, (0, 0)); sheet.paste(ib, (w + 20, 0))
        heat = Image.merge("RGB", (mask, Image.new("L", ia.size, 0), Image.new("L", ia.size, 0)))
        sheet.paste(Image.blend(ia.convert("RGB"), heat, 0.6), (2 * w + 40, 0))
        out = a.output / f"{name}.png"
        sheet.resize((sheet.width // 3, sheet.height // 3)).save(out)
        entry["sheet"] = out.name
        report.append(entry)
    (a.output / "report.json").write_text(json.dumps(
        {"a": str(a.a), "b": str(a.b), "threshold": a.threshold, "shots": report}, indent=2) + "\n")
    for e in report:
        flags = [k for k in ("blank_a", "blank_b") if e.get(k)]
        flags += [f"band A rows {b['rows']}" for b in e.get("bands_a", [])]
        flags += [f"band B rows {b['rows']}" for b in e.get("bands_b", [])]
        print(f"{e['shot']:>12}: {e.get('differing_pixels', '-'):>8} px  bbox {e.get('bbox')}  {'; '.join(flags)}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
