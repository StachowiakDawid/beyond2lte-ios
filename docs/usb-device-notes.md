# USB 2.0 HS device (gadget) bring-up on Exynos 9820 (beyond2lte): hardware notes

Goal: a bare-MMIO DWC3 device-mode driver inside XNU so a host can enumerate the phone and later run ADB.
Sources: Samsung 4.14 kernel (`LineageOS/android_kernel_samsung_exynos9820`, branch `lineage-23.2`), the local DT dumps
`out/firmware/beyond2lte-uefi/dtb-analiz/exynos9820-base.dts` and `beyond2lte-rev17.dts`, and AOSP adb (`LineageOS/android_packages_modules_adb`).
Line numbers below are for those files as fetched on 2026-11-13.

Abbreviations: `USBCON` = the Samsung PHY/link wrapper ("phy@10B00000" reg[0]), `PMU` = 0x15860000, `CMU_FSYS0A` = 0x10A00000, `CMU_TOP` = 0x1A240000.

---

## 1. Device tree

### 1.1 DWC3 (`exynos9820-base.dts` lines 9122-9153)

```
usb@10C00000 {                       // glue: "samsung,exynos-dwusb"
    clocks = <&clock 0x11d &clock 0x120>;  clock-names = "aclk", "sclk";
    reg = <0x0 0x10c00000 0x10000>;
    samsung,power-domain = <&pd_fsys0a>;   // phandle 0x34 -> pd-fsys0a@15862200
    dwc3 {                           // "synopsys,dwc3"
        reg = <0x0 0x10c00000 0x10000>;
        interrupts = <GIC_SPI 0xf1 IRQ_TYPE_NONE>;   // SPI 241 -> GIC INTID 273
        tx-fifo-resize = <0>; adj-sof-accuracy = <0>;  (board overrides to 1)
        is_not_vbus_pad = <1>; enable_sprs_transfer = <1>;
        phys = <&usbdrd_phy0 0 &usbdrd_phy0 1>; phy-names = "usb2-phy", "usb3-phy";
        xhci_l2_support = <1>; usb_audio_offloading = <1>;
        ldos = <3>; ldo_number = <10 11 12>; usb-pm-qos-int = <400000>;
    };
};
```

Board overlay (`beyond2lte-rev17.dts` fragment@69, lines 5165-5183) adds to the dwc3 node:
`dr_mode = "otg"`, `maximum-speed = "super-speed-plus"`, `snps,quirk-frame-length-adjustment = <0x20>`,
`snps,u1u2_exitfail_quirk`, `snps,ux_exit_in_px_quirk`, `snps,elastic_buf_mode_quirk`, `snps,usb3_lpm_capable`,
`snps,has-lpm-erratum`, `snps,lpm-nyet-threshold = <0>`, `adj-sof-accuracy = <1>`, `snps,dis-u2-freeclk-exists-quirk`.
fragment@68 sets the glue `status = "okay"`.

Not present: `snps,dis_u2_susphy_quirk`, `snps,dis_enblslpm_quirk`, `phy_type` / `snps,hsphy_interface` (so the Linux driver keeps the
hardware default PHYIF/USBTRDTIM in GUSB2PHYCFG), `dma-coherent`, iommus (no SysMMU in front of USB).
`usb_host_device_timeout` does not appear in this DT.

Clock IDs (`include/dt-bindings/clock/exynos9820.h` lines 194-203): 0x11d = 285 = `GATE_USB31DRD_SLV_LINK`, 0x120 = 288 = `USB31DRD`,
0x01 = `OSCCLK` (26 MHz, `oscclk` clock-frequency 0x18cba80 in rev17 line ~1352).

### 1.2 USB PHY (`exynos9820-base.dts` lines 9155-9190)

```
phy@10B00000 { compatible = "samsung,exynos-usbdrd-phy";
    reg = <0 0x10b00000 0x200>,    // [0] USBCON: link/UTMI/HS-PHY control (registers in section 3)
          <0 0x10ae0000 0x2800>,   // [1] USB/DP combo PHY (Gen2) PMA (SS only)
          <0 0x10af0000 0x800>;    // [2] combo PHY PCS (SS only)
    interrupts = <SPI 0xf5>, <SPI 0xf6>;   // 245 "phydrd-wakeup" (ReWA), 246 "phydrd-conn"
    clocks = <OSCCLK>, <GATE_USB31DRD_SLV_LINK>; clock-names = "ext_xtal", "aclk";
    samsung,pmu-syscon = <&pmu_system_controller>;   // 0x15860000
    pmu_mask = <0>;  pmu_offset = <0x72c>;  pmu_offset_dp = <0x704>;
    phy_version = <0x301>;  sub_phy_version = <0x400>;  has_combo_phy = <1>; has_other_phy = <0>;
    phyclk_mux = "none"; phy_refclk = "ext_xtal"; ip_type = <0>;
    phy_refsel_clockcore = <1>; (other refsel = 0)
    use_io_for_ovc = <0>; common_block_disable = <1>; is_not_vbus_pad = <1>; used_phy_port = <0>;
}
```

Board overlay fragment@70 (rev17 lines 5185-5195): `status = "okay"`, pinctrl `gpg0-4` input (Type-C orientation, only matters for SS),
`phy,gpio_phy_port`, `hs_tune_param = <&hs_tune>`, `ss_tune_param = <&ss_tune>`.

HS tune table (rev17 lines 1357-1392). `tune_value = <device host>`; index 0 = device (`USBPHY_MODE_DEV = 0`, `phy-samsung-usb-cal.h` line 58):

| name | device | host | HSP_TUNE (USBCON+0x58) field |
|---|---|---|---|
| tx_pre_emp | 3 | 3 | TXPREEMPA [19:18] |
| tx_vref | 0xC | 0xC | TXVREF [31:28] |
| rx_sqrx | 3 | 5 | SQRX [10:8] |
| utmi_clk | 1 | 1 | (not a register field; ignored by v3p1_tune) |
| compdis | 7 | 7 | COMPDIS [2:0] |
| tx_res | 3 | 1 | TXRES [22:21] |

(The `hs_tune` node itself is `status = "disabled"` but the driver parses it through the `hs_tune_param` phandle anyway, `phy-exynos-usbdrd.c` 1069-1078.)

### 1.3 PMU / power domain / PMIC

* PMU syscon `system-controller@15860000` (base dts 5988-5993).
* PHY isolation: PMU + 0x72C (`USB` HS/link PHY) and PMU + 0x704 (`USBDP` combo PHY). Mask = BIT(pmu_mask) = BIT(0)
  (`phy-exynos-usbdrd.c` probe ~1897-1935: `pmu_mask = (u32)BIT(pmu_mask)`).
  Semantics (`exynos_usbdrd_utmi_phy_isol`, line 408): `power_on` calls `phy_isol(inst, 0, mask)` -> writes `mask`, i.e.
  **bit0 = 1 = PHY powered / isolation released**, bit0 = 0 = isolated. No TCXO_BUF property in this DT.
* Power domain `pd-fsys0a@15862200` (base dts 4065-4073), `cal_id 0xb138000e`. PMUCAL sequence
  (`cal-if/exynos9820/flexpmu_cal_local_exynos9820.h` 1064-1100):
  * ON: `PMU+0x2200 (FSYS0A_CONFIGURATION) bit0 = 1`, wait `PMU+0x2204 (FSYS0A_STATUS) bit0 == 1`.
  * OFF: bit0 = 0, wait status 0.
  * Registers lost on PD off and restored by Linux (save list 1069-1091): CMU_FSYS0A `PLL_CON0_MUX_CLKCMU_FSYS0A_{BUS,USB31DRD,USBDP_DEBUG}_USER`
    (0x10A00100 / 0x10A00120 / 0x10A00140), QCH_CON regs 0x10A03000-0x10A03030, `CONTROLLER_OPTION` 0x10A00800, `SYSREG_FSYS0 0x13020104`.
* PMIC rails: phy driver gets `m_vdd_ldo10/11/12` (S2MPS19 "M" PMIC; rev17 lines 5479-5510):
  LDO10M 0.70-1.10 V, LDO11M 1.60-1.95 V, LDO12M 1.70-3.35 V (3.3 V HS-PHY analog). All three are `regulator-boot-on`.
  Linux turns them on in `phy_conn(1)` before core init and off on cable removal (`exynos_usbdrd_phy_conn`, line ~1498).
  The PMIC is reached only through ACPM IPC/SPEEDY (`acpm-ipc-channel = 2`, speedy@15970000), so from XNU we should rely on them
  being left on by S-Boot.

---

## 2. Clocks and power before touching DWC3

What Linux actually does (`dwc3-exynos.c` probe 486-594, runtime_resume 633; `phy-exynos-usbdrd.c` utmi_init 1242):

1. genpd powers `pd-fsys0a` (runtime PM of the glue device).
2. `clk_enable(aclk = GATE_USB31DRD_SLV_LINK)` and `clk_enable(sclk = USB31DRD)`.
   * `GATE_USB31DRD_*` are `HWACG_VCLK` Q-channel clocks (`clk-exynos9820.c` 191-195). `cal_vclk_enable()` (`clk/samsung/composite.c` 1369-1376)
     **returns 0 without touching hardware** for `VCLK_GATE` clocks lacking `VCLK_QCH_DIS`, so these are pure HW auto-gated (Q-channel) clocks.
   * `USB31DRD` (`clk-exynos9820.c` 526) is a VCLK on `MUX_CLKCMU_FSYS0A_USB31DRD_USER`; enabling it sets that user-mux to the CMU input.
3. The phy's `ext_xtal` (OSCCLK 26 MHz) is only used to compute FSEL; for phy_version 0x3xx (combo PHY) `set_refclk` is skipped
   (`exynos_usbdrd_utmi_set_refclk`, line ~490: "PHYCLKRST setting isn't required in Combo PHY"). **No reference-clock register
   programming is needed for the HS PHY.** `phy_refsel_*` are parsed but not used by the v3p1 CAL.

Register map (from `cal-if/exynos9820/cmucal-sfr.c`; CMU_FSYS0A block 0x10A00000 size 0x8000, CMU_TOP/CMU_CMU 0x1A240000):

| Address | Name | Notes |
|---|---|---|
| 0x10A00100 | PLL_CON0_MUX_CLKCMU_FSYS0A_BUS_USER | bit4 MUX_SEL (1 = CMU clock, 0 = OSCCLK), bit7 BUSY |
| 0x10A00120 | PLL_CON0_MUX_CLKCMU_FSYS0A_USB31DRD_USER | bit4 MUX_SEL, bit7 BUSY ("sclk", feeds `USB31DRD_REF_CLK_40`) |
| 0x10A00108 / 0x10A00128 | PLL_CON2_... | bit28 ENABLE_AUTOMATIC_CLKGATING |
| 0x10A03000 | DMYQCH_CON_USB31DRD_QCH_REF | bit0 ENABLE, bit1 CLOCK_REQ, bit2 IGNORE_FORCE_PM_EN |
| 0x10A03014 / 0x10A03018 | QCH_CON_LHM_AXI_P_USB / LHS_AXI_D_USB | same layout |
| 0x10A03020 / 28 / 2C / 30 | QCH_CON_USB31DRD_QCH_APB / PCS / SLV_CTRL / SLV_LINK | same layout |
| 0x10A02008..0x10A02030 | CLK_CON_GAT_GOUT_BLK_FSYS0A_UID_USB31DRD_* / LH* | bit21 CG_VAL, bit20 MANUAL, bit28 auto-gating |
| 0x1A241050 / 0x1A241054 | CLK_CON_MUX_MUX_CLKCMU_FSYS0A_BUS / _USB31DRD | CMU_TOP source mux |
| 0x1A241844 / 0x1A241848 | CLK_CON_DIV_CLKCMU_FSYS0A_BUS / _USB31DRD | divider [3:0] |
| 0x1A242060 / 0x1A242064 | CLK_CON_GAT_GATE_CLKCMU_FSYS0A_BUS / _USB31DRD | CMU_TOP gate |

Recommended XNU sequence (nothing here is done by Linux explicitly except the PD and the USB31DRD user mux; the rest is defensive):

1. Read `PMU+0x2204`. If bit0 == 0: write `PMU+0x2200 |= 1`, poll `0x2204 bit0 == 1`, then set bit4 in 0x10A00100 and 0x10A00120 (and poll bit7 clear).
2. Even if the PD is already on, make sure 0x10A00120 bit4 = 1 (USB31DRD user mux = CMU).
3. Optionally force Q-channel clocks on while debugging: for each QCH_CON above write ENABLE=0, CLOCK_REQ=1 (bit1).
4. Sanity check: read DWC3 `GSNPSID` (0x10C0C120). Expect 0x3331xxxx (DWC_usb31). A bus hang or SError here means the PD/clock is off.

Does the bootloader leave them on? Unknown/unverified. S-Boot contains a USB download (Odin) stack that uses this controller, and the LDOs are
`regulator-boot-on`, so the domain is probably powered, but there is no guarantee that S-Boot (or our UEFI) did not power it down or isolate it
before handing off. The first step should be a read-only dump of `PMU+0x2204`, `PMU+0x72C`, `PMU+0x704`, `0x10A00120`, USBCON 0x00-0x60, and
`GSNPSID`.

---

## 3. Samsung USB PHY CAL init (HS path)

Driver stack: `phy-exynos-usbdrd.c` (glue) -> `phy-exynos-usb3p1.c` (USBCON/HS CAL, `phy_version` 0x301) + `phy-exynos-usbdp-gen2.c`
(combo SS PHY, `sub_phy_version` 0x400). Version decoding (`phy-samsung-usb-cal.h` 34-55): 0x301 -> major `EXYNOS_USBCON_VER_03_0_0`,
minor 1, `SS_CAP` bit (0x10) clear, so `ss_only_cap = 0` and the "minor >= 1" reset bits are used.

### 3.1 USBCON register map (`phy-exynos-usb3p1-reg.h`, base 0x10B00000)

| Off | Name | Bits used |
|---|---|---|
| 0x00 | CTRL_VER | read-only version |
| 0x04 | LINK_CTRL | 18 PIPE3_FORCE_RX_ELEC_IDLE, 17 PIPE3_FORCE_PHY_STATUS, 16 PIPE3_FORCE_EN, 13 DIS_QACT_BUSPEND, 12 DIS_QACT_LINKGATE, 11 DIS_QACT_ID0, 10 DIS_QACT_VBUS_VALID, 9 DIS_QACT_BVALID, 8 FORCE_QACT, [7:4] BUS_FILTER_BYPASS |
| 0x08 | LINK_PORT | 3 HUB_PORT_SEL_OCD_U3, 2 HUB_PORT_SEL_OCD_U2 (+ host-only port bits) |
| 0x20 | CLKRST | 13 PHY20_SW_RST, 12 PHY20_RST_SEL, 7 LINK_PCLK_SEL, 3 PHY30_SW_RST, 2 PHY30_RST_SEL, 1 PORT_RST, 0 LINK_SW_RST |
| 0x24 | PWR | (used only for major 0x05) |
| 0x48 | COMBO_PMA_CTRL | 4 LOW_PWRN (1 = PMA powered down), 3 TRSV_SW_RST, 2 CMN_SW_RST, 1 INIT_SW_RST, 0 APB_SW_RST, [9:8] REF_FREQ |
| 0x50 | UTMI | 8 OPMODE_CTRL_EN, [7:6] FORCE_OPMODE, 5 FORCE_VBUSVALID, 4 FORCE_BVALID, 3 DP_PULLDOWN, 2 DM_PULLDOWN, 1 FORCE_SUSPEND, 0 FORCE_SLEEP |
| 0x54 | HSP | 13 VBUSVLDEXTSEL, 12 VBUSVLDEXT, 9 EN_UTMISUSPEND, 8 COMMONONN, [16]/[17] FSVPLUS/FSVMINUS (status), BC bits [5:0] |
| 0x58 | HSP_TUNE | see table 1.2 |
| 0x5C | HSP_TEST | 24 SIDDQ (1 = HS PHY analog powered down), [21:20] LINESTATE (status) |
| 0x60 | HSP_PLL_TUNE | not touched |
| 0x100-0x11C | ReWA (remote-wake advisor) | optional, see 3.3 |

### 3.2 Ordered sequence Linux performs

Call order (`dwc3/core.c` `dwc3_core_soft_reset` 401-470, after `phy_conn(1)` turned LDO10/11/12 on and waited 1 ms):

**Step A: `phy_reset(usb2)` -> `phy_exynos_usb_v3p1_link_rst`** (usb3p1.c 370):
`CLKRST |= LINK_SW_RST (bit0)`; udelay(10); `CLKRST &= ~bit0`.

**Step B: DWC3 `GUSB3PIPECTL(0x10C0C2C0) &= ~SUSPHY(bit17)`, `GUSB2PHYCFG(0x10C0C200) &= ~SUSPHY(bit6)`.**

**Step C: `phy_power_on(usb3)` then `phy_power_on(usb2)`**: `PMU+0x704 |= BIT0` and `PMU+0x72C |= BIT0` (isolation release; no delay in Linux).

**Step D: `phy_init(usb2)` = `exynos_usbdrd_utmi_init`** (usbdrd.c 1242) -> `phy_exynos_usb_v3p1_enable` (usb3p1.c 395-513):

1. Q-channel workaround (`exynos_cal_usbphy_q_ch(1)`, line 48):
   `v = LINK_CTRL | (1<<12)|(1<<11)|(1<<10)|(1<<9); v &= ~(1<<8);` udelay(500); write; udelay(500); `v |= (1<<8)` (FORCE_QACT); udelay(500); write.
2. PHY POR high (`phy_sw_rst_high`, minor>=1): `CLKRST |= (1<<13)|(1<<12)|(1<<3)|(1<<2)`.
3. UTMI: `UTMI &= ~((1<<1)|(1<<0)|(1<<3)|(1<<2))` (no force suspend/sleep, no DP/DM pulldown = device mode).
4. HSP: because `common_block_disable = 1`: `HSP |= (1<<9) | (1<<8)` (EN_UTMISUSPEND, COMMONONN).
5. udelay(100).
6. VBUS filter bypass (`link_vbus_filter_en(false)`): `LINK_CTRL |= (0xF << 4)`.
7. **Force session valid (this is what we need with no VBUS detection):**
   `UTMI |= (1<<4) FORCE_BVALID | (1<<5) FORCE_VBUSVALID`; `HSP |= (1<<13) VBUSVLDEXTSEL | (1<<12) VBUSVLDEXT`.
   Linux always does this here; there is no PMIC-based VBUS feed into the PHY. Cable state only decides when the OTG FSM starts the gadget.
8. HS tune (`phy_exynos_usb_v3p1_tune`, line 954; the device values are applied later through `phy_tune()`, but writing them here is equivalent):
   `HSP_TUNE = (HSP_TUNE & ~(0xF<<28 | 3<<21 | 3<<18 | 7<<8 | 7)) | 0xC<<28 | 3<<21 | 3<<18 | 3<<8 | 7`.
9. HS PHY power (`phy_power_en(1)`, major 0x03): `HSP_TEST &= ~(1<<24)` (clear SIDDQ).
10. udelay(10).
11. PHY POR low (`phy_sw_rst_low`, minor>=1): `CLKRST |= (1<<12)`; `CLKRST &= ~((1<<13)|(1<<3)|(1<<1))`.
12. udelay(75) ("after POR low and delay 75us, PHYCLOCK is guaranteed").
13. (dual_phy not set: no DUALPHYSEL write.)
14. OVC: `use_io_for_ovc = 0` -> `LINK_PORT |= (1<<3)|(1<<2)`.
15. `hs_rewa = 1` is hard-coded in `get_phyinfo` -> `phy_exynos_usb3p1_rewa_ready` (1228): `REWA_ENABLE(0x100) &= ~1`;
    `HSREWA_CTRL(0x108)`: clear bit24, set bit28; `HSREWA_HSTK(0x110) = 1`; `HSREWA_REFTO(0x10C) = 0xFF00`;
    `HSREWA_INT1_MASK(0x11C) |= (1<<18)|(1<<17)|(1<<16)|(1<<2)|(1<<1)|(1<<0)`. Only configures (does not enable) ReWA; skippable.

Then still in `utmi_init`: **`phy_exynos_usb_v3p1_pipe_ovrd`** (349): `LINK_CTRL |= (1<<16) PIPE3_FORCE_EN | (1<<18) FORCE_RX_ELEC_IDLE; LINK_CTRL &= ~(1<<17)`;
`COMBO_PMA_CTRL |= (1<<4)` (PMA low power). This lets the DWC3 link run with the SS PHY absent.
(`use_phy_umux` is false since `phyclk_mux = "none"`; OTP tuning only if CONFIG_EXYNOS_OTP.)

**Step E: `phy_init(usb3)` = `exynos_usbdrd_pipe3_init`** (1157-1240): reads gpg0-4 for orientation, runs `phy_exynos_usb_v3p1_g2_pma_ready`
(which **clears** PIPE3_FORCE_EN), enables the Gen2 combo PHY (0x10AE0000/0x10AF0000), waits for PLL lock and CDR lock, then sets
`CLKRST |= LINK_PCLK_SEL (bit7)` and mdelay(3).

**For HS-only device mode: skip Step E entirely.** Keep `PIPE3_FORCE_EN = 1` and `CLKRST.LINK_PCLK_SEL = 0` (the value `g2_disable` restores),
leave PMA in low power and `PMU+0x704` may stay 0. Program DWC3 `DCFG.SPEED = HS` so the link never attempts SS. This mirrors how the
Samsung code leaves the link when the SS PHY is owned by DisplayPort 4-lane mode, but it is not exercised verbatim by any Linux path: treat it
as the first thing to revisit if the controller halts (DSTS.DEVCTRLHLT stays 1) or never reports a reset.

**Step F**: DWC3 `DCTL.CSFTRST` (core soft reset), see section 4.

### 3.3 Run-time D+ pull-up handling quirk (`is_not_vbus_pad = 1`)

`phy_exynos_usb_v3p1_enable_dp_pullup` / `disable_dp_pullup` (usb3p1.c 912-932) only toggle `HSP.VBUSVLDEXT (bit12)`. In `gadget.c` they are called:
* ENABLE on USB reset interrupt (3321), on link-state U0 / RX_DET(early suspend) / RESUME (3585-3610);
* DISABLE in `dwc3_gadget_pullup(on)` (only if VBUS session already active, 2316), in conndone when speed is not FS (3471), and on wakeup (3479).
With `VBUSVLDEXTSEL = 1`, VBUSVLDEXT is the PHY's VBUS-valid input; FORCE_VBUSVALID/FORCE_BVALID in UTMI stay set throughout.
For the first milestone keep VBUSVLDEXT = 1 permanently; copy the toggling only if enumeration is flaky (it exists to work around
Samsung's missing VBUS pad, exact purpose undocumented).

To make the device disappear from the host: clear DCTL.RUN_STOP and/or clear VBUSVLDEXT. Host-mode (`config_host_mode`, 934) is the opposite of 3.2/7.

---

## 4. DWC3 core device-mode init (Samsung 4.14 `drivers/usb/dwc3`)

Base 0x10C00000; global regs at +0xC100, device regs at +0xC700. Order from `otg.c` `dwc3_otg_start_gadget` (451) -> `dwc3_otg_phy_enable` (312):
`phy_conn(1)` (LDOs) -> runtime resume (PD+clocks) -> `dwc3_core_init` -> `dwc3_set_mode(PRTCAP_DEVICE)` -> `usb_gadget_vbus_connect` ->
`dwc3_gadget_vbus_session(1)` -> `dwc3_gadget_run_stop_vbus(1)`.

### 4.1 `dwc3_core_init` (core.c 1057-1225)

1. `GSNPSID (0xC120)`: 0x5533xxxx = usb3, **0x3331xxxx = usb31 -> revision from `VER_NUMBER (0xC1A0)` | DWC31 flag**.
2. `GUID (0xC128) = LINUX_VERSION_CODE` (cosmetic).
3. If `GHWPARAMS3[1:0] == 0` (no SS PHY i/f) max speed is forced to HS (not the case here).
4. PHY sequence of section 3 + `DCTL (0xC704) |= CSFTRST (bit30)`, poll until it self-clears, then **msleep(50)** for DWC_usb31 (programming guide 1.3.2).
5. `dwc3_phy_setup` (803-926):
   * `GUSB3PIPECTL (0xC2C0)`: set UX_EXIT_PX (27), SUSPHY (17), U1U2EXITFAIL_TO_RECOV (25). (Irrelevant with SS forced off; leave SUSPHY=0 initially.)
   * `GUSB2PHYCFG (0xC200)`: PHYIF/USBTRDTIM untouched (no `phy_type` in DT, read and keep the reset value; Synopsys femto UTMI+
     on this SoC is presumably whatever GHWPARAMS/reset says, verify by reading). Set SUSPHY (bit6) because revision > 1.94a, set ENBLSLPM (bit8),
     **clear U2_FREECLK_EXISTS (bit30)** (both `dis-u2-freeclk-exists-quirk` and `adj-sof-accuracy`). ULPI_UTMI (bit4) = 0 (UTMI).
6. `phy_tune` with OTG state (device values, table 1.2).
7. `dwc3_core_setup_global_control` (966): `GCTL (0xC110)`: clear SCALEDOWN [5:4]; if GHWPARAMS1 PWROPT = CLK, clear DSBLCLKGTNG (bit0);
   if PWROPT = HIB, set GBLHIBERNATIONEN (bit1) and allocate scratch buffers; clear DISSCRAMBLE (bit3); **clear SOFITPSYNC (bit10)**
   (adj_sof_accuracy wins over dis_u2_freeclk). (PWRDNSCALE is computed into a local and never written: Linux bug, harmless.)
8. Scratch buffers only if hibernation (`nr_scratch` from GHWPARAMS4); skip by not enabling GBLHIBERNATIONEN.
9. `GFLADJ` frame-length adjust: `snps,quirk-frame-length-adjustment = 0x20` -> if `GFLADJ[5:0] != 0x20`: set `[5:0] = 0x20` and SDBND_SEL (bit7).
10. **Event buffer** (625-647): one 4096-byte buffer (`DWC3_EVENT_BUFFERS_SIZE`), DMA mask 36 bits (`dwc3-exynos.c` probe).
    `GEVNTADRLO(0xC400) = lo32`, `GEVNTADRHI(0xC404) = hi32`, `GEVNTSIZ(0xC408) = 4096` (bit31 INTMASK = 0), `GEVNTCOUNT(0xC40C) = 0`.
11. `GUCTL1 (0xC11C)` |= DEV_L1_EXIT_BY_HW (bit24) (rev >= 2.90a).
12. `GUCTL3 (0xC60C)` |= USB20_RETRY_DISABLE (bit16) for usb31 >= 1.70a.
13. `dwc3_core_config` (236-399):
    * `GSBUSCFG0 (0xC100)` |= INCRBRSTEN (bit0) | INCR16BRSTEN (bit3) | (2<<16)|(2<<20)|(2<<24)|(2<<28) (cacheable/modifiable AXI cache types).
    * `GSBUSCFG1 (0xC104)` = BREQLIMIT(8) = `8 << 8` (overwrites; "resolved ITMON issue").
    * `GUCTL (0xC12C)` |= USBHSTINAUTORETRYEN (bit14); REFCLKPER [31:22] = 0xF; SPRSCTRLTRANSEN (bit17) (`enable_sprs_transfer`).
    * `GUSB3PIPECTL`: DISRXDETINP3 (28), UX_EXIT_PX (27), ELASTIC_BUFFER_MODE (bit0).
    * usb31 > 1.20a: `LLUCTL (0xD024)` |= (0xB<<16)|BIT(15)|**FORCE_GEN1 (bit10)**; `LSKIPFREQ (0xD020)` |= (9<<20)|(5<<24)|EN_PM_TIMER_US.
14. `GFLADJ (0xC630)` for adj_sof_accuracy: clear bit31 (240MHZDECR_PLS1), `[30:24] = 0xA`, set REFCLK_LPM_SEL (bit23), `[21:8] = 0x7F0`.

None of 11-14 is needed to enumerate at HS; they are SoC tuning. GSBUSCFG0 cache bits (step 13) are worth copying since they affect DMA.

### 4.2 Mode, run/stop (gadget.c)

* `dwc3_set_mode(DEVICE)` (core.c 226): `GCTL = (GCTL & ~(3<<12)) | (2<<12)` (PRTCAPDIR = device).
* `dwc3_udc_init` (gadget.c 1882): `DCFG (0xC700)` speed field [2:0]: **0 = HS** (4 = SS, 5 = SSP). Also NUMP set from GHWPARAMS7 in
  `__dwc3_gadget_start` (2366-2387). Enable EP0 OUT/IN (DEPSTARTCFG, DEPCFG with MPS 512 initially, DEPXFERCFG, DALEPENA), start SETUP TRB on EP0 OUT.
* `dwc3_gadget_enable_irq` (1955): `DEVTEN (0xC708) = VNDRDEVTSTRCVEDEN(12) | WKUPEVTEN(4) | ULSTCNGEN(3) | CONNECTDONEEN(2) | USBRSTEN(1) | DISCONNEVTEN(0)`.
* `dwc3_gadget_run_stop_vbus(1)` (2084): re-setup event buffer, udc_init, enable irq, `DCTL &= ~KEEP_CONNECT (bit19)`, `DCTL |= RUN_STOP (bit31)`;
  poll `DSTS (0xC70C)` until DEVCTRLHLT (bit22) clears (1000 x 1 us; on timeout they issue CSFTRST).
* Conndone (3338): read `DSTS[2:0]`; HS (0) -> EP0 MPS = 64; reconfigure EP0/EP1 with DEPCFG (modify action).

### 4.3 Samsung-specific notes

* Interrupt: SPI 241 level; event buffer handling is standard (GEVNTCOUNT read, write back consumed count).
* `is_not_vbus_pad` path described in 3.3; `adj-sof-accuracy` and `dis-u2-freeclk-exists` change GCTL/GUCTL/GFLADJ/GUSB2PHYCFG as above.
* `tx-fifo-resize = 0` -> default TX FIFO allocation is used.
* No SysMMU, no `dma-coherent`: Linux uses non-cacheable coherent allocations. In XNU put the event buffer and TRBs in uncached
  (or explicitly cleaned/invalidated) physically contiguous memory below 64 GB.

---

## 5. ADB descriptors

* Matching on the host is by **interface** triple, not vendor: `is_adb_interface()` (adb `client/transport_usb.cpp` 170-176) accepts
  class 0xFF / subclass 0x42 / protocol 0x01 (or DbC 0xDC/0x02/0x01). `client/usb_osx.cpp` (188, 447) and `client/usb_libusb_device.cpp` (237)
  call only this check; there is no vendor whitelist on macOS (`adb.h` 194-199 define the constants). The legacy `usb_vendors` list
  (where Samsung 0x04E8 was listed) only mattered for the old Windows/OSX code and `adb_usb.ini`; it is irrelevant now. So **macOS adb needs
  no VID whitelisting for 0x04E8 or any VID.**
* The ADB interface must have exactly two bulk endpoints (one IN, one OUT); libusb backend reads wMaxPacketSize from them. HS: 512 bytes, FS: 64.
  Provide a non-empty iSerialNumber string (adb uses it as the device serial).
* Stock Samsung firmware VID/PID: VID 0x04E8; MTP+ADB = PID 0x6860 (commonly reported; not verifiable from these sources).
  LineageOS for this device uses Google VID 0x18D1 (`android_device_samsung_exynos9820-common/configs/init/init.exynos9820.usb.rc` line 5) with PIDs chosen by the USB HAL.
  Any VID/PID works for adb; avoid 0x04E8:0x685D (Samsung download mode, Odin/Heimdall will grab it).
* Minimal ADB-only descriptor set (what ffs.adb produces):
  * Device: bcdUSB 0x0200, bDeviceClass 0, bMaxPacketSize0 64, idVendor/idProduct as chosen, iManufacturer/iProduct/iSerialNumber, 1 config.
  * Config: 1 interface, bmAttributes 0x80, MaxPower e.g. 0xFA (500 mA) (rc writes MaxPower 0x384 for configfs).
  * Interface 0: bNumEndpoints 2, class 0xFF, subclass 0x42, protocol 0x01, iInterface "ADB Interface".
  * EP 0x81 bulk IN, MPS 512; EP 0x01 bulk OUT, MPS 512 (FS: 64).

---

## 6. Risks and first milestone

Things that can stop enumeration:

1. **FSYS0A power domain off or USB31DRD user-mux on OSCCLK** -> DWC3/USBCON MMIO hangs or the link clock is wrong. Check `PMU+0x2204` and 0x10A00120 bit4 first.
2. **PMU isolation** `PMU+0x72C bit0` left 0 -> HS PHY isolated, line state never changes.
3. **PMIC LDO10M/11M/12M off** (3.3 V and 0.8 V PHY rails). Cannot be fixed from XNU without an ACPM/SPEEDY PMIC driver; relies on `regulator-boot-on`/S-Boot.
   Symptom: everything programs fine but the host sees nothing. `HSP_TEST.LINESTATE` [21:20] staying 0 with a cable connected is a hint.
4. **SS PHY left uninitialised** with the link expecting PIPE: mitigated by `PIPE3_FORCE_EN`/`FORCE_RX_ELEC_IDLE` + `DCFG = HS` + LINK_PCLK_SEL = 0. Unverified combination.
5. **Q-channel**: missing `LINK_CTRL` DIS_QACT/FORCE_QACT workaround can let CMU gate the link clock. Copy step 3.2/D1.
6. **Session valid**: forgetting UTMI FORCE_BVALID/FORCE_VBUSVALID or HSP VBUSVLDEXTSEL/VBUSVLDEXT -> DWC3 never enables the D+ pull-up.
7. **Cable/Type-C path**: the MUIC/CCIC (S2MU004 / CCIC) and USB switch must route D+/D- to the AP. S-Boot normally leaves the switch on AP USB;
   if it routes to UART (JIG) or to the CP, the host sees nothing. Not researched here.
8. **DMA coherency**: event buffer/TRBs in cacheable memory without maintenance -> no events seen or garbage events.
9. **DWC_usb31 50 ms wait after CSFTRST** skipped -> PHY-domain accesses fail.
10. Prior state from S-Boot (controller may still be running, RUN_STOP set, interrupts pending): always start with link_rst + CSFTRST.
11. Watchdog/timeouts: Linux polls with udelay; in early XNU make sure the polling is bounded.

Minimal steps to reach "host sees a USB device" (device descriptor read succeeds, macOS `system_profiler SPUSBDataType` / `ioreg -p IOUSB` lists it):

1. Dump state (PD status, PMU 0x72C/0x704, CMU 0x10A00120, USBCON 0x00-0x60, GSNPSID/VER_NUMBER, GHWPARAMS0-7, DCTL, DSTS).
2. PD on if needed (`PMU+0x2200 |= 1`, poll 0x2204), user muxes 0x10A00100/0x10A00120 bit4 = 1.
3. USBCON link_rst (CLKRST bit0 pulse).
4. DWC3 GUSB2PHYCFG.SUSPHY = 0, GUSB3PIPECTL.SUSPHY = 0.
5. `PMU+0x72C |= 1`.
6. PHY sequence 3.2/D steps 1-14 (skip ReWA), then pipe_ovrd. Do not run the combo PHY.
7. DCTL.CSFTRST, poll clear, wait 50 ms.
8. GCTL: PRTCAPDIR = 2, clear SCALEDOWN/DISSCRAMBLE/SOFITPSYNC; GUSB2PHYCFG: clear U2_FREECLK_EXISTS, keep SUSPHY = 0 for now;
   GSBUSCFG0 |= INCR | INCR16; DCFG speed = 0 (HS).
9. Event buffer (4 KB uncached), GEVNTADR/SIZ/COUNT.
10. EP0: DEPSTARTCFG (XferRscIdx 0), DEPCFG EP0 OUT/IN (control, MPS 512 -> 64 after conndone), DEPXFERCFG(1), DALEPENA = 0x3, start SETUP TRB (8 bytes) on EP0 OUT.
11. DEVTEN as in 4.2, then DCTL.RUN_STOP = 1, poll DSTS.DEVCTRLHLT = 0.
12. Service events: USB reset (clear DCFG.DEVADDR, ...), conndone (speed -> EP0 MPS 64), then answer GET_DESCRIPTOR(device) and SET_ADDRESS
    (DCFG.DEVADDR [9:3]). Seeing USBRST + CONNDONE (speed = HS) in the event buffer is the first success signal; "host reads the device descriptor" is the milestone.

Then add SET_CONFIGURATION, two bulk endpoints (DEPCFG/DEPXFERCFG for EP1 IN/OUT phys 2/3, DALEPENA), and the ADB CNXN/AUTH protocol on top.

---

## Device results (builds 0161–0166)

| Build | Result |
| --- | --- |
| 0161 probe | FSYS0A power domain on, USB clock selects on CMU, DWC_usb31 `GSNPSID 0x33313130` (ver `0x3137302a`) readable; PHY isolated and HS analog off (`HSP_TEST` SIDDQ = 1); controller halted. |
| 0162 | Hang with no watchdog (loader calibration refused on a cold boot); fixed by kernel calibration in 0163. |
| 0163 | Kernel panic: the DMA block was mapped as Device memory (`kIOMapInhibitCache`) and `bzero` uses `DC ZVA`. Write-combined mapping since 0165. |
| 0165 | Full PHY and core bring-up, controller running. Only link-state events (on, early suspend, suspend). |
| 0166 | After a `VBUSVLDEXT` (HSP bit 12) edge, line state J (pull-up visible), then USB reset and connect-done at **full speed**. Then no setup packets and no endpoint-0 events, and the bus suspends. Line state stays J for minutes and the Mac logs no USB 2.0 enumeration. |

## Why 0166 saw a reset and no host

The 0166 sequence needs no host at all. Lowering `VBUSVLDEXT` for 100 ms drops
the pull-up, so the controller sees SE0 with VBUS (forced) valid, which is a
bus reset to it. It chirps, nothing answers, it falls back to full speed and
reports connect-done; the pull-up returns (line state J), nothing sends a
start of frame, and the bus suspends after 3 ms. That is exactly the log:
reset, connect-done at full speed, suspend, J for minutes. A Mac on the lines
would have reset the port again and sent SETUP within a second, and it logged
nothing. So D+/D- did not reach the socket.

## The MAX77705 switch (`common/usb/b2l_muic.h`)

D+/D- of the socket go through the MAX77705's switch, owned by its USB-C
microcontroller (I2C 0x25 on HSI2C45, the bus the battery driver already
runs). The postmarketOS port of this phone found the same symptom: after a
warm reset the switch is open (`CTRL1 = 0x3f`) and the gadget stays
unattached until `CTRL1 = 0x09` is written. The usual ways into iOS are warm
resets (TWRP `reboot`, systemd-boot's iOS entry), and nothing between the
reset and XNU sets the switch: U-Boot has no driver for this I2C controller.
The value CTRL1 holds on an iOS boot has not been read yet; the first log
line below reports it.

| | |
| --- | --- |
| Command | write opcode and data at 0x21, then 0x00 to 0x41 |
| Answer | 0x51 echoes the opcode, data from 0x52; about 100 ms later |
| Read CTRL1 | opcode 0x05 |
| Write CTRL1 | opcode 0x06, one data byte |
| CTRL1 | [5:3] D+ switch, [2:0] D- switch; 1 = AP USB, 7 = open |

The interrupt registers 0x02–0x05 clear on read and are not touched; the
status block 0x06–0x0d is logged with each result.

Stage 2 now reads CTRL1 after the PHY is up and before the pull-up, and
writes 0x09 if it holds anything else. While the bus is suspended or
disconnected with no events for a second, it checks again every 5 s: an
unplugged cable looks the same with VBUS forced valid, and the
microcontroller may open the switch again on a new attach. `b2l_usb_muic=1`
only reads and logs, `=0` leaves the MAX77705 alone. The battery driver lends
the bus (`b2l_pmic_i2c_write/_read`), serialized with its polls; with
`b2l_battery=0` there is no bus and the switch is not set.

Log lines: `B2L USB: MUIC before the pull-up: switched to AP USB; CTRL1 before
0x3f after 0x09 ...`, then `connect done, speed 0 (high)`, `setup 80 06 ...`
and `configured at high speed; ADB interface up`.

## A new boot image over ADB (`flashboot`)

With the system running from the SD card, the next boot image can be written
from the host, without recovery or another system:

```sh
shasum -a 256 boot.img
adb exec-in bootimg < boot.img        # the image into kernel memory
adb shell flashboot                   # optional: what is staged, its sha256, the target
adb shell flashboot <sha256>          # check, write, read back, compare
adb reboot                            # only after "result: ok"
```

- `bootimg` is not run as a command: its stream is an upload
  (`ops->upload` in `common/usb/b2l_adb.h`). The image is staged whole, at
  most 64 MiB, in kernel memory. For this the host may send 16 KiB per write;
  the phone still sends 4 KiB.
- `flashboot <sha256>` writes only if the staged image is an Android v1 image
  with the `B2LXNU02` trailer the loader needs (and a sound Wi-Fi firmware
  block, if one follows the kernel), its SHA-256 is the one given, and the
  card has exactly one GPT partition named `BOOT`, inside the card, clear of
  the partition tables and of every other partition, and large enough. The
  partition is found by its name in the table read at start, never by a
  fixed block number.
- After the write the card is asked to finish, the whole range is read back,
  compared with the copy in memory and hashed again.
- Only that partition can be written: `common/boot/b2l_flashboot.h` checks
  every write against its bounds, and `b2l_sd_flash_write` in the disk layer
  refuses on its own anything outside it, inside the root's extent or inside
  another partition. `b2lroot`, `b2llog`, `b2largs`, the partition tables
  and UFS are out of reach of this command.
- Nothing restarts the phone. The running system does not read `BOOT` after
  the loader, so it is unaffected whatever the outcome.
- The command runs on the ADB thread: while it writes and reads back (some
  tens of seconds for 40 MiB) no other ADB command is answered.

Lines go to the kernel log as `B2L FLASH:` and to the host:

```
image 41991052 bytes: Android v1, B2LXNU02 kernel 36110472 bytes, Wi-Fi firmware 1297036 bytes; sha256 9f32...
target: card partition 1 "BOOT", lba 2048, 131072 blocks (67108864 bytes)
82014 blocks written; reading them back
ok: 41991052 bytes in BOOT (partition 1, lba 2048), read back, sha256 9f32...
result: ok; BOOT holds the new image, the running system is unchanged; `adb reboot` starts it
```

`result: FAILED: ...; nothing written` leaves the card as it was. `result:
FAILED: ... (BOOT WAS WRITTEN TO; ...)` means a write, the final status
check or the read-back failed: the partition may hold a partial image, the
image stays staged, and `flashboot <sha256>` should be repeated before any
restart. `adb shell flashboot drop` frees a staged image.

Host tests: `python3 tests/test_flashboot.py` (image checks, partition choice,
card errors, and that nothing outside `BOOT` is written), `tests/test_adb.py`
(the upload stream).

Verified on the phone: an image was staged in about 10 s (4 MB/s),
`flashboot <sha256>` wrote its 82014 blocks and read them back in about 3 s,
and two boot images installed this way started. `adb shell flashboot` just
after the upload may still report it as in progress for a few seconds.

## Other changes with the switch

- With the root on the SD card (`rd=b2l-sd`) stage 2 is the default: no test
  plan can set `b2l_usb` there, and ADB is the way to the kernel log
  (`adb shell log 20000`). `b2l_usb=0` on the command line still wins.
- Bulk endpoints are 64 bytes when the link comes up at full speed
  (`common/usb/b2l_usb_desc.h`); 512 at full speed is refused by hosts.
- A bus reset, a disconnect and `SET_CONFIGURATION 0` end the bulk transfers
  (End Transfer, ForceRM clear). Before, the armed bulk OUT transfer survived
  a reset and the next Start Transfer on it failed, so ADB worked only until
  the first re-enumeration.
- `CLEAR_FEATURE(ENDPOINT_HALT)` restarts the endpoint with Clear Stall. adb
  on macOS clears both pipes when it opens the interface and starts again at
  DATA0.
- A control transfer cut short by a reset, or by the host starting the status
  stage early, is ended and endpoint 0 is re-armed.
- The 6 s pause after each bring-up step is now opt-in (`b2l_usb_slow=1`).

Host test: `python3 tests/test_usb_muic.py` (a model of the microcontroller:
open, other and USB states, read-only mode, slow, silent and failing chip;
the descriptors at both speeds).

## State on the phone

With the switch closed the phone enumerates at high speed and ADB works:
one-shot commands (`adb shell log 20000`, `adb shell wifi 6`), `adb reboot`,
`adb exec-in` and `flashboot`. The first ADB packet of the first such boot
hit an alignment fault in the DMA block, which is mapped as Device memory;
the block is since touched only with aligned 32-bit accesses.

Known and open:

- The interactive `adb shell` (no command) does not work as a terminal: the
  phone drops the carriage return the host's terminal sends and does not
  echo. `adb shell COMMAND`, and commands piped in with line feeds, work.
- After one boot the phone did not enumerate until the cable was pulled and
  plugged in again. It has not repeated since and is unexplained.
- The link drops once early in every start of iOS: ADB first answers at an
  uptime of about 54 s and is steady from about 84 s. Scripts should retry
  `adb exec-out uptime`; `adb wait-for-device` returns too early.

Two commands at once (2026-12-24): in boot 46 a `log` loop and a picture ran in
parallel, and the link stood still with both sides waiting. The writes to the
transfer descriptors now have a barrier before the controller is told, and
`bulk_check` looks at the descriptors after 50 ms without an event: a transfer
that finished unnoticed is completed, one that never started is started. Each
case logs `B2L USB: epN stood still`. Boot 50 passed six of six rounds of
parallel `log` and pictures without such a line, so the barrier probably was
the fix and the recovery has not been needed yet.
