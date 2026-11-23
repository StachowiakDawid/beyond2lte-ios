# WiFi: notes and the first milestone

Status: the PCIe link bring-up and the read of the BCM4375's configuration
space are implemented (`common/wifi/b2l_pcie.h`, `B2LWifi.cpp`) and pass
against a model of the hardware (`tests/test_pcie.py`). **Not yet run on the
phone.** No firmware is loaded and there is no network interface.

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
| 3 | As 2, link left up. Once per boot. |

`B2L_WIFI_DEFAULT_STAGE` in `B2LWifi.cpp` is the compile-time switch. A run
takes about half a second, whether or not the link trains, and logs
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

Unverified on hardware, in the order they are met:

1. Bit 21 of a `CLK_CON_GAT` register runs the clock (true while the CMU is in
   manual mode, which nothing in this kernel changes). The run stops before
   touching the controller if a gate does not read back as on.
2. The controller, PHY and DBI answer once their gates are on and the PHY is
   out of isolation. If one does not, the access hangs the bus and the
   watchdog restarts the phone; the last `B2L WIFI:` line in the SD log says
   where.
3. The reference clock: the muxes (`CMU_TOP +0x1070`, `CMU_FSYS1 +0x140`) are
   left as the bootloader set them, as Linux leaves them. Their values are
   logged; compare with postmarketOS if the link stops in detect or polling.

After a restart nothing of this remains: the SoC reset returns every register
and pin to its default, which also unpowers the chip.

## Next milestones

| | Work | Size |
| --- | --- | --- |
| M2 | Memory window and BAR addresses; chip bring-up over BAR0 (backplane cores, reset, PMU); firmware and NVRAM into the chip's RAM over BAR2; wait for the shared structure. The Linux port's notes apply: IPC revision 7, a 5 s boot window that a cold chip sometimes misses (retry). | M–L |
| M3 | Message rings (control submit/complete, with DMA below 4 GiB and a 1 ms poll in place of the interrupt); iovars: version, MAC address, CLM download. | L |
| M4 | Scan, join with the firmware's own WPA2 supplicant, flow rings, an Ethernet-family `ifnet`; SSID and passphrase from `adb shell wifi join`. DHCP by configd if it adopts the interface (needs IONetworkingFamily or its registry shape), else a static setup. | L–XL |

The three firmware files are never committed. They are the ones the
postmarketOS port already extracts from this phone
(`brcmfmac4375-pcie.samsung-beyond2lte.bin`, `.txt`, `.clm_blob`); the plan
is to read them at run time from a directory on the iOS root.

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
  - Create a network interface (`ifnet_allocate_extended`) and let the
    firmware's own supplicant handle WPA2 (`sup_wpa=1`).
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
