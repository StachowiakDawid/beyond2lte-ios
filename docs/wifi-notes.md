# WiFi: notes and the milestones so far

Status:

- **M1, verified on the phone (2026-11-23).** The PCIe link comes up on the
  first try (2.5 GT/s, one lane) and the BCM4375 answers: endpoint
  `14e4:4475`, class `0x028000`, revision 5, subsystem `14e4:4375`, BAR0
  64-bit memory of 64 KiB, BAR2 64-bit memory of 4 MiB. `wifi 3` leaves the
  link up, `wifi 2` powers it down again; no hangs.
- **M2, verified on the phone (2026-11-23).** `wifi 4`: chip id `0x10054375`
  (BCM4375 rev 5), core table at `0x18111000` with 11 cores (ChipCommon
  rev 64, two 802.11 rev 82, ARM CR4 rev 15 at `0x18002000`, PCIe core rev 64
  at `0x18003000`, GCI, PMU rev 35), RAM `0x190000` at `0x170000`. `wifi 5`:
  firmware up 350 ms after the ARM was released, on the first try; shared
  structure at `0x0024f8bc`, flags `0x30040007` (IPC 7, host-ready
  doorbell, DAR registers, XOR checksum on device messages; neither host
  memory indices nor 2-byte indices), 511 rx buffers; console banner `RTE
  (SDIO-PCIE-MSGBUF) 18.41.117 (B1 Network/rsdb) on BCM4375 r5`.
- **M3, verified on the phone (2026-11-23).** `wifi 6` on the first try:
  2 MiB of DMA memory, ring info read (IPC 7, index stride 4), the five
  rings and their buffers posted, 35 firmware commands answered, the
  regulatory blob accepted (CLM API 20.0), country `PL` revision 0, the
  interface up. `wifi scan` works with the version 2 scan request and lists
  the networks in range on both bands.
- **M4, join: does not work with this firmware.** Samsung's build
  (18.41.117) has no supplicant of its own: `sup_wpa` and `wpa_ie` return
  -23 (`BCME_UNSUPPORTED`), while `wsec`, `wpa_auth` and `mfp` exist. A
  WPA2 network therefore needs the 4-way handshake done by the host; that
  is the next step. Frames, `en0`, `wifi ip` and `wifi ping`
  (`common/wifi/b2l_msgbuf.h`, `b2l_wl.h`, `bsd/dev/b2l_wifi_netif.c`) have
  only run against the model of the firmware in `tests/test_wl.py`.

The first research (2026-11-12) used the LineageOS 4.14 kernel. The
implementation (2026-11-23) follows the mainline-style driver of this phone's
postmarketOS port, where Wi-Fi works, and corrects three points of the first
notes; the tables below are updated:

- The block at `0x13EC0000` is not the address translation unit but Samsung's
  "I/A" sequencer. Address translation is the DesignWare viewport at DBI
  `+0x900`.
- WLAN_REG_ON (`gpg0-5`) is on the PERIC0 pin controller (`0x10430000`, bank at
  `+0x80`), not CMGP.
- No SysMMU is needed: Linux runs the link with plain physical DMA.

## Milestone 1: link up, endpoint identified

`b2l_wifi` boot argument (read 90 s after boot), or `adb shell wifi N` at any
time:

| Stage | What it does |
| --- | --- |
| 0 | Nothing. |
| 1 | Survey: clock gates, pins, PHY isolation; the controller's link state only if its clock already runs. No writes. Default of `adb shell wifi`. |
| 2 | Clocks on, WLAN_REG_ON cycled (100 ms off, 200 ms on), PERST#, PHY and root port set up, link trained at 2.5 GT/s (three tries of 20 ms), configuration space read through outbound window 0, BARs sized. Then PERST#, PHY power-down and isolation, WLAN_REG_ON off, the three pins as found. **Default at boot.** |
| 3 | As 2, link left up. |
| 4 | M2, see below: as 2, and before powering down: memory window, BARs, chip identity, core table. |
| 5 | M2: as 4, then firmware download and start. Left up on success, powered down on any failure. |
| 6 | M3: as 5, then message rings and the station's set-up; see below. |

A run of stage 2 or above that finds the link left up (by stage 3 or 5)
powers the chip down first, so stages can be repeated in one boot.

`B2L_WIFI_DEFAULT_STAGE` in `B2LWifi.cpp` is the compile-time switch. Stages
2 to 4 take about half a second, whether or not the link trains, and log
`B2L WIFI:` lines.
A good run ends with:

```
B2L WIFI: training try 1: link up, ltssm 0x11 (L0), path 00>...>11
B2L WIFI: link after 100 ms: ltssm 0x11 (L0), speed 1, 1 lane(s)
B2L WIFI: endpoint 14e4:4475 class 0x028000 rev 0x.. ...
B2L WIFI: bar0 mem64 value 0x... size 0x...
B2L WIFI: bar2 mem64 value 0x... size 0x...
B2L WIFI: result: ok; link up after 1 tries, endpoint 14e4:4475, ... register writes
```

`4475` is what brcmfmac knows the BCM4375 as; `4476`/`4477` are its
single-band IDs. When the link does not train, the `path` of link states shows
where it stopped: `00>01` (detect) means the chip is not seen at all (power,
PERST#, reference clock), stopping in `02`..`04` (polling) means it is seen but
the PHY does not lock.

What the first run on the phone settled (all three were assumptions):

1. Bit 21 of a `CLK_CON_GAT` register runs the clock (true while the CMU is in
   manual mode, which nothing in this kernel changes). The run stops before
   touching the controller if a gate does not read back as on.
2. The controller, PHY and DBI answer once their gates are on and the PHY is
   out of isolation. Had one not answered, the access would have hung the bus
   and the watchdog restarted the phone, with the last `B2L WIFI:` line in
   the SD log saying where.
3. The reference clock: the muxes (`CMU_TOP +0x1070`, `CMU_FSYS1 +0x140`) are
   left as the bootloader set them, as Linux leaves them, and the link
   trains. Their values are logged.

After a restart nothing of this remains: the SoC reset returns every register
and pin to its default, which also unpowers the chip.

## Milestone 2: chip bring-up and firmware start

What the chip needs is taken from how Linux's `brcmfmac` drives it on this
phone (upstream `pcie.c`, `chip.c`, `firmware.c` and the port's BCM4375
patch); the code is written for this repository.

### Stage 4: `adb shell wifi 4`

After the steps of stage 2, with the link up:

1. **Memory window.** Outbound viewport 1 of the root port: CPU
   `0x14000000`..`0x14FEFFFF` to the same bus addresses, type memory (the
   range of the Linux device tree; viewport 0 stays the configuration
   window). The bridge's memory base/limit register gets the same range.
2. **BARs.** BAR2 (the chip's memory) at `0x14000000`, BAR0 (its registers)
   at `0x14800000`, both read back; then memory decoding and bus mastering
   in the endpoint's command register.
3. **Chip identity.** BAR0 shows 4 KiB of the chip's backplane; which 4 KiB
   is set by the configuration register `0x80`. With it at `0x18000000`
   (ChipCommon) the first word is the chip ID.
4. **Core table.** ChipCommon `+0xFC` points to the enumeration ROM; every
   core with its revision, register base and wrapper base is logged.
5. ChipCommon and PMU capabilities, the ARM's reset state, and the RAM size
   (the sum of the ARM CR4's memory banks). Nothing is reset.

Then everything is powered down as in stage 2. A good run adds:

```
B2L WIFI: memory window: viewport 1 on, base 0x14000000 limit 0x14feffff, bridge range 0x14f01400
B2L WIFI: bar0 at 0x14800000 (reads 0x14800004), bar2 at 0x14000000 (reads 0x14000004), command 0x0006
B2L WIFI: first BAR0 access: chip id through the window at backplane 0x18000000
B2L WIFI: chip id 0x........: BCM4375 rev . package ., .. cores, backplane type 1
B2L WIFI: core table (EROM) at 0x18......
B2L WIFI: core 0: 0x800 chipcommon rev .. base 0x18000000 wrapper 0x181.....
B2L WIFI: core .: 0x83e arm-cr4 rev .. base 0x18...... wrapper 0x181.....
B2L WIFI: core .: 0x83c pcie2 rev .. base 0x18...... wrapper 0x181.....
B2L WIFI: chipcommon caps ... pmu caps ...
B2L WIFI: arm-cr4 ioctl 0x.. reset 0x.; RAM 0x...... bytes at 0x170000
B2L WIFI: result: ok; link up after 1 tries, endpoint 14e4:4475, ... register writes
B2L WIFI: result: chip BCM4375 rev ., .. cores, RAM 0x...... at 0x170000; 1 power-up(s), shared 0x0 flags 0x0; link powered down
```

| The run stops with | Meaning |
| --- | --- |
| `the root port has no second outbound viewport` / `the memory window did not enable` | The controller did not take viewport 1. No BAR was touched. |
| `the BARs did not take their addresses` | The line before shows what the BARs and the command register read back. |
| last line is `first BAR0 access...`, then a restart | The first read through the memory window hung the bus: the window or the BAR address is not what the chip decodes. |
| `BAR0 reads no chip id` | The read returned all ones or zero: decoding is on but the window shows nothing. |
| `the BAR0 window register did not take` | Configuration register `0x80` does not read back what was written. |
| `the core table could not be read` | The lines before show how far the scan got. |
| `the core table lacks chipcommon or the PCIe core` | The table was read but is not this chip's. |
| `LINK DOWN before ...` | The link state was checked before the named step and the link was gone; nothing was read after that. |

### Stage 5: `adb shell wifi 5`

As stage 4, then:

1. ARM out of reset but halted, both radio cores into reset.
2. The chip's own watchdog resets the backplane (link power management off
   around it, 100 ms). The endpoint must answer again with its identity; BARs
   or command bits the reset cleared are written again. The PCIe core's
   mailbox interrupt register is acknowledged.
3. ARM halted again; RAM sized again; the PCIe core's BAR2 size register read
   and written back.
4. Firmware to RAM at `0x170000` through BAR2 and **read back in full**; zero
   to the last word of RAM; NVRAM at the end of RAM, read back; below it the
   footer `{0x100, 0xFEEDC0DE}` and below that 256 random bytes.
5. The firmware's first word to address 0 (the reset vector), ARM released.
6. Every 50 ms, for 5 s: link state, then the last word of RAM. The firmware
   replaces the NVRAM's length word there with the address of its shared
   structure when it is up.
7. Shared structure: flags (the low byte is the IPC version, 5 to 7
   accepted), buffer counts, mailbox and ring addresses, and the first 1200
   bytes of the firmware's console (its version banner).

A firmware that was started and did not come up gets **one more try from a
full power cycle** (`WLAN_REG_ON` off and on, link retrained, everything
again): Linux on this phone sees a cold chip miss its first boot window now
and then. Success leaves the link up and the firmware running; every failure
ends powered down. A good run takes about 2 s plus the download and adds to
the lines of stage 4:

```
B2L WIFI: firmware: in memory, checked
B2L WIFI: chip reset by its watchdog; endpoint back, pcie2 rev .. mailbox 0x...
B2L WIFI: ARM halted (ioctl 0x21 reset 0x0); RAM 0x...... at 0x170000, BAR2 0x400000; firmware 1297036 bytes, NVRAM 8848, reset vector 0xbbdcf186
B2L WIFI: first BAR2 access: RAM at 0x170000 reads 0x........
B2L WIFI: firmware at 0x170000 and NVRAM at 0x...... verified, seed at 0x......; last word 0xf75c08a3; releasing the ARM
B2L WIFI: firmware up after ... ms: last word of RAM 0xf75c08a3 -> 0x00......
B2L WIFI: shared structure at 0x00......: flags 0x........, IPC version 7, ...
B2L WIFI: shared: max rx buffers ..., rx data offset ., h2d mailbox ..., ring info ...
B2L WIFI: firmware console: ... bytes written; the first ...:
B2L WIFI: fw: ... 18.41.117 ...
B2L WIFI: link left up, firmware running
B2L WIFI: result: ok; link up after 1 tries, endpoint 14e4:4475, ... register writes
B2L WIFI: result: chip BCM4375 rev ., .. cores, RAM 0x......; 1 power-up(s), shared 0x...... flags 0x......07; link left up
```

`0xf75c08a3` is the length word of this phone's NVRAM (8848 bytes).

| The run stops with | Meaning |
| --- | --- |
| `no firmware in this boot image` | The image was packaged without `--wifi-firmware`/`--wifi-nvram`, or the block failed its check; the `firmware:` line at the start of the run and at boot says which. Nothing was reset. |
| `the ARM core did not leave reset halted` | The CR4's wrapper did not follow the reset sequence. |
| `the link dropped in the chip's watchdog reset` / `the endpoint did not come back ...` | The backplane reset took the PCIe side with it. The line before shows the link state or the ID read. |
| `the RAM does not fit BAR2` / `firmware and NVRAM do not fit the RAM` | Sizes are in the `ARM halted` line. Nothing was written. |
| last line is `first BAR2 access...` (not printed), then a restart | The first read through BAR2 hung the bus. |
| `the firmware did not read back from the chip's RAM` | Writes through BAR2 do not stick: the line before gives the count and the first address. |
| `FIRMWARE NOT UP after 5000 ms: ...`, then `boot 1: ...; powering the chip off for one more try` | The firmware was started and did not write its marker. The line shows the ARM's control and reset state, the chip's clock and PMU status, the first word of RAM, the vector and the last word. `ioctl 0x1 reset 0x0` with the image in place means the ARM runs and the firmware stops on its own (NVRAM, seed, or a trap). After the second try the result is `the firmware did not come up`. |
| `the link dropped while the firmware started` | The firmware took the link down; seen in the link state, nothing was read over it. |
| `the firmware wrote an address outside its RAM` | The last word changed, but not to a pointer into RAM: probably a trap code. |
| `the firmware speaks an IPC version outside 5..7` | The flags line shows the version. |

### The firmware's way into the kernel

Broadcom's files are never committed (`.gitignore`) and are not in the
kernel. `scripts/package-boot.py --wifi-firmware FILE.bin --wifi-nvram
FILE.txt` appends one block after the kernel in the BOOT image
(`common/boot/b2l_wifi_fw.h`: magic, sizes, CRC-32, firmware, NVRAM), the
loader copies it below `top_of_kernel_data` and names it in `/chosen`
`b2l,wifi-firmware`, and `B2LWifi.cpp` checks and copies it when the kernel
starts (`B2L WIFI: firmware: 1297036 bytes, NVRAM 8848 bytes, checksum ok`).
This follows the route of the Wi-Fi address (`--wifi-mac-file`) and of the
native cache rather than a file on the iOS root, so a new firmware or NVRAM
needs a new boot image and nothing on the card's root. An image without the
block boots as before.

The NVRAM text is converted at packaging time the way `brcmfmac` does it:
comment and blank lines dropped, values cut at a `#`, entries ended by NUL,
NUL padding to a multiple of four (at least one), then a word with the count
of 32-bit words and its complement. The address in `--wifi-mac-file` is not
added to the NVRAM (this phone's file has no `macaddr`, and Linux adds none);
M3 sets it through the firmware.

The regulatory blob (`.clm_blob`) is packaged with `--wifi-clm` and
downloaded by stage 6.

### What the run on the phone settled, and what it did not

Confirmed by `wifi 4` and `wifi 5`: the root port's second viewport and the
memory window; the first reads through BAR0 and BAR2; the core table (an
ARM CR4, RAM base `0x170000`); the chip's watchdog reset leaving the link and
the configuration space usable; and the firmware coming up (350 ms) with the
controller's interrupt sources masked and nothing polled.

Not exercised yet: the second try of stage 5 from a full power cycle (the
firmware came up on the first), and with it powering the chip down and up
again within one boot after the firmware has run.

## Milestones 3 and 4: rings, commands, scan, join, frames

What goes into which message and which firmware command is used follows
Linux's `brcmfmac` (`msgbuf.c`, `pcie.c`, `cfg80211.c`, `common.c`) with the
BCM4375 changes of this phone's postmarketOS port; the code is written for
this repository.

### Stage 6: `adb shell wifi 6`

Stage 5, then:

1. **DMA memory.** One region of 2 MiB, physically contiguous, below 4 GiB,
   allocated with the first stage 6 (not at boot: ADB's own low memory comes
   first). It is mapped uncached and only touched with aligned 32-bit
   accesses. All rings and buffers live in it; the chip is given bus
   addresses equal to physical addresses (Linux uses no translation and no
   SysMMU on this link).
2. **Ring info** from the shared structure: the firmware's ring table and
   its four index arrays. Index stride 4 unless the firmware flags 2-byte
   indices. The indices in the chip's RAM are used, read and written as
   16-bit values.
3. **Host capabilities** at shared `+84` as bcmdhd announces them for this
   chip (IPC version, host-ready, no out-of-band device wake, extended trap
   data with a 4 KiB buffer at `+88`, no trap on unsupported requests): the
   postmarketOS port found that the firmware delivers no tx or rx
   completions without. No rev-5 ring-update buffer.
4. **Five rings**, bcmdhd's depths: control submit 64 x 40 bytes, rx post
   512 x 32, control complete 64 x 24, tx complete 1024 x 24, rx complete
   512 x 40. Scratch buffer of 8 bytes.
5. BAR0's window on the PCIe core (`0x18003000`) from now on. No interrupt
   source is enabled; a thread polls every millisecond instead: link state,
   the core's interrupt status (acknowledged), the three completion rings.
6. 8 ioctl-answer buffers, 8 event buffers, 511 rx buffers posted; the
   host-ready doorbell (`+0xA24`), then the ordinary doorbell (`+0xA20`).
7. **Station set-up** by firmware commands: `cur_etheraddr` (the chip's
   address is logged; the address from the boot image, if there is one, is
   set), `clmload` (the regulatory blob in 1400-byte chunks), `ver`,
   `clmver`, `scan_ver`, `mpc`, `event_msgs`, scan times, `country`
   (`b2l_wifi_cc`, default `PL`), infrastructure mode, interface up, power
   save off.

A good run adds to stage 5:

```
B2L WIFI: DMA region: 2 MiB, contiguous, below 4 GiB, bus address 0x........
B2L WIFI: msgbuf: ring info at 0x2ae514: ring memory 0x..., indices h2d w 0x... r 0x..., d2h w 0x... r 0x..., stride 4; max .. flow, .. submit, .. complete rings
B2L WIFI: msgbuf: host capabilities 0x00821407; five rings and .... KiB of buffers at bus address 0x...; 511 rx buffers, rx data offset .
B2L WIFI: msgbuf: 8 + 8 + 511 buffers posted, host-ready and doorbell written (interrupt status was 0x.)
B2L WIFI: chip MAC address ..:..:..:..:..:..
B2L WIFI: MAC address from the boot image set: ..:..:..:..:..:.. (0)
B2L WIFI: regulatory blob: 29012 bytes downloaded
B2L WIFI: firmware: wl0: ... version 18.41.117 ...
B2L WIFI: regulatory data: ...
B2L WIFI: country PL asked (0); the firmware reports PL  revision ..
B2L WIFI: interface up; scan parameters version .; .. events so far
B2L WIFI: result: ok: ready for wifi scan; MAC ..; .. commands, .. events
```

| The run stops with | Meaning |
| --- | --- |
| `no memory for the rings` | 2 MiB contiguous below 4 GiB were not to be had. The firmware keeps running. |
| `the shared structure changed` / `...does not describe rings` / `the ring info points outside the chip's RAM` | What the firmware published is not what stage 5 read, or not usable; the `msgbuf:` line before shows the values. Nothing was written. |
| `the BAR0 window register did not take the PCIe core` | Configuration register `0x80`. |
| `the firmware did not answer the first command`, after `first command (cur_etheraddr) failed: -1003` | The rings do not work. The `msgbuf: ring ...` lines show our indices and the chip's. `ctrl-submit ... in the chip w 17 r 0`: the firmware never looked (doorbell, host-ready, host capabilities). `r 17` with `ctrl-complete ... w 0`: it read our messages (DMA from host memory works) and did not answer. `ctrl-complete in the chip w` above ours: it answered and its DMA into our memory did not arrive. The firmware console follows. |
| `the regulatory blob was not accepted` | `clmload failed at byte ...` gives the firmware's error code. |
| `the event mask could not be read/set`, `the firmware did not bring the interface up` | The line before has the firmware's error code. |
| `msgbuf: LINK DOWN`, `...interrupt register reads all ones`, `FIRMWARE HALTED` | From the poll at any time later: the chip is not touched any more; `wifi 6` starts over from a power cycle. |

### Commands after stage 6

| Command | What it does |
| --- | --- |
| `wifi scan` | One active scan of all channels (`escan`, request version 1 or 2 as the firmware says). Up to 12 s. Table: BSSID, channel, signal, security (from the RSN and WPA elements), SSID; strongest first. |
| `wifi join SSID [PASSPHRASE]` | **Fails on this phone's firmware for WPA2 (no supplicant in it, see the status above); the description is of what the code asks for.** SSID in double quotes if it has spaces; everything after the following space is the passphrase. WPA2-PSK: `wsec` 4, `wpa_auth` 0x80, `sup_wpa` 1, the RSN element, and the PMK (PBKDF2-HMAC-SHA1 of passphrase and SSID, computed here) through `SET_WSEC_PMK`, as Linux does; the firmware's supplicant does the handshake. WPA3-SAE (only if the last scan showed the network without WPA2): `wpa_auth` 0x40000, `auth` 3, `mfp` 2, the password through `sae_password`. Without a passphrase: open. Then `SET_SSID` and up to 15 s for the events. On success the transmit flow ring is created. |
| `wifi leave` | Flow ring deleted, disassociation. |
| `wifi status` | State, BSSID, signal, addresses, ring indices, counters. |
| `wifi netif` | Attaches the `en0` interface (once per boot) and reports its counters. `b2l_wifi_netif=1` attaches it at the end of stage 6. |
| `wifi ip A.B.C.D/LEN GATEWAY [DNS]` | Address for the driver's own end point and, through `en0` (attached if need be), for the kernel's stack: address and netmask by `SIOCAIFADDR`, default route by `rtrequest`. The DNS server is only noted: the kernel has no resolver. |
| `wifi ping A.B.C.D [COUNT]` | From the driver's own end point: ARP for the target or the gateway, then echo requests of 32 bytes, 1 s each. Does not need `en0`. |
| `wifi answer 0\|1` | Whether the driver itself answers ARP and echo requests for its address. On until `wifi ip` hands the address to the stack; `wifi answer 1` forces it back on. |
| `wifi console [BYTES]` | The tail of the firmware's own console. |
| `wifi get IOVAR` | One firmware variable, as hex and text. |

The passphrase is never logged (`join "SSID" with a passphrase (not
shown)`), is wiped from the ADB command line and from the driver's buffers
once the firmware has the key, and is not stored. `tests/test_wl.py` checks
that it does not appear in any log line of a join, successful or not.

Lines of a good run. The scan lines are as seen on the phone; those from
`join` on are what the model of the firmware in the test produces:

```
B2L WIFI: scan finished with status 0: N networks (M result events)
B2L WIFI:   aa:bb:cc:dd:ee:ff  ch   6   -48 dBm  WPA2-PSK      Name
B2L WIFI: join "Name" with a passphrase (not shown)
B2L WIFI: join: WPA2-PSK, firmware supplicant, network seen in the last scan as WPA2-PSK
B2L WIFI: event LINK (16) status 0 reason 0 flags 0x1 from ...
B2L WIFI: event SET_SSID (0) status 0 ...
B2L WIFI: event PSK_SUP (46) status 6 ...
B2L WIFI: joined: BSSID ..., keys installed
B2L WIFI: flow ring 2 for transmit: created
B2L WIFI: ip: 192.0.2.10/24 gateway 192.0.2.1: set on en0; the kernel's stack owns it (error 0, default route error 0)
B2L WIFI: ping: 192.0.2.1 is at ..:..:..:..:..:..
B2L WIFI: ping: reply 1 from 192.0.2.1 after N ms
B2L WIFI: ping: 3 of 3 answered; tx 4 done 4 failed 0, rx ..
```

| Line | Meaning |
| --- | --- |
| `scan not started: -N` | The firmware refused `escan`: -2 points at the request's layout (version 1 or 2), -4 the interface is not up, -16 busy. |
| `scan: no end within 12000 ms; 0 result events` | The command was accepted and no event arrived: the event mask or the event buffers. |
| `join: security settings refused: -N` | One of `auth`, `wsec`, `wpa_auth`, `sup_wpa`, the PMK or `sae_password`; -23 means the firmware has no such variable (no built-in supplicant, or no SAE). |
| `join failed: event SET_SSID status 3` | No such network in range (or it refused us before association). |
| `join failed: event PSK_SUP status N ... (the handshake: most often a wrong passphrase)` | Associated, the 4-way handshake failed. |
| `join: nothing decisive within 15000 ms: link 1, associated 1, keys 0` | Associated, and the firmware's supplicant never reported: `sup_wpa` or the PMK did not take. |
| `joined, but the firmware gave no transmit ring` | `flow ring create` refused or unanswered; see the `msgbuf:` line. |
| `ping: no ARP answer from ... ; tx N done N failed N, rx N` | `done` below `tx`: the firmware does not complete our frames (flow ring). `failed` up: sent and not acknowledged on the air. `rx 0`: nothing comes in at all (rx buffers, host capabilities). |
| `ip: ... NOT set on en0 ... (error N ...)` | The kernel's stack refused the address (errno N); the driver's own end point still answers ARP and echo for it, so the phone can be pinged. |

### What is where

- `common/wifi/b2l_msgbuf.h`: rings, buffers, ioctl, flow ring, transmit,
  the poll. `b2l_wl.h`: commands, events, scan, join, PBKDF2, the small
  IPv4 end point. Both free of kernel types.
- `iokit/Kernel/arm/B2LWifi.cpp`: DMA region, lock, poll thread, ADB
  commands. One lock serializes commands, the poll and frames from the
  stack; a command holds it for as long as it waits (a join up to 15 s).
- `bsd/dev/b2l_wifi_netif.c`: `en0`, an Ethernet-family `ifnet`
  (`ifnet_allocate_extended` with the Ethernet demux and framer). Frames
  from the stack are copied into the driver; received frames are copied
  into mbufs. Carrier follows "joined and keys installed".
- The regulatory blob travels in the boot image behind the firmware
  (`--wifi-clm`, `common/boot/b2l_wifi_fw.h`), inside the block's firmware
  bytes so that the block keeps the shape older readers know.

### Verified on hardware, and not

Verified by `wifi 6` and `wifi scan`: DMA by the chip into and out of host
memory through this root port, with no inbound window programmed (as under
Linux); the ring set-up and the host capabilities, as far as control
messages and events go; the command and event layouts used up to the scan
(35 commands, scan request version 2, the 27-byte event mask, country `PL`
revision 0).

Not verified:

1. Joining. WPA2 as written here cannot work: the firmware refuses `sup_wpa`
   and `wpa_ie` (-23). WPA3-SAE (only chosen for WPA3-only networks) and open
   networks are untried.
2. Data frames: the flow ring, and whether rx and tx completions arrive with
   these host capabilities.
3. `en0`: that iOS accepts an interface of this kind at this point of its
   life, that `configd` adopts it (DHCP), and what user space makes of a
   default route it did not set. Attaching is an explicit command for that
   reason. `wifi ip` and `wifi ping` are untried for the same reason: they
   need a joined network.
4. Throughput and latency with a 1 ms poll and uncached buffers; nothing is
   tuned.

## Next milestones

| | Work | Size |
| --- | --- | --- |
| M5 | The WPA2 4-way and group-key handshake on the host: EAPOL frames through the event and data path, the PTK from the PMK (PRF-SHA1), AES key unwrap for the group key, keys to the firmware with `wsec_key`; `sup_wpa` and `wpa_ie` are no longer sent. Then `en0`, `wifi ip` and `wifi ping` on a joined network. | M |
| M6 | The chip's interrupt in place of the poll, more than one flow ring (priorities), reconnect and roaming events passed on, DHCP (by `configd` if it adopts `en0`, which needs IONetworkingFamily's registry shape, else a small client here), DNS for user space, a place to keep networks. | L |

The three firmware files are never committed. They are the ones the
postmarketOS port already extracts from this phone
(`brcmfmac4375-pcie.samsung-beyond2lte.bin`, `.txt`, `.clm_blob`). All three
travel in the boot image (see milestones 2 and 3).

## Hardware

- **Chip.** Broadcom BCM4375, FullMAC, on PCIe. The beyond2lte defconfig sets
  `CONFIG_BCM4375`, `CONFIG_BCMDHD_PCIE`, `CONFIG_BCMDHD_OOB_HOST_WAKE` and
  `CONFIG_PCI_EXYNOS`.
- **Controller.** `pcie_0`, the "GEN2" controller, one lane, `max-link-speed =
  GEN1`, in `arch/arm64/boot/dts/exynos/exynos9820.dts`. The GEN3 controller at
  `0x13120000` belongs to the 5G modem and is disabled on this board.

| Block | Address |
| --- | --- |
| ELBI | `0x13ED0000` |
| PHY | `0x13EF0000` |
| PHY PCS | `0x13EE0000` |
| DBI | `0x13F00000` |
| I/A sequencer | `0x13EC0000` |
| Address translation | DBI `+0x900` (viewport) |
| Config space | `0x14FFE000`, 8 KiB |
| Memory window | `0x14000000`, 16 MiB, non-prefetchable |
| PCIe SysMMU | `0x13C20000` (not used) |
| Sysreg | `0x13C11044`, `0x13C11050` |
| Clock gates | `CMU_FSYS1 0x13C02000`..`0x2048`, `CMU_TOP 0x1A242078` |
| PHY isolation | PMU `0x1586071C` bit 0 |

- **Board overlay** (`exynos9820-beyond2lte_common.dtsi`):
  - `ep-device-type = EP_BCM_WIFI`, `use-sysmmu`, `use-cache-coherency`.
  - Legacy interrupt, `use-msi = "false"`.
  - Pins: CLKREQ, PERST `gpf2-2`, PCIE_WAKE.
  - `samsung,brcm-wlan`: WLAN_REG_ON `gpg0-5` (PERIC0), HOST_WAKE `gpa0-7`;
    PCIe WAKE# is `gpa3-2`, CLKREQ# `gpf2-0`.
  - No regulator is listed, so the supply is probably always on from the PMIC.
- **Power-up order** (`dhd_wlan_init_gpio` in `dhd_custom_exynos.c`):
  1. Raise REG_ON.
  2. `exynos_pcie_pm_resume(0)`: PHY, 100 MHz reference clock from a SoC PLL,
     LTSSM.
  3. Release PERST.

## Linux sources worth reading

- `drivers/pci/dwc/pcie-exynos-host-v0.c` (3,210 lines), the controller.
- `pci-exynos9820_cal.c` (425 lines): the PHY and PCS register write tables.
  No PHY firmware is needed.
- Also `pcie-designware*.c`, `drivers/phy/samsung/phy-exynos-pcie.c` and
  `drivers/iommu/exynos-pcie-iommu.c`.
- `drivers/net/wireless/broadcom/bcmdhd_101_16`: Samsung's driver, 318k lines.
  Too big to port.
- Upstream `brcmfmac`: about 34.5k lines. Its PCIe and message-buffer core is
  about 4.3k lines (`pcie.c`, `msgbuf.c`, `commonring.c`, `flowring.c`) and is
  the protocol reference to follow. The postmarketOS port's tree has the
  BCM4375 ID and the fixes this firmware needs.

## Firmware files

From `/vendor/etc/wifi/` on stock Android. None of these are in the repo; they
would have to be copied from the phone's own vendor partition.

| File | Purpose |
| --- | --- |
| `bcmdhd_sta.bin` + revision suffix (`_b0` / `_b1`) | Chip firmware |
| `nvram_net.txt` + module suffix (e.g. `_CS01_semco_b1`) | Board settings; the module suffix comes from the chip's OTP (`bcm4375_naming_table` in `dhd_custom_cis.c`) |
| `bcmdhd_clm.blob` | Regulatory database |

## iOS side

- **Apple's WiFi stack is closed.** iOS 26 uses Apple's AppleBCMWLAN drivers
  and a Skywalk-based IO80211 family; neither is in open-source XNU.
- **The native settings screen is out of reach.** It would mean
  reverse-engineering IO80211 and the Apple80211 calls for iOS 26.
  AirportItlwm, the macOS precedent, only works because it subclasses Apple's
  real IO80211Family binary; iOS has none to subclass. Expect months.
- **The workable route is to show up as Ethernet**, as plain `itlwm` does on
  macOS:
  - Create a network interface (`ifnet_allocate_extended`). WPA2 has to be
    done by the host: this phone's firmware has no supplicant (`sup_wpa` is
    refused).
  - configd discovers interfaces through IOKit objects of class
    `kIONetworkInterfaceClass` (`Plugins/InterfaceNamer/ifnamer.c`). That
    needs IONetworkingFamily (open source, `IONetworkingFamily-188`) or an
    imitation of its registry entry.
  - USB Ethernet on the iPad suggests iOS then creates a service and runs DHCP;
    unverified on iOS 26.
  - Fallback: a static address, route and DNS set from the bootstrap helper.
  - Choosing the network (SSID and password) would need our own small tool.

## Stages and estimates

| Stage | Hours | Main risks |
| --- | --- | --- |
| a. PCIe link up, read the BCM4375's identity | 8–16 | Clocks or power domain left off by the bootloader, reference clock, SysMMU faults on DMA |
| b. Firmware download to `WLC_UP` | 16–40 | NVRAM selection from OTP, DMA coherency, firmware traps with no console |
| c. Scan and WPA2 association | 8–16 | Regulatory database and country code |
| d. Ethernet interface and DHCP | 8–20 | Getting configd to adopt the interface |
| e. Native iOS WiFi UI | months | Closed IO80211 and Apple80211 |

Stages a–d are roughly 40–90 hours. The test-plan harness
([build 0150](build-0150.md)) and the watchdog ([build 0149](build-0149.md))
make each stage testable without anyone at the phone.
