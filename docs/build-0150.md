# Build 0150: test plans, injected input, screenshots

Status: booted several times; the runner, touch injection and screenshots work.
Contains everything in [build 0149](build-0149.md). How to use it:
[unattended testing](unattended-testing.md).

## Capture region

A 1 GiB raw region in USERDATA, starting 1 GiB after the end of the HFS volume
(`b2l_capture_offset` in `common/test/b2l_plan.h`). On this phone the volume is
32 GiB of a 119 GB partition, so the region is at byte 35,433,480,192.

- The kernel reads the HFS volume header on every boot and refuses the region
  if it would not fit after it.
- Reads and writes go through their own bounded view in `b2l_ufs_disk.c`, in
  1 MiB pieces, so HFS I/O on the same disk is not held off for a whole frame.

| Offset | Size | Contents |
| --- | --- | --- |
| 0 | 64 KiB | Plan text, written by the host |
| 64 KiB | 64 KiB | Results: header, 60 shot records, 256 step records |
| 1 MiB | rest | Frames: BGRA, 1440x2904, 1 MiB aligned |

## Runner

`B2LTestPlan.cpp` starts after disk initialization:

1. Reads and parses the plan, and records its sequence number before the first
   step.
2. Waits for iOS's first frame.
3. Runs the steps, saving and syncing the results after each one.

- **Touches** go through the same HID touch service as the digitizer, already
  scaled to the presented display.
- **Keys** go through the button service.
- **Screenshots** copy whatever DMA channel 0 is scanning: the flipped surface
  when there is one, otherwise the panel memory. The flip bookkeeping in
  `B2LFramebuffer.cpp` now takes `fLock`, so a capture never reads a surface
  that is being released.

Restart requests now carry a reason (`volume keys held`, `run limit reached`,
`test plan finished`).

## Device result

The first plan started too early: `frames 1` was satisfied by the Apple logo.
Later plans unlocked the phone, opened the App Library and Spotlight, and
pressed Home, all unattended.

These runs found:

- **Black wallpaper:** PosterBoard cannot create its store. See
  [0152](build-0152.md).
- **Keyboard:** InputUI starts and the keyboard draws, but in some runs it is
  gone within seconds or never appears.
- **Clock:** the date shows Wed Dec 31; there is no real-time clock source.
- **Startup crash:** backboardd crashes once at startup with SIGILL in
  BlockMonitoring, inside `CA::WindowServer::AppleDisplay`, and launchd
  restarts it.
- **Log storm:** audiomxd writes about 1.08 million log messages per boot.
