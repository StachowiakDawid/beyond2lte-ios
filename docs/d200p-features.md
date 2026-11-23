# Features taken over from the d200p fork

Status: written and host-tested on 2026-11-22. The kernel that now boots on
the phone contains all of it, with the switches at their defaults. **None of
the checks under "What to look for on the phone" has been carried out**, and
no result for a switch is recorded.

[d200p/beyond2lte-ios](https://github.com/d200p/beyond2lte-ios) is a fork of
this repository at `b11e2ef` that targets the Galaxy S10 (`beyond1lte`). It has
no licence file, so nothing was copied from it: each item below was written
again for this tree from the behaviour its history describes.

## Switches

Everything that writes to hardware, changes what the GPU or the storage path
does, or changes an answer given to iOS is off until its argument is set.
"Plan" means a test plan's `bootarg` step can set it; "loader" means it is read
before the disk is up and has to be on the loader's command line
(`uefi/XnuLoader/XnuLoader.c`). On a boot with an SD card, both kinds can come
from the card's `b2largs` partition ([sd-card.md](sd-card.md)).

| Argument | Default | Set from | Effect |
| --- | --- | --- | --- |
| `b2l_touch_edge_um=N` | 4000 (on) | plan | A touch beginning within N µm of a glass edge carries `FromEdgeTip`; 0 marks nothing |
| `b2l_fb_blank=1` | off | plan | IOMobileFramebuffer selector 12 (0 off, 1 on) blanks the panel to black and restores it |
| `b2l_gpu_idle_ms=N` | 50 | plan | Time without a job before the Mali cores go off (10–5000) |
| `b2l_gpu_as_flush=1` | off | plan | Whole-space GPU TLB flush after every power-up |
| `b2l_gpu_pt_sh=N` | 0 (3 for the GLES client) | plan | Shareability bits (0–3) of runtime GPU page entries |
| `b2l_gpu_coherency=N` | reset value (31 for the GLES client) | loader or card | `COHERENCY_ENABLE` after every GPU reset: 31 none, 0 ACE-Lite, 1 ACE, other values keep the reset value. Also used by the boot self-test |
| `b2l_charge_keepalive=1` | off | plan | Restart the MAX77705 charger watchdog every poll; re-enable the charger after a watchdog stop |
| `b2l_hfs_class_ack=1` | off | plan | Acknowledge protection classes 1–7 on the unencrypted volume (reads still report None) |
| `b2l_ufs_read_batch=1` | off | loader | Whole-block reads as up to 64 KiB commands, after an on-device comparison |
| `b2l_rtc_wait=N` | 30 | loader | Limit, in seconds, of the wait for an RTC this board does not have |

On by default, without a switch: the keyboard key image cache directories are
created for `mobile` when absent, and IOSurface selector 54 (CoreVideo bridged
keys) is accepted.

## What to look for on the phone

Each line names the log text that shows the feature ran.

1. **Any ordinary run first.** `B2L RTC: waited … ms` shows what the RTC wait
   costs (expected: about 30000). `B2L FB POWER: pid=… request=…` shows the
   values iOS sends on selector 12 when the power key is pressed; they must be
   0 and 1 before `b2l_fb_blank` is worth trying. `B2L SURF BRIDGED KEYS`
   records the real shape of selector 54. `B2L KEYBOARD: key image cache
   directories keyboards=0 images=0` on the first boot, `17` (present) later.
2. **Home gesture:** `tests/plans/home-gesture.txt`, then the same plan with
   `bootarg b2l_touch_edge_um=0` as its first step. Shot `home` should show the
   home screen only in the first run; the log says `edge` after marked touches.
3. **Display off:** `tests/plans/display-off.txt`. Shot `off` must be black,
   `on-again` and `on-by-home` must show the lock screen again.
4. **GPU:** `tour.txt` against `tour-cpu.txt` with `b2l-compare.py`, once per
   setting: `b2l_gpu_as_flush=1`; `b2l_gpu_pt_sh=3`, then `2`;
   `b2l_gpu_idle_ms=500`. `B2L GPU: runtime options …` confirms the values,
   `B2L GPU: N power-ups took … ms` compares idle times.
5. **Charging:** a long plan on the charger with `bootarg
   b2l_charge_keepalive=1`. `B2L BATTERY KEEPALIVE` lines show the kicks; the
   battery lines should keep `charging=1` where they dropped to 0 before.
6. **Protection classes:** a run with `bootarg b2l_hfs_class_ack=1`; compare
   ENOTSUP retries of `dasd`, `coreduetd` and `searchd` in the unified log, and
   whether Biome segment files are still created empty.
7. **Loader arguments, one at a time:** `b2l_rtc_wait=0` (the UFS start should
   move about 30 s earlier; check that touch, battery and GPU self-test still
   come up), then `b2l_ufs_read_batch=1` (`B2L UFS: batched reads on, 64 KiB`;
   if the comparison fails the line says `off` and reads stay as they were).

## Not taken over

(The first item, the OpenGL ES compositor, has since been written,
host-side only and off by default: see
[GPU compositor](gpu-compositor.md).)

The Mesa/Panfrost OpenGL ES compositor, real panel sleep over DSIM, the scaled
render size, the Wi-Fi PCIe probes, the app samplers, the keyboard dictation
library, the S10 board support and the GitHub workflows were left out: none can
be checked without the phone, and several depend on addresses inside one iOS
build's QuartzCore. The fork also lowers the memory (MIF) clock while the
display is off; that was not taken over on purpose.
