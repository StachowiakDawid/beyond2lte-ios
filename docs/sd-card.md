# microSD card: firmware bring-up, kernel transport, root on the card

Status: iOS boots on the phone with its root on the card, the card running
SDR104 with programmed I/O. Not every part of this document has run there:
[Verified on the phone, and not](#verified-on-the-phone-and-not) says which
has. Where nothing is said, a statement about hardware behaviour is an
expectation from the host tests.

The goal is an iOS root on the microSD card, so that UFS `userdata` no longer
has to hold it.

## How it works

```text
S-Boot -> BootShim -> Mu UEFI
            MshcDxe + S5E9820 PlatformMshcLib: supplies, pins, clock, card
            identification, 4-bit, high speed. Nothing is undone at exit.
         -> XnuLoader: finds the card by MshcDxe's device path; if it has one
            GPT partition named b2lroot, writes /chosen b2l,sd-card and, when
            that partition holds HFS+/HFSX, boots with rd=b2l-sd
         -> XNU: b2l_sd_transport takes the running controller over (polled
            PIO), b2l_ufs_disk publishes /dev/b2lsd0[pN] and mounts b2lroot
```

XNU has no regulator, clock, pin or card-identification code. It inherits
what the firmware left, the same way the UFS transport does.

| Piece | Where | Notes |
| --- | --- | --- |
| Firmware driver | Mu-Silicium `SamsungPkg/Drivers/MshcDxe`, taken from upstream commit `cc64daf0e05b` by `scripts/import-sd-firmware.py` | not stored in this repository; the pinned Mu base predates it |
| Board library | `uefi/S5E9820PlatformMshcLib/` | new; installed as `S5E9820Pkg/Library/PlatformMshcLib` |
| Loader | `uefi/XnuLoader/SdCard.c`, `BootDevicePath.h` | read-only discovery, `/chosen` properties, `rd=` choice |
| Data path | `xnu-overlay/bsd/dev/b2l_sd_protocol.h` | pure C, runs on the host against a controller model |
| Kernel glue | `xnu-overlay/bsd/dev/b2l_sd_transport.c` | mapping, `/chosen`, lock, logging |
| Disk layer | `xnu-overlay/bsd/dev/b2l_ufs_disk.c` | one instance per transport |
| Root hook | `patches/0070-b2l-sd-root.patch` | `rd=b2l-sd`, `rd=b2lsd0pN` |

### Firmware side

Hardware facts (Linux device tree and clock driver for this SoC, measured on
the phone under Linux): controller at `0x13D00000`; card clock from `PLL_MMC`
(806 MHz) inside `CMU_FSYS1` through the divider at `0x13C01804`; pins gpf1-0..5
function 2; tray detect gpa1-5, low = tray in; S2MPS19 LDO15 = card supply,
LDO2 = bus supply, one control byte each on Speedy bus 0 (`0xE8` = 2.8 V, on).

The board library:

- requires `PLL_MMC` enabled, locked and selected, and only moves the divider.
  The ratio is rounded up: 40.3 MHz in high speed, 22.4 MHz in default speed
  (the rates Linux runs). It has no fallback clock source; an unlocked PLL is
  reported and the slot is left alone;
- writes the pin and supply registers directly, because this firmware tree's
  GPIO and regulator protocols cannot set a 4-bit pull value, a drive strength
  or an LDO voltage. Each supply write is read back;
- powers nothing when the tray is out;
- refuses 1.8 V signalling unless built with `B2L_ENABLE_SD_UHS=1` (see
  "UHS-I and DMA" below). Without it the importer's one-line change to
  MshcDxe keeps the driver from asking, so the card stays in high speed;
- leaves the controller's own clock gating off, so the clock is still running
  when the kernel takes over.

The importer makes MshcDxe use programmed I/O and skip its read of the
controller's security block (`+0x1000`), which this port has no evidence is
readable on the 9820.

The release firmware prints no debug output. The board library therefore
leaves a 64-byte record (layout version 2) in a UEFI configuration table
(stage reached, status, clock and pin registers, both supply bytes before and
after; the bus mode MshcDxe reached, the card clock, the final CLKSEL and
UHS_REG, the last tuning run's pass mask and the LDO2 byte after a 1.8 V
write). XnuLoader prints it and passes it on as `/chosen` `b2l,sd-firmware`;
the kernel logs it as `B2L SD: firmware stage=...` and `B2L SD: firmware
mode=...`.

| Stage | Meaning |
| --- | --- |
| 1 | protocols found, state read (the probe build stops here, status `EFI_UNSUPPORTED`) |
| 2 | `PLL_MMC` locked and selected |
| 3 | tray out, nothing powered |
| 4 | both supplies at 2.8 V and read back |
| 5 | pins set; MshcDxe may identify the card |

Stage 5 with no card handed over means identification failed inside MshcDxe
(or the tray holds only a SIM).

### Kernel side

- **Takeover checks.** Core version at least 2.40a, FIFO width 32 or 64 bits,
  no reset or DMA in progress, slot power and card clock on, 1 or 4 data lines,
  single data rate (3.3 V class or 1.8 V UHS-I, no DDR), card idle and in the
  transfer state with no error bit. Anything else: the card is ignored for
  this boot. The clock, bus width, timing and voltage registers are never
  written; the firmware's card read threshold is put back after a reset.
- **No relative card address.** The loader cannot learn the RCA from MshcDxe,
  so the data path uses only commands that do not need it: CMD17/18/24/25,
  the controller's automatic CMD12, and CMD16 (`SET_BLOCKLEN 512`, harmless on
  a block-addressed card) as the status query.
- **Block addressing only.** A card must be larger than 4 GiB (so it cannot be
  byte addressed) and at most 2 TiB. The first and last block are read before
  the capacity is trusted, and the GPT (primary and backup, with CRCs) is
  validated like on UFS.
- **Writes.** A write returns only after the data phase, the card's busy
  period and a clean status read. No volatile cache is enabled on the card, so
  "flush" is that same status check.
- **Errors.** A failed transfer is retried up to three times, each time only
  after a controller reset, a stop command and a clean transfer-state status.
  If the card cannot be brought back, it is disabled until reboot (with the
  root on it, that ends in a panic and the watchdog).
- **Transfers** are at most 512 KiB (UFS: 64 KiB, unchanged); the disk
  layer advertises each disk's own ceiling. Aligned reads go to the card as
  one multi-block command; UFS still reads one block per call, unchanged.
- **Data movement**: the internal DMA (IDMAC) through a bounce buffer, PIO as
  fallback; see below.

### Disk layer and root selection

| `rd=` | UFS (`/dev/b2lufs0*`, unit 0) | Card (`/dev/b2lsd0*`, unit 1, minor 512 + N) |
| --- | --- | --- |
| `b2l-userdata` | `userdata` writable if valid HFS | all read-only |
| `b2l-system`, `b2lufs0pN`, none | `SYSTEM` / `super` policy as before | all read-only |
| `b2l-sd`, `b2lsd0pN` | **all read-only** | unique `b2lroot` writable if valid HFS |

There is no fallback in either direction. The loader picks `rd=b2l-sd` only
when the card's `b2lroot` starts with an HFS+/HFSX volume header, otherwise
`rd=b2l-userdata` as before. To boot the UFS root on a phone that has both,
take the card out.

With the root on the card:

- the persistent console log goes to the card's own `b2llog` partition when
  there is a usable one (next section), also when the boot image came from
  the card and there is no UFS transport at all;
- the native cache stays on UFS `SYSTEM`, and so does the log tail when the
  card has no usable `b2llog`, if that partition is the port's provisioned
  HFS volume (both HFS headers must match the partition size minus the 16 MiB
  tail). They need the UFS transport, which needs the boot payload to come
  from UFS `BOOT`;
- the test-plan capture region is UFS `userdata` only and stays off, so
  `b2l-device.py test` plans do not run from an SD root yet. Boot arguments
  a plan would have set come from the card's `b2largs` partition instead
  (next section).

### Boot arguments on the card (`b2largs`)

The loader's command line is compiled into the firmware image, and a boot
from the card runs no test plan, so there was no way to give such a boot one
more argument without a firmware rebuild. The card can carry extra arguments
in a third small partition:

| | |
| --- | --- |
| Name | `b2largs`, any letter case, exactly one on the card |
| Size | 4 KiB or more; **1 MiB** recommended (the writer refuses more than 64 MiB) |
| Type GUID | not examined; Linux "reserved" `8DA63339-0007-60C0-C436-083AC8230908` as for `b2llog` |
| Contents | the first 1024 bytes: all zero (no arguments) or one block, below. Nothing else is read |

Create it once, from Linux on the phone, in the free space after `b2llog`
(replace the device as needed; the card must not be mounted):

```sh
sudo sfdisk --dump /dev/mmcblk0 > card-gpt-before.txt      # keep it
echo 'size=2048, type=8DA63339-0007-60C0-C436-083AC8230908, name="b2largs"' |
  sudo sfdisk --append --no-reread /dev/mmcblk0             # 2048 sectors = 1 MiB, after the last partition
sudo partx --add /dev/mmcblk0 2>/dev/null || sudo partprobe /dev/mmcblk0   # or reboot
sudo sfdisk --dump /dev/mmcblk0                             # the earlier entries must be unchanged
sudo dd if=/dev/zero of=/dev/disk/by-partlabel/b2largs bs=1M count=1 conv=fsync
```

`sfdisk --append` adds an entry and rewrites both GPT copies; it does not
touch partition contents. With the card laid out as in this document
(`BOOT`, `b2lroot`, `b2llog`) the new entry becomes partition 4, starting
where `b2llog` ends.

The block (`common/boot/b2l_card_args.h`, shared by the loader, the kernel
and the tests): `B2LARGS1`, the text length (1 to 400) and its CRC-32 as
little-endian words, 16 zero bytes, the text from byte 32, zeros up to 1024.
The text is one line of arguments separated by single spaces, each `name` or
`name=value`:

- a name is `b2l_` followed by `a-z`, `0-9`, `_`: none of XNU's own arguments
  (`debug`, `rd`, `cs_enforcement_disable`, `-v`, ...) can be set from the card;
- a value is one or more of `A-Z a-z 0-9 _ . , : + -`;
- refused names: those that decide where the root is, what is written to UFS
  or how code is trusted, and the loader's own (prefixes `b2l_root`,
  `b2l_unsealed`, `b2l_native_cache`, `b2l_cache_`, `b2l_ufs_`, `b2l_pacga`,
  `b2l_arm64e`, `b2l_precompiled`, `b2l_userspace_bootstrap`, `b2l_system_log`,
  `b2l_sd_log`, `b2l_wdt_`, `b2l_run`, `b2l_card_args`);
- a name given twice, or one that is already on the loader's line, is refused:
  XNU takes the first match, so the card could not change it anyway.

One fault rejects the whole block; the boot goes on with the loader's line.
The loader only reads the partition. It appends ` b2l_card_args=<status>`
and, for status 0, the text, last on the line, and the kernel says in its log
what happened (the loader's own line is on the screen only):

```
B2L ARGS: card arguments applied: b2l_gles=1 b2l_gles_flags=256
B2L ARGS: card arguments: none set (block is blank) (status 1)
B2L ARGS: card arguments: the card has no b2largs partition (status 20)
B2L ARGS: card arguments: rejected: checksum (status 4)
B2L ARGS: card arguments: rejected: a name is not b2l_* or is reserved (status 8)
B2L ARGS: card arguments: rejected: a name is already on the loader's line (status 10)
B2L ARGS: no card arguments (no SD card handed over, or a loader without them)
```

Status values: 0 applied, 1 blank, 2 no `B2LARGS1`, 3 length, 4 checksum,
5 non-zero bytes outside the text, 6 character, 7 form, 8 name, 9 name twice,
10 name on the loader's line, 11 command line full, 20 no partition, 21 more
than one or under 4 KiB, 22 read error.

The arguments are on the command line from the kernel's first instruction,
so they also reach the ones marked "loader" in
[d200p-features.md](d200p-features.md). They apply to every boot until they
are changed: there is no one-shot. If an argument stops the boot, clear the
block from Linux (the boot image itself is untouched), or take the card out.

Writer, `scripts/b2l-bootargs.py` (Python 3, standard library only; copy it
to the phone). It opens the partition read-only unless asked to write,
writes only the first 1024 bytes, applies the loader's rules first, refuses a
block device whose GPT name is not `b2largs`, refuses to overwrite data of
another kind without `--init`, and reads the block back:

```sh
sudo python3 b2l-bootargs.py --dev /dev/disk/by-partlabel/b2largs                      # show
sudo python3 b2l-bootargs.py --dev /dev/disk/by-partlabel/b2largs --set "b2l_gles=1 b2l_gles_flags=256"
sudo python3 b2l-bootargs.py --dev /dev/disk/by-partlabel/b2largs --add b2l_gpu_coherency=31
sudo python3 b2l-bootargs.py --dev /dev/disk/by-partlabel/b2largs --remove b2l_gles_flags
sudo python3 b2l-bootargs.py --dev /dev/disk/by-partlabel/b2largs --clear
python3 b2l-bootargs.py --check "b2l_gles=1"                                            # rules only
```

Host tests: `tests/card_args_test.c` (run by `scripts/test-loader.sh`) and
`tests/test_card_args.py`, which checks the writer against the loader's code
and the loader's real command line. **Not yet run on the phone.**

### Console log on the card (`b2llog`)

A boot from the card has no UFS transport, so the `SYSTEM` log tail is out of
reach. The card can carry the log itself, in a dedicated GPT partition:

| | |
| --- | --- |
| Name | `b2llog`, any letter case, exactly one on the card |
| Size | 17 MiB to 4 GiB, a multiple of 4096 bytes; **256 MiB** recommended (15 boots) |
| Type GUID | not examined; use Linux "reserved" `8DA63339-0007-60C0-C436-083AC8230908` so nothing mounts or formats it |
| Contents | all zero before the first use (at least the first 1 MiB, the first 8 KiB of every 16 MiB step after that, and the last 4 KiB) |

Layout (`xnu-overlay/bsd/dev/b2l_sd_log.h`): two superblock copies in the
first 8 KiB (`B2LSDLG1`, boot counter, CRC32), then from 1 MiB on one 16 MiB
**slot** per boot, `(size - 1 MiB) / 16 MiB` of them (at most 64). A slot is
exactly the framed region of [the persistent console](persistent-console.md),
so the writer, the worker and the record format are the ones the `SYSTEM` tail
uses. Boot *n* takes slot `(n - 1) % slots`; the oldest boot is overwritten.
A slot holds about 14.6 MiB of text; a longer boot keeps its newest text.

Rules the kernel follows (`b2l_start_sd_log` in `b2l_ufs_disk.c`):

- The partition is used only if exactly one partition has the name, its
  extent lies on the card, overlaps no other partition and not the authorized
  root, and its size fits the table above.
- A valid superblock makes it ours. Without one it is initialized only if it
  is **blank** (the zero check above); anything else is left untouched and
  reported. To reuse a partition that held something else, or after resizing
  it, zero it from Linux.
- Writes go through a private window: the whole partition while it is being
  validated, then only this boot's slot. No BSD node of the card becomes
  writable for it; `/dev/b2lsd0pN` of the log stays read-only.
- Order at start: slot header, flush, superblock, flush, then the log writer.
  A boot number is never reused: if the newest superblock is lost, the slot
  headers show which numbers were taken.
- One log per boot. Root on the card: `b2llog` first, the `SYSTEM` tail if it
  is not usable. Root on UFS: the `SYSTEM` tail first, `b2llog` if that is not
  usable. `b2l_system_log=1` (set by the loader) enables both;
  `b2l_sd_log=0` keeps the card out of it.

Kernel lines:

```
B2L LOG: SD b2llog p3 persistent console enabled; boot 7 slot 6 of 15; log bytes=16777216
B2L LOG: SD b2llog p3 persistent console enabled; boot 1 slot 0 of 15 (blank partition initialized); log bytes=16777216
B2L LOG: the card has no b2llog partition
B2L LOG: SD b2llog partition rejected error=17 (more than one)
B2L LOG: SD b2llog partition rejected error=22 (size, alignment or overlap)
B2L LOG: SD b2llog p3 rejected error=66 (holds foreign data, nothing written; zero it to use it)
B2L LOG: SD b2llog p3 rejected error=5 (I/O error, not used)
B2L LOG: SD b2llog p3 overlaps the root; refused
B2L LOG: SD b2llog p3 slot 6 rejected error=...
B2L LOG: SYSTEM p25 log tail left alone, the console is on the card; HFS cache bytes=...
```

After an I/O error a slot header may already have been written, never
anything outside the partition.

What reaches the card and when: everything printed since the kernel started
is written in one go when the log starts (the worker no longer stops after
128 pages while a backlog remains), then every second for the first 300 s
and every 5 s after that, each batch followed by a status check of the card.
On the first panic the panicking thread waits up to 2 s for the worker to
write what is in the ring, which includes the `B2L FIRST PANIC` / `B2L PANIC
FORMAT` lines, provided it panicked with interrupts and preemption enabled
and not inside the storage path. The native panic text printed after that,
and anything in the last 1 s (5 s) before a hard hang or watchdog reset, is
not on the card.

Reading it, on the phone under postmarketOS (needs `python3`; copy
`scripts/pull-b2l-log.py` and `scripts/b2l-log-region.py` into one directory):

```sh
sudo python3 pull-b2l-log.py --raw /dev/disk/by-partlabel/b2llog --list          # boots found
sudo python3 pull-b2l-log.py --raw /dev/disk/by-partlabel/b2llog --boot last     # newest boot to stdout
sudo python3 pull-b2l-log.py --raw /dev/disk/by-partlabel/b2llog --output ios-log.txt   # all boots
```

or from a copy (`sudo dd if=/dev/disk/by-partlabel/b2llog of=b2llog.img bs=1M`,
then `--raw b2llog.img` anywhere). The path is opened read-only. Each boot
starts with `===== B2L boot N (slot S, B bytes) =====`.

## UHS-I and DMA

SDR104 with programmed I/O runs on the device. The engine's self-test failed
on the first device run and the transport stayed on programmed I/O, as
designed. The FIFO thresholds written after that ("FIFO thresholds for the
engine" below) are host-built and host-tested; no device result with them is
recorded here.

Firmware (`B2L_ENABLE_SD_UHS=1`, default off):

- the importer lets MshcDxe attempt the CMD11 voltage switch when the card
  sets S18A; the board library then writes LDO2 to 1.8 V (control byte
  `0xC0`: S2MPS19 LDO2 is 1.8 V + 25 mV a step, selector 0, from Linux
  `regulator_desc_s2mps19_ldo(2, MIN_1800_MV, STEP_25_MV)`) and reads it
  back. LDO15 (card supply) stays at 2.8 V. A failed switch power-cycles the
  card (both LDOs back to 2.8 V) and identification runs again at 3.3 V;
- MshcDxe tries SDR104 with CMD19 tuning over the eight CLKSEL sample phases
  (needs at least three adjacent passing phases), then SDR50, then high speed.
  SDR104 asks for its 208 MHz limit so that the board divider gives
  806 MHz / 4 = 201.5 MHz (Linux asks for 202 MHz for the same reason);
  SDR50 runs at 67.2 MHz (the ratio rounds up, as Linux's divider does);
- CLKSEL for both UHS modes is `<div 3, drive 3, sample tuned>` (Linux:
  `samsung,dw-mshc-sdr-timing = <0 2>`, ciu-div 3, and dw_mmc-exynos puts the
  divider into the drive field for SDR50/SDR104);
- at SDR104 the board library sets the card read threshold to one 512-byte
  block (CDTHRCTL `0x02000001`), as Linux's dw_mci_ctrl_thld does for every
  SDR104 read.

Kernel:

- IDMAC with 64-bit chained descriptors (4 KiB each, one 4 KiB ring page for
  512 KiB), a bounce buffer and the ring in one `kmem_alloc_contig`
  allocation checked page by page against loader-owned RAM, like UFS. Clean
  before the engine reads, clean+invalidate around what it writes. Completion
  is polled: data over (and the automatic stop), plus the receive/transmit
  status or the last descriptor handed back. A fatal bus error or a transfer
  the engine did not finish is retried by PIO; three such failures and DMA is
  off for the boot. No security unit window is programmed: Linux runs this
  controller as `DW_MCI_TYPE_EXYNOS7870` (no `-smu` compatible) and does not
  either;
- before DMA is used, the first 128 and the last 8 blocks are read by DMA
  into a pattern-filled buffer and compared block by block with PIO reads;
  the first DMA write is read back by PIO. A difference leaves PIO (or DMA
  for reads only) in charge;
- boot argument `b2l_sd_dma=0`: PIO only; `b2l_sd_dma=2`: DMA for reads only.

Reads that give the CPU away (2026-12-23; reads only, writes are as before).
Boot 35 ran 40 minutes with it without a card error, but did not start faster:
first real picture at 90 s, against 81 to 85 s in boots 29, 31 and 34 (one
boot; the big cores were also throttled further, to 1378 MHz). Its counters
show why: from 37 s to 110 s the card is in use 91 to 96 % of the time, with
20 to 50 threads waiting. Up to the picture it delivers 1.9 GiB in about
50,000 reads, a demand read being 43 KiB and 0.92 ms on average, of which
the bus needs 0.43 ms:

- Waiting for a DMA read. The driver used to ask for the end with `delay(1)`
  in between. That is not a spin here: this port sets no CPU idle latency, and
  then XNU blocks the thread and arms a timer for any delay, however short. So
  a long read is hundreds of wake-ups and context switches. A read of 32 KiB
  or more now first sleeps for 7/8 of the least time the bus needs (1024 card
  clocks a block), and every DMA read then asks every 20 us.
  `b2l_sd_sleep=0`: as before.
- Read-ahead. `b2l_strategy` does every transfer in its caller. Reads the
  cluster layer starts ahead of need (`B_ASYNC`, with their own UPL, not
  page-ins) now go to one worker thread (`b2l_sd_readahead.h`), at most 8 at a
  time; beyond that the caller does its own again. A read somebody waits for
  goes first: the worker holds back for it, at most 2 ms. `b2l_sd_async=0`: as
  before.
- `B2L SD PERF: ms=... read=N/KiB wait= busy= max= ahead=... write=...
  sizes=a/b/c/d deep= full= held= waits=`: what the card did since the last
  such line, in ms: waiting for the disk, then the transfer; `max` is the
  longest a reader waited; sizes are reads up to 16, 64, 256 KiB and larger;
  `waits` counts sleeps and pauses. Every 2 s for three minutes, then every
  10 s, then once a minute. Printed with the switches off as well, for
  comparison.
- Page-in size (run as boot 37, 2026-12-23: **no gain**, see below). XNU reads at
  least 32 KiB around a missing page (`preheat_min_bytes`) and lets that grow
  to 512 KiB for files whose extra pages get used. With the root on the card
  the least is now 128 KiB, because a command costs about 0.45 ms before any
  data comes. `b2l_pagein_kb=N` (16 to 512, whole 16 KiB pages): another
  size; 32 is XNU's. Line: `B2L SD: page-ins read 128 KiB at least ...`.
- Trace (same build). Every card transfer of the first 180 s after power-on is
  kept in memory (`b2l_sd_trace.h`, 100,000 entries) and written to the log
  after that, for one to three minutes: leave iOS running for six minutes,
  then pull the log. `python3 scripts/sd-trace.py LOG` shows what was read more than
  once, what a read costs, and what other read sizes would have cost.
  Only with `b2l_sd_trace=1` (since 2026-12-24).
- Boot 37, with 128 KiB page-ins and the trace: no card error, but the first
  real picture came at 104 s (90 s in boot 35). One boot, with a warm phone
  and the big cores down to 1378 MHz, so the 14 s are not all due to the
  setting. What the trace of the first 180 s says does not depend on that:
  - page-ins still average 47 KiB. The larger minimum did not make them
    larger; why is not examined;
  - almost nothing is read twice: 28 of 2742 MiB;
  - a read costs about 0.42 ms and then 87 MB/s. The page-ins up to 90 s took
    35.5 s; as aligned 128 KiB reads they would take 33.9 s by that formula,
    as 256 KiB reads 34.9 s. Read size is not worth more work;
  - the amount is what costs: 1.6 GiB of page-ins before 90 s. Writes cost
    2.3 ms each, 8.9 s before 90 s for only 52 MiB.
  - which files (trace blocks matched to the HFS catalog, up to 90 s): 1324 of
    1624 MiB, 28.5 of 35.5 s, are the dyld shared cache, in 84 of its files;
    468 other system files take 276 MiB and 6.5 s, the largest `locationd`
    (29 MiB) and `CommCenter` (24 MiB);
  - writes up to 90 s: 4.5 s HFS journal, 2.6 s HFS catalog, 1.8 s all the
    rest. The root is mounted `noatime`, so access times are not the reason;
    which process causes them is not known;
  - estimate, not tried: everything read up to 90 s (42.8 s of card time) as
    sorted, merged ranges would take about 26 s, and from 26.6 to 38 s the
    card is in use for only 2.5 s. That needs the next start to want mostly
    the same blocks, which one trace cannot show.
- Boot 38, with `b2l_pagein_kb=32` in the card's `b2largs` (it stays there): no
  card error, first frame at 57 to 58 s and first real picture at 96 s (boot 37:
  64 to 65 and 104 s), again with the big cores at 1378 MHz. Up to the picture:
  1845 MiB of page-ins in 38.3 s, 185 MiB of read-ahead in 6.0 s, 71 MiB of
  writes in 10.9 s.
  - 94.4 % of the pages read before that picture were read before boot 37's
    picture too, and 8.6 % of boot 37's were not wanted again. So two starts do
    want nearly the same blocks, and the estimate above (about 26 s of card time
    instead of 42.8 s) is worth trying. Not built.
- `ms=` there, in `B2L XNU C ENTRY`, `B2L XNU n:` and `B2L TIME:` lines is the
  clock behind `sec=`, which runs since power-on: at the kernel's entry it is
  the time the firmware and the loader took.

Expected lines: loader `B2L: SD mode SDR104 card clock 201500000 Hz ...`,
kernel `B2L SD: IDMAC before use CTRL=... FIFOTH=0x201f0020 ...`,
`B2L SD: IDMAC ring pa=... self-test 128+8 blocks matched PIO; variant=0
(linux-thresholds) FIFOTH=0x401f0020 (PIO 0x201f0020) AXI=...` and
`B2L SD: inherited card ... 4-bit SDR104 1.8V card-clock=201.5 MHz ...;
IDMAC DMA reads+writes; ...`.

### FIFO thresholds for the engine

First device run (SDR104, PIO fine): `IDMAC self-test failed error=4
RINTSTS=0x424 IDSTS=0xa000 STATUS=0x109502`.

| Register | Decoded |
| --- | --- |
| RINTSTS `0x424` | command done, receive data request, **host timeout** (HTO); no data-over, no CRC/start/end-bit error |
| IDSTS `0xa000` | engine state 5 = waiting for a write request (data from the FIFO); no bus error (EB 0), no descriptor-unavailable, nothing completed |
| STATUS `0x109502` | 8 items (64 bytes) in the FIFO, below the receive watermark, not empty, not full; data state machine busy; card not holding DAT0; last command index 18; no DMA request or acknowledge |

The engine had read its first descriptor from memory and found it valid
(otherwise: state 1 with descriptor-unavailable, or a bus error), so the ring
address, the descriptor layout and the cache maintenance were right, and
there is no IOMMU in the way (the Linux DT has no `iommus` on `mmc@13d00000`).
It was waiting for the FIFO to ask for a burst, and the FIFO never did.

Cause: FIFOTH. The firmware (PIO) leaves `0x201f0020`: bursts of 8 items,
receive watermark 31, and the kernel did not touch it. The engine takes a
burst only while the FIFO holds more than the watermark, so at the end of a
512-byte block (64 items, the whole FIFO) some of it stays behind. At SDR104
the card read threshold (CDTHRCTL `0x02000001`) lets the card send the next
block only when the FIFO has room for all 512 bytes. It never has, the card
clock stays stopped, and the controller reports HTO. PIO does not care: it
reads whatever STATUS says is there.

Linux (`dw_mci_adjust_fifoth`, called for every DMA transfer) programs the
largest burst that divides both a block and half the FIFO, watermark one below
it: for 512-byte blocks `0x401f0020` (bursts of 32, watermark 31), which
empties the FIFO at every block end. The kernel now does the same for the
length of an engine transfer and puts the firmware's value back for PIO. It
also sets what else Linux has set when it uses the engine: the Exynos
wrapper's AXI non-blocking-write bit (`+0x180` bit 7, `dw_mci_exynos_priv_init`)
and the engine's interrupt enables (the controller's interrupt output stays
off). An HTO or FIFO over/underrun during an engine transfer now counts as an
engine failure (PIO retry, three and the engine is off), not as a card error.

The databook model predicts 24 items left behind with the firmware's value;
the phone showed 8. So the self-test does not rely on one answer. It tries,
in order, and keeps the first that matches PIO:

| Variant | FIFOTH | Card read threshold |
| --- | --- | --- |
| 0 `linux-thresholds` | `0x401f0020` | firmware's |
| 1 `single-item-bursts` | `0x00000020` (bursts of 1, watermark 0) | firmware's |
| 2 `no-read-threshold` | `0x401f0020` | off for engine reads only; every data error then counts against the engine |

Every variant that fails prints two lines, taken before anything is stopped
or reset:

```
B2L SD: IDMAC failed variant=N (name) error=E RINTSTS=... STATUS=... (fifo=.. rx-mark=.. mc-busy=.. dma-req=.. dma-ack=..) IDSTS=... (fsm=.. eb=..)
B2L SD: IDMAC dump variant=N CTRL=... BMOD=... FIFOTH=... HCON=... CDTHRCTL=... AXI=... IDINTEN=... DBADDR=... DSCADDR=... BUFADDR=... BYTCNT=... TCBCNT=... TBBCNT=... desc=.. des0-first=... des0-last=... ring=... bounce=...
```

`TCBCNT` is what the card sent, `TBBCNT` what left the FIFO, `BUFADDR -
bounce` what reached memory, `DSCADDR - ring` the descriptor in use
(32 bytes each), and `des0` bit 31 clear means the engine closed that
descriptor. `error=8` with no dump (`transfer completed, data differs from
PIO`) is an addressing or cache problem instead. The same two lines follow a
later engine failure.

## Building

```sh
scripts/setup-firmware-tree.sh "$FIRMWARE_DIR"       # also fetches the MshcDxe commit
B2L_ENABLE_SD=1 B2L_ENABLE_TOUCH=1 ... scripts/build-boot-firmware.sh   # + B2L_ENABLE_SD_UHS=1 for UHS-I
scripts/prepare-xnu.sh && scripts/build-kernel.sh ...
scripts/package-boot.py ...
```

`B2L_ENABLE_SD=probe` builds the read-only probe firmware instead. Without
`B2L_ENABLE_SD` the firmware is unchanged; the loader then finds no card and
the kernel never touches the slot. A work tree that has had SD support
imported keeps it; use a fresh tree to go back.

Host tests:

```sh
scripts/test-sd-transport.sh                 # data path model, two-disk adapter
scripts/test-loader.sh                       # /chosen properties
scripts/test-ufs-transport.sh                # device paths
bash tests/test-persistent-log.sh            # detached SYSTEM layout, b2llog
python3 tests/test_sd_log.py                 # b2llog alone: C code + the reader
python3 tests/test_sd_readahead.py           # read-ahead worker with threads, ASan and TSan
python3 tests/test_sd_trace.py               # trace text against scripts/sd-trace.py, page-in size
python3 tests/test_import_sd_firmware.py     # importer on a synthetic tree
python3 tests/test_hfs_provider.py "$XNU"    # rd=b2l-sd in the patched root hook
```

The controller model in `tests/sd_protocol_test.c` encodes the same
assumptions about the DesignWare host as the code, so it shows consistency,
not that the hardware agrees.

## Preparing a card (on the Mac)

Use a **dedicated** card of at least 64 GB (the root filesystem is 32 GiB),
ideally A1/A2 class. Never a card that holds anything else: the whole card is
repartitioned.

```sh
diskutil list external physical                 # find the card: /dev/diskN. Check the size twice.
diskutil partitionDisk /dev/diskN 1 GPT JHFSX b2lroot 0b
diskutil unmountDisk /dev/diskN
# diskutil leaves the GPT *name* of an HFS partition empty and macOS gpt(8)
# refuses to write labels, so set it with the tool from this repository:
scripts/label-gpt-partition.py /dev/rdiskN 2 b2lroot            # dry run, read it
sudo scripts/label-gpt-partition.py /dev/rdiskN 2 b2lroot --write
gpt -r show -l /dev/diskN                       # entry 2 must read "b2lroot"
sudo dd if=out/ipsw/ios26-userdata.hfs.img of=/dev/rdiskNs2 bs=4m
diskutil eject /dev/diskN
```

The result is a GPT with an EFI partition (unused) and `b2lroot` (entry 2,
the rest of the card) holding the same journaled HFSX image that goes to UFS
`userdata` today. The partition may be larger than the filesystem. This was
rehearsed on a disk image: the port's GPT parser accepts the macOS-made table
and finds `b2lroot` with an HFSX header.

The label tool validates both GPT copies before it changes one name field and
the four checksums covering it, and verifies the result afterwards.

## Device test plan

This plan was written before the first run, for a boot through S-Boot with
the image in UFS `BOOT` (sda14), which on the dual-use phone is pmOS's
U-Boot. The phone reached step 3 another way, with U-Boot left in sda14 and
the image on the card (see [coexistence](#coexistence-with-u-boot-and-postmarketos)),
so steps 1 and 2 were not carried out as written and step 4 is open. Every
step that flashes sda14 needs the owner's go-ahead.

Before anything: a verified copy of the current `BOOT` content (U-Boot) on the
Mac, TWRP reachable, battery above 50 %, the Linux SD card **out** of the tray.

**Fallback at every step:** boot TWRP, write the
saved U-Boot image back to `BOOT`, reboot. Nothing in these steps writes
`userdata`. A hang is ended with power + volume down, which also power-cycles
both SD supplies.

1. **Probe firmware, no writes to the slot** (`B2L_ENABLE_SD=probe`), prepared
   card in the tray. The loader prints two `B2L: SD ...` lines, waits 60 s and
   stops. Expected: `stage 1`, `status` = `EFI_UNSUPPORTED` (low bits `0x3`),
   `flags 0x3` (probe, tray in), PLL value with bits 31 and 29 set, `mux` bit 0
   set, `LDO15 30->ff LDO2 28->ff` (3.0 V and 2.8 V, both off, as Linux
   reported these rails before its SD driver; `ff` = not read again). A supply byte of `ff` before, or a PLL without bit 29: stop,
   the plan's assumptions do not hold. Then force a reset and restore U-Boot or
   go on.
2. **SD firmware, card without a root** (a card partitioned as above but with
   `b2lroot` zeroed or not yet imaged, or simply the real card later).
   Expected on screen: `stage 5 status 0x0`, `LDO15 30->e8 LDO2 28->e8`, then
   either `B2L: SD card N MiB handed over; root on UFS USERDATA (b2lroot holds
   no HFS volume)` or nothing (identification failed: MshcDxe prints nothing in
   a release build, so the next step would be a DEBUG firmware build). On this
   phone XNU then panics for lack of an HFS root on `userdata` without writing
   anything; the kernel log line to look for before that, on screen, is
   `B2L SD: inherited card blocks=...` followed by `B2L SD: /dev/b2lsd0 and
   /dev/rb2lsd0 ready` and `primary+backup GPT CRC verified`.
3. **Root on the card.** Expected: loader `root on SD b2lroot`; kernel
   `B2L UFS: rd=b2l-sd keeps the root off this disk`, `B2L SD: GPT b2lroot p2
   ... b2lroot read-write authorized`, `BSD root: b2lsd0p2`, `B2L SD: first
   native write programmed and verified by card status`, then the usual boot to
   SpringBoard. Any `B2L SD: read|write ... first error=` line is a transfer
   error with the raw interrupt status; `card disabled` means recovery failed.
   With a `b2llog` partition on the card: `B2L LOG: SD b2llog pN persistent
   console enabled; boot 1 slot 0 of 15 (blank partition initialized)`, and the
   log is read from Linux with `pull-b2l-log.py --raw`. Otherwise the
   persistent log (if `SYSTEM` is provisioned) is pulled from TWRP as today.
4. **Soak.** Journal replay after a forced reset during writes; a long copy
   inside iOS; a second card brand. Count retry lines.

Stop conditions: any step whose output differs from the expectation in a way
this document does not explain.

## Coexistence with U-Boot and postmarketOS

The iOS boot image was made for `BOOT` (sda14), the partition pmOS's U-Boot
lives in, and the loader reads the kernel from the partition named `BOOT`
that carries its trailer. What the SD root changes is the root: with the root on the card, an iOS boot no longer
writes `userdata` (it stays read-only and is never mounted), so pmOS's data
survives an iOS session. The only UFS writes left are the log tail and cache
file inside `SYSTEM` (sda25), and only if that partition already holds the
port's provisioned HFS volume.

| Way | What changes hands | State |
| --- | --- | --- |
| Swap `BOOT` from TWRP | write the iOS `boot.img` or the saved U-Boot image to sda14 for each switch | works as is; manual, about a minute |
| Image on the card, started by U-Boot | U-Boot stays in sda14. The card has a GPT partition named `BOOT` (64 MiB here) with the iOS `boot.img`; U-Boot power-cycles the card's supply and enters BootShim from that image before it has initialised UFS; the loader finds the `B2LXNU02` trailer in the card's `BOOT` and the root in `b2lroot` | **in use on the phone.** The U-Boot side is not in this repository. After U-Boot, `PLL_MMC` reads enabled and selected with its lock flag clear; the board library accepts that (report flag `0x4`). Without a UFS boot LUN the kernel has no UFS transport, so the UFS log tail and cache are off; the log goes to `b2llog` |
| Entry in pmOS's systemd-boot menu | `uefi/B2lUbootMenu`: an EFI program that leaves a marker in RAM (`0x8F000000`) and warm-resets; U-Boot's boot command finds it before it touches UFS and shows its menu (`B2LM`, no options) or starts iOS from the card (`B2LI`, `options ios`) | built with `scripts/build-efi.sh`; needs the matching U-Boot command |
| Chain-load from systemd-boot | `uefi/B2lChain`: finds the boot image on a `BOOT` partition, leaves boot services and enters BootShim as S-Boot would (EL1, MMU and caches off) | reaches BootShim, then Mu hangs on the UFS controller U-Boot has initialised by then. Kept for a U-Boot that leaves UFS alone; the marker entry above is the way that works |

With the image on the card, iOS is a card and nothing of pmOS is replaced. A
new image is written from the running system with `adb shell flashboot`
([USB notes](usb-device-notes.md#a-new-boot-image-over-adb-flashboot)), or
from TWRP or Linux to the card's `BOOT` partition.

## Risks and open points

1. **Supply writes over Speedy** are unproven on this board. Under Linux the
   same LDOs are switched through ACPM. PmicDxe already writes other S2MPS19
   registers over Speedy at every boot of this firmware; the probe build shows
   whether the two LDO bytes read sensibly before anything is switched.
2. **Wrong register or bit** in the board library would put a wrong voltage on
   the card or pads. Mitigated by read-back, by the fixed 2.8 V value both
   Linux and the vendor tree use, and by the probe step. LDO15 goes from the
   bootloader's 3.0 V to 2.8 V (the vendor setting).
3. **`PLL_MMC` state** after S-Boot without U-Boot in between is inferred from
   the Linux measurement (U-Boot does not touch it). Checked at run time.
4. **The handoff**: something between MshcDxe and the kernel could leave the
   card or clock in another state. The kernel refuses anything but an idle
   card in the transfer state, and reads both ends of the card first.
5. **The controller model is mine.** FIFO level units, the automatic stop and
   the interrupt bits follow the Synopsys core as MshcDxe uses it, but the
   first real transfer is the first real test. Errors are logged with the raw
   status so a wrong assumption is visible.
6. **Performance.** Without `B2L_ENABLE_SD_UHS`: high speed at 40 MHz (Linux
   measured 18.6 MB/s in this mode). With it and a UHS-I card: SDR104 at
   201.5 MHz (Linux: 87 MB/s reads with IDMAC). A status command after every
   write keeps random writes slow either way.
7. **Hybrid tray.** Tray detect cannot tell a SIM-only tray from one with a
   card: the slot is powered and identification fails, harmlessly. Pulling the
   tray while iOS runs loses the root.
8. **A foreign card** (for example the Linux one) is brought up and read by the
   firmware (GPT, filesystem probing) but never handed to the kernel unless it
   has a partition named `b2lroot`, and never written by either.
9. **Card errors after a write** are detected by one status read once busy has
   ended. A card that reports a programming error later than that is not
   caught until the next command.
10. **The log shares the card with the root.** Every batch is small (4 KiB
   pages, one command each, then a status check) and holds the disk lock, so
   root I/O waits behind it; the first batch after start is the largest. A
   card error in the log path goes through the same retry and recovery as the
   root's, and a card that cannot be recovered is disabled for both. The blank
   check samples the partition (see the table), it does not read all of it.

## Verified on the phone, and not

Verified:

- the firmware bring-up after U-Boot (supplies, pins, clock from an idle
  `PLL_MMC`, identification) and the hand-over to the kernel;
- UHS-I: the 1.8 V switch and SDR104, every tuning phase passing;
- the kernel transport with programmed I/O, the disk layer, `rd=b2l-sd`: iOS
  boots from `b2lroot`;
- the boot image in the card's `BOOT` partition, read by the loader and
  rewritten from iOS with `flashboot`.

Seen and not resolved: the DMA engine's self-test failed on its first run
(`error=4 RINTSTS=0x424`, "FIFO thresholds for the engine"); programmed I/O
took over.

No result recorded: the engine with its new thresholds; arguments from
`b2largs`; the probe firmware and a card without a root (steps 1 and 2 of the
plan); a boot through S-Boot with the image in UFS `BOOT` and the card as
root; the soak (step 4); a second card.

## Not done

- card re-identification inside XNU (a card lost at 1.8 V cannot be
  brought back without the firmware);
- DMA in the firmware driver (MshcDxe still uses PIO);
- capture region and test plans with an SD root;
- unsealed-root and precompiled-root tooling still assume `userdata` when
  they talk to the phone (`scripts/b2l-device.py` and friends were not changed).
