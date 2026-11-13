# Build 0153: writable boot-argument copy, GPU against CPU

Status: booted many times; the first GPU-against-CPU comparison is below.
Contains everything in [build 0152](build-0152.md).

Patch 0066: `PE_boot_args()` returns a writable copy once a plan has published
one. The first `bootarg` copies the loader's line into kernel data and appends
to that. `bootarg b2l_gpu_ui=0` keeps the GPU library out of backboardd, which
makes the CPU-only reference run.

## GPU against CPU (`tests/plans/tour.txt`)

| Shot | Result |
| --- | --- |
| lock, home, settings, scrolled | Pixel-identical |
| search | **The keyboard's blue search key is grey on the GPU path**, its icon faint. A tinted draw is not translated. |
| settled | **A full-width black band, rows 2464–2479**: 16 rows, tile aligned, on the GPU path only. The next frame is correct. |

Other results:

- The unlock swipe from `y=2895` opened the notification history on the GPU
  path but unlocked on the CPU path. From `y=2903` all four GPU attempts
  unlocked.
- On both paths the lock screen shows the date but not the large clock digits.

`scripts/b2l-compare.py` reports the band automatically.
