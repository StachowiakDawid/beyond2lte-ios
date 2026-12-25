# Unattended testing

Since builds [0149](build-0149.md)–[0153](build-0153.md), a BOOT image can be
flashed, booted, driven by injected touches and keys, photographed and
examined with nobody at the phone. Everything goes through TWRP's ADB.

## Pieces

| Piece | Where | What it does |
| --- | --- | --- |
| Run control | 16 bytes in the BOOT trailer | Watchdog timeout and run limit; rewritten in place |
| Hardware watchdog | Loader arms it, XNU feeds it | Panics and hangs reset into TWRP within 60 s |
| Capture region | 1 GiB of raw USERDATA, 1 GiB past the HFS volume | Test plan in; results and frames out |
| Test plan runner | `B2LTestPlan.cpp` | Runs the plan, injects input, saves frames |
| Device tool | `scripts/b2l-device.py` | Flash, plan, boot, wait, results, logs |
| Comparison | `scripts/b2l-compare.py` | Pixel diffs between two runs, with artifact signatures |

## Running a plan

```sh
python3 scripts/b2l-device.py test tests/plans/tour.txt \
  --image out/0153/boot.img --run 900 --output out/logs/my-run
```

The phone is named by its adb serial: `B2L_SERIAL` in the environment or
`--serial` before the command. This flashes the image if it differs, then loads the plan with a fresh sequence
number. It sets a 900 s safety run limit and boots. Back in TWRP it fetches
`results.json`, the screenshots as PNG and the kernel log. A plan runs at most
once: if it crashes the phone, the next boot does not repeat it.

## Plan language

Plans are text, one step per line, `#` for comments. Coordinates are pixels
of the 1440x2904 presented display; times are in milliseconds. The format is
documented and parsed in `common/test/b2l_plan.h`; the host runs the same
parser before writing a plan to the phone.

| Step | Meaning |
| --- | --- |
| `frames N TIMEOUT` | Wait until N frames were presented since boot |
| `settle QUIET TIMEOUT` | Wait until no frame was presented for QUIET |
| `sleep MS` | Wait |
| `tap X Y`, `hold X Y MS` | Touch |
| `swipe X1 Y1 X2 Y2 MS` | Drag in 16 ms steps |
| `key power\|volup\|voldown\|home [MS]` | Button press |
| `shot NAME` | Save the frame being scanned out (lower case, at most 15 characters) |
| `trace NAME` | Log every failing syscall of processes named NAME, from boot |
| `bootarg KEY=NUMBER` | Append a boot argument read after the plan loads (e.g. `b2l_gpu_ui=0`) |
| `restart` | Restart into TWRP; every plan must end with it |

### Things learned writing plans

- **The display goes to sleep.** Touches on a dark screen are ignored, so press
  `key home` before the first touch.
- **iOS presents only when something changes.** A still lock screen produces no
  frames, so `frames 8 …` followed by a `sleep` is a better "booted" signal
  than a large frame count.
- **The unlock swipe must start at the very bottom edge** (`y=2903`). At
  `y=2895` the CPU path still unlocked, but the GPU path opened the
  notification history instead.
- **`settle` times out while a text cursor blinks.** The step records the
  timeout and the plan continues.

## Driving a running iOS by hand

No plan, no recovery: over the kernel's ADB shell, with a picture after each
step.

```sh
python3 scripts/b2l-ui.py shot out/now.png          # the screen at a third of its size
python3 scripts/b2l-ui.py do "key home" "sleep 800" "swipe 720 2903 720 1300 180" "sleep 1500" -o out/now.png
```

Coordinates are display pixels: those of the picture times three (or DIV). On
the phone, `screen [DIV]` captures the frame shown and keeps it as RGB565,
averaged over DIV x DIV pixels (`common/test/b2l_shot.h`); `pixels OFFSET`
returns up to 16 KiB of it, raw. One picture is kept until the next `screen`.
Tests: `tests/test_shot.py`, `tests/test_b2l_ui.py`.

Practice: a black picture means that the screen is asleep (after about 10 s;
begin with `key home`). `tap` and `hold` are sometimes ignored; `swipe X Y X+2
Y+1 120` works as a tap and `swipe X Y X+6 Y 2000` as a long press.

### Where a stuck process is

`adb -s b2l-beyond2lte exec-out "stacks iconservicesagent"` writes the threads of the
first process of that name into the kernel log (`B2L TASK`): state, user frames, and
kernel frames (marked K) for a waiting thread that still has a kernel stack; most idle
threads have none. The addresses of the shared cache are given
with its start, so they can be looked up in the cache of the iOS image. Do it twice, a
few seconds apart: a thread that has not moved is the one that hangs. Written for boot
85, in which iconservicesagent never drew an icon and no log said why
(`b2l_task_dump.h`).

### What holds graphics memory

`adb -s b2l-beyond2lte exec-out surfaces` lists the IOSurface memory by the process that
made it, with the number of surfaces, and the total (`b2l_surface_list()`,
`tests/test_surface_list.py`). Run it before and after opening an app: what stays after
the app has gone is a leak. Boot 99: 168 to 176 MiB over four openings of Settings. The
GPU's own buffers are not in it; the `B2L GLES: client` lines of the kernel log have
those, and `refused` in one names the limit a process met.

### Between iOS and TWRP without touching the phone

- iOS to TWRP: `adb -s b2l-beyond2lte reboot recovery`, about 25 s.
- TWRP to iOS: `adb -s <serial> reboot`, about two minutes until ADB is
  steady. This needs iOS as the default entry of the start menu: `default
  zz-ios.conf` in `loader/loader.conf` on postmarketOS's EFI partition
  (`/boot/loader/loader.conf` when postmarketOS runs). It was set from
  2026-12-24 to 2026-12-25. postmarketOS is the default again, so a restart from
  TWRP now starts postmarketOS unless iOS is chosen in the menu (3 s).

## GPU against CPU

`tests/plans/tour-cpu.txt` is `tour.txt` with `bootarg b2l_gpu_ui=0` first.
That keeps the GPU library out of backboardd, so the second run is the native
CPU reference:

```sh
python3 scripts/b2l-device.py test tests/plans/tour.txt --run 900 --output out/logs/gpu
python3 scripts/b2l-device.py test tests/plans/tour-cpu.txt --run 900 --output out/logs/cpu
python3 scripts/b2l-compare.py out/logs/gpu out/logs/cpu --output out/logs/compare
```

## iOS logs

`B2L_SERIAL=<adb serial> python3 scripts/pull-b2l-unified-logs.py --output DIR
--include-crash-reports` exports the unified log and crash reports. Mandiant
macos-UnifiedLogs (`unifiedlog_iterator -m log-archive`) decodes them once the
`uuidtext` children are copied, not linked, to the archive root. Keep only the
newest `Persist` and `Special` files outside the archive tree: the decoder
walks folders recursively, and the full set is about 48 GB of JSON.

## Limits

- The kernel picks the region by reading the HFS header on every boot. If the
  volume grows, the region moves or disappears; it never overlaps the volume.
- Injected touches use the real HID path but bypass the digitizer, so touch
  hardware is not tested.
- A build that hangs before the loader arms the watchdog still needs the
  buttons.
