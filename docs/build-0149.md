# Build 0149: hardware watchdog, run limit, return to recovery

Status: booted twice; both device tests passed. Contains everything in
[build 0148](build-0148.md), which was itself never booted.

Every test so far ended with someone holding the volume keys to reach TWRP.
This build brings the phone back to recovery by itself, so a BOOT image can be
flashed, run and examined over TWRP's ADB with nobody at the phone.

## BOOT run control

The 32 reserved bytes after the BOOT trailer seed now hold two halves. Bytes
0..15 keep the WiFi address metadata, as before. Bytes 16..31 hold a run-control
block (`uefi/XnuLoader/BootMetadata.h`):

| Bytes | Value |
| --- | --- |
| 16..19 | `B2LR` |
| 20..21 | Watchdog seconds: 0 off, or 20..80 |
| 22..23 | Flags. Bit 0 is the watchdog test: stop feeding at the run limit |
| 24..27 | Run limit in seconds of uptime; 0 for none |
| 28..31 | Zero |

`package-boot.py --wdt-seconds 60` (the default) and `--run-seconds` set it.
`scripts/b2l-device.py run-control` rewrites only these 16 bytes on the phone
and reads them back, so changing the run limit needs no rebuild. A malformed
block loses only the watchdog and run limit, not the boot.

## Watchdog

The cluster-0 watchdog at `0x10050000`, with registers and the PMU enable
(`CLUSTER0_NONCPU_INT_EN` bit 2) from Samsung's `s3c2410_wdt.c` for
`exynos9-v1-wdt` (`common/power/b2l_wdt.h`).

- **Loader:** runs the counter for 200 ms with its reset off and measures the
  tick. A counter that stays still arms nothing. Otherwise it writes the
  recovery reason, `INFORM3 = 0x12345674`, and arms the watchdog just before
  ExitBootServices.
- **XNU:** feeds it every 5 s from a kernel thread. Panics, hard hangs and a
  restart still stuck 120 s after a request all stop the feeding. Power-off
  stops the watchdog first.
- **Run limit:** an orderly restart into recovery.
- **At startup:** logs `RST_STAT` and `INFORM3`, which say how the previous run
  ended.

```
B2L WDT: count=47400 cal=158 armed=1 wtcnt=47400 run=240 flags=0x0 rst_stat=0x20000000 inform3=0x12345674
```

## Device result

| Run | Result |
| --- | --- |
| Run limit 240 s | 158 ticks in 200 ms, as expected for 26 MHz / 128 / 256. Fed for 240 s without a reset, then `run limit 240 s, restarting into recovery`; TWRP returned 298 s after `adb reboot`. |
| Watchdog test, limit 180 s | `test: no longer feeding` at 180 s. The log ends at `B2L TICK sec=237`, with no orderly restart. S-Boot honoured `INFORM3` after the watchdog reset and started TWRP, not Upload mode. |

A panic now ends in TWRP after up to 60 s instead of a halted panic screen.

## Build environment

The repository moved from `~/Downloads` to the T7 volume. Absolute paths in the
object tree were rewritten. `out/build-env-0102/env.sh` finds itself through
`BASH_SOURCE` and sets wrong roots under zsh, so `KDKROOT` and `B2L_DEPSROOT`
are passed explicitly.
