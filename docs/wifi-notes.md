# WiFi: notes for later

Status: research only, nothing implemented. Gathered 2026-11-12 from the
LineageOS 4.14 kernel for this device
(`github.com/LineageOS/android_kernel_samsung_exynos9820`, branch
`lineage-23.2`) and public macOS Intel WiFi projects. Verify every address on
hardware before use.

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
| iATU | `0x13EC0000` |
| Config space | `0x14FFE000`, 8 KiB |
| Memory window | `0x14000000`, 16 MiB, non-prefetchable |
| PCIe SysMMU | `0x13C20000` |
| Sysreg | `0x13C11044` |

- **Board overlay** (`exynos9820-beyond2lte_common.dtsi`):
  - `ep-device-type = EP_BCM_WIFI`, `use-sysmmu`, `use-cache-coherency`.
  - Legacy interrupt, `use-msi = "false"`.
  - Pins: CLKREQ, PERST `gpf2-2`, PCIE_WAKE.
  - `samsung,brcm-wlan`: WLAN_REG_ON `gpg0-5`, HOST_WAKE `gpa0-7`.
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
  the protocol reference to follow. It has no BCM4375 ID.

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
