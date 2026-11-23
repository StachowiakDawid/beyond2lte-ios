/**
  Exynos 9820 (beyond2lte) board support for MshcDxe: the microSD slot.

  Modelled on the Exynos 990 board library of Mu-Silicium
  (Silicon/Samsung/S5E9830Pkg/Library/PlatformMshcLib), which carries:

  Copyright (c) 2012, Samsung Electronics Co. All rights reserved.<BR>

  SPDX-License-Identifier: BSD-2-Clause-Patent

  What differs on the 9820:
   - the card clock comes from PLL_MMC inside CMU_FSYS1, which the bootloader
     leaves locked and selected; this library checks that and only moves the
     divider. It never programs a PLL and has no other clock source;
   - no DMA coherency, so the host is declared non-coherent;
   - pins and both supplies are driven directly, because this firmware tree's
     GPIO and regulator protocols cannot set a drive strength, a 4-bit pull
     value or an LDO voltage.

  Signalling: 3.3 V class from the 2.8 V bus supply. With B2L_SD_ENABLE_UHS
  the bus supply (LDO2) also goes to 1.8 V when MshcDxe switches a UHS-I card
  (CMD11), so the card can run SDR104 or SDR50; without it a request for
  1.8 V is refused and the card stays in high speed. No hardware clock gating
  change either way.
**/

#include <Uefi.h>

#include <Library/BaseLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Library/IoLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/DebugLib.h>
#include <Library/MemoryMapHelperLib.h>
#include <Library/MshcHostBridge.h>

#include <Protocol/EFIGpio.h>
#include <Protocol/EFISpeedy.h>

#include "Cmu.h"
#include "MshcExynos.h"
#include "B2lSdPolicy.h"
#include "B2lSdReport.h"

//
// Global Variables
//
STATIC EFI_GPIO_PROTOCOL   *mGpioProtocol   = NULL;
STATIC EFI_SPEEDY_PROTOCOL *mSpeedyProtocol = NULL;
STATIC B2L_SD_REPORT       *mReport         = NULL;
STATIC B2L_SD_REPORT        mScratchReport;

/**
  The Release Firmware Prints nothing, so the Outcome goes into a
  Configuration Table that the Loader Shows and Hands to the Kernel.
**/
STATIC
VOID
MshcReportCreate (VOID)
{
  STATIC EFI_GUID ReportGuid = B2L_SD_REPORT_GUID;

  mReport = &mScratchReport;

  if (!EFI_ERROR (gBS->AllocatePool (EfiBootServicesData, sizeof (B2L_SD_REPORT), (VOID **)&mReport))) {
    if (EFI_ERROR (gBS->InstallConfigurationTable (&ReportGuid, mReport))) {
      gBS->FreePool (mReport);
      mReport = &mScratchReport;
    }
  } else {
    mReport = &mScratchReport;
  }

  SetMem (mReport, sizeof (B2L_SD_REPORT), 0);

  mReport->Magic       = B2L_SD_REPORT_MAGIC;
  mReport->Version     = B2L_SD_REPORT_VERSION;
  mReport->Flags       = (B2L_SD_PROBE_ONLY ? B2L_SD_FLAG_PROBE_ONLY : 0) |
                         (B2L_SD_ENABLE_UHS ? B2L_SD_FLAG_UHS_BUILD : 0);
  mReport->Ldo15Before = mReport->Ldo2Before = 0xFF;
  mReport->Ldo15After  = mReport->Ldo2After  = 0xFF;
  mReport->Ldo2Uhs     = 0xFF;
}

STATIC
EFI_STATUS
MshcReportStop (IN EFI_STATUS Status)
{
  mReport->Status = (UINT32)Status;
  return Status;
}

STATIC
EFI_STATUS
MshcCmuWaitBusy (
  IN UINTN  Register,
  IN UINT32 BusyBit)
{
  for (UINTN Timeout = CMU_TIMEOUT_COUNT; Timeout > 0; Timeout--) {
    if (!(MmioRead32 (Register) & BusyBit)) {
      return EFI_SUCCESS;
    }

    gBS->Stall (1);
  }

  DEBUG ((EFI_D_ERROR, "%a: CMU Register 0x%08X is still Busy!\n", __FUNCTION__, Register));

  return EFI_TIMEOUT;
}

STATIC
EFI_STATUS
MshcLdoRead (
  IN  UINT8  Ldo,
  OUT UINT8 *Value)
{
  return mSpeedyProtocol->Read (S2MPS19_SPEEDY_BUS, S2MPS19_PM_SLAVE, S2MPS19_LDO_CTRL (Ldo), Value);
}

/**
  Sets one LDO to a Voltage Selector and switches it on or off, then reads it
  back. Value receives what was read, 0xFF if nothing could be read.
**/
STATIC
EFI_STATUS
MshcLdoSetTo (
  IN  UINT8   Ldo,
  IN  UINT8   Selector,
  IN  BOOLEAN Enable,
  OUT UINT8  *ReadBack OPTIONAL)
{
  EFI_STATUS Status;
  UINT8      Wanted = (Selector & S2MPS19_LDO_VSEL_MASK) | (Enable ? S2MPS19_LDO_ON : 0);
  UINT8      Value  = 0xFF;

  Status = mSpeedyProtocol->Write (S2MPS19_SPEEDY_BUS, S2MPS19_PM_SLAVE, S2MPS19_LDO_CTRL (Ldo), Wanted);
  if (!EFI_ERROR (Status)) {
    Status = MshcLdoRead (Ldo, &Value);
  }

  if (ReadBack != NULL) {
    *ReadBack = EFI_ERROR (Status) ? 0xFF : Value;
  }

  if (EFI_ERROR (Status)) {
    DEBUG ((EFI_D_ERROR, "%a: LDO%u Access Failed! Status = %r\n", __FUNCTION__, Ldo, Status));
    return Status;
  }

  if (Value != Wanted) {
    DEBUG ((EFI_D_ERROR, "%a: LDO%u reads 0x%02X, not 0x%02X!\n", __FUNCTION__, Ldo, Value, Wanted));
    return EFI_DEVICE_ERROR;
  }

  return EFI_SUCCESS;
}

/**
  Sets one LDO to 2.8 V and switches it on or off, then reads it back.
**/
STATIC
EFI_STATUS
MshcLdoSet (
  IN UINT8   Ldo,
  IN BOOLEAN Enable)
{
  return MshcLdoSetTo (Ldo, S2MPS19_LDO_VSEL_2V8, Enable, NULL);
}

STATIC
EFI_STATUS
MshcPowerOn (VOID)
{
  EFI_STATUS Status;

  // Both voltages are in place before either supply is on.
  Status = MshcLdoSet (SD_LDO_VMMC, FALSE);
  if (!EFI_ERROR (Status)) {
    Status = MshcLdoSet (SD_LDO_VQMMC, FALSE);
  }
  if (!EFI_ERROR (Status)) {
    Status = MshcLdoSet (SD_LDO_VMMC, TRUE);
  }
  if (!EFI_ERROR (Status)) {
    Status = MshcLdoSet (SD_LDO_VQMMC, TRUE);
  }

  if (EFI_ERROR (Status)) {
    // Never leave half of the slot powered.
    MshcLdoSet (SD_LDO_VQMMC, FALSE);
    MshcLdoSet (SD_LDO_VMMC, FALSE);
    return Status;
  }

  gBS->Stall (15000);

  return EFI_SUCCESS;
}

/**
  The Clock Path must be the one the Bootloader set up. Nothing is guessed:
  an unlocked PLL is reported, not replaced by another source.
**/
STATIC
EFI_STATUS
MshcCheckClocks (IN OUT MSHC_HOST *Host)
{
  UINT32 Pll = MmioRead32 (PLL_CON0_PLL_MMC);

  if (!(Pll & CMU_PLL_ENABLE)) {
    DEBUG ((EFI_D_ERROR, "%a: PLL_MMC is not Running! PLL_CON0 = 0x%08X\n", __FUNCTION__, Pll));
    return EFI_NOT_READY;
  }

  // Enabled but the lock flag clear: seen after U-Boot (the PLL idles while
  // nothing requests its clock). Give it 20 ms; then, if the PLL output is
  // selected, go on and let card identification decide. The PLL is never
  // programmed here.
  for (UINTN Wait = 0; !(Pll & CMU_PLL_STABLE) && Wait < 20; Wait++) {
    gBS->Stall (1000);
    Pll = MmioRead32 (PLL_CON0_PLL_MMC);
  }

  if (!(Pll & CMU_PLL_STABLE)) {
    if (!(MmioRead32 (CLK_CON_MUX_CLK_FSYS1_MMC_CARD) & CMU_MUX_SEL_PLL_MMC)) {
      return EFI_NOT_READY;
    }
    if (mReport != NULL) {
      mReport->Flags |= B2L_SD_FLAG_PLL_NO_LOCK;
    }
  }

  if (!(MmioRead32 (CLK_CON_MUX_CLK_FSYS1_MMC_CARD) & CMU_MUX_SEL_PLL_MMC)) {
    MmioOr32 (CLK_CON_MUX_CLK_FSYS1_MMC_CARD, CMU_MUX_SEL_PLL_MMC);

    if (EFI_ERROR (MshcCmuWaitBusy (CLK_CON_MUX_CLK_FSYS1_MMC_CARD, CMU_MUX_BUSY))) {
      return EFI_TIMEOUT;
    }
  }

  Host->CiuClockHz = MSHC_CIU_CLOCK_PLL_HZ / ((MmioRead32 (CLK_CON_DIV_CLK_FSYS1_MMC_CARD) & CMU_DIV_RATIO_MASK) + 1);

  return EFI_SUCCESS;
}

EFI_STATUS
MshcBoardSetCiuClock (
  IN OUT MSHC_HOST *Host,
  IN     UINTN      Frequency)
{
  UINTN Wanted;
  UINTN Step;
  UINTN Ratio;

  //
  // The Ratio is Rounded up so that the Card Clock never Exceeds the Request:
  // 806 MHz gives 40.3 MHz for High Speed, 22.4 MHz for Default Speed and
  // 67.2 MHz for SDR50 (100 MHz asked). For SDR104 the importer makes MshcDxe
  // ask for the mode's 208 MHz limit, which gives 806 MHz / 4 = 201.5 MHz,
  // the rate Linux runs (it asks for 202 MHz for the same reason).
  //
  Wanted = (Frequency < MSHC_CCLKIN_MIN) ? MSHC_CCLKIN_MIN : Frequency;
  Step   = Wanted * (Host->ClkSelDivider + 1);
  Ratio  = (MSHC_CIU_CLOCK_PLL_HZ + Step - 1) / Step;

  if (Ratio == 0) {
    Ratio = 1;
  } else if (Ratio > CMU_DIV_RATIO_MASK + 1) {
    Ratio = CMU_DIV_RATIO_MASK + 1;
  }

  MmioAndThenOr32 (CLK_CON_DIV_CLK_FSYS1_MMC_CARD, ~(UINT32)CMU_DIV_RATIO_MASK, (UINT32)(Ratio - 1));

  if (EFI_ERROR (MshcCmuWaitBusy (CLK_CON_DIV_CLK_FSYS1_MMC_CARD, CMU_DIV_BUSY))) {
    return EFI_TIMEOUT;
  }

  Host->CiuClockHz = MSHC_CIU_CLOCK_PLL_HZ / Ratio;

  return EFI_SUCCESS;
}

STATIC
VOID
MshcSetupPins (VOID)
{
  for (UINT8 Pin = 0; Pin <= 5; Pin++) {
    UINT32 Pull  = (Pin == 0) ? GPIO_PULL_NONE : GPIO_PULL_UP;
    UINT32 Drive = (Pin == 0) ? GPIO_DRV_CLK   : GPIO_DRV_DATA;

    MmioAndThenOr32 (GPF1_BASE + GPIO_PUD, ~GPIO_FIELD_MASK (Pin), GPIO_FIELD (Pin, Pull));
    MmioAndThenOr32 (GPF1_BASE + GPIO_DRV, ~GPIO_FIELD_MASK (Pin), GPIO_FIELD (Pin, Drive));
    MmioAndThenOr32 (GPF1_BASE + GPIO_CON, ~GPIO_FIELD_MASK (Pin), GPIO_FIELD (Pin, GPIO_FUNC_SD));
  }
}

STATIC
VOID
MshcSetupCardDetect (VOID)
{
  // The Board has its own Pull-Up on this Line.
  MmioAndThenOr32 (GPA1_BASE + GPIO_PUD, ~GPIO_FIELD_MASK (SD_CARD_DETECT_PIN), GPIO_FIELD (SD_CARD_DETECT_PIN, GPIO_PULL_NONE));
  MmioAndThenOr32 (GPA1_BASE + GPIO_CON, ~GPIO_FIELD_MASK (SD_CARD_DETECT_PIN), GPIO_FIELD (SD_CARD_DETECT_PIN, GPIO_FUNC_INPUT));
}

/**
  Prints everything this Library would Depend on or Change. Read only.
**/
STATIC
VOID
MshcReportState (IN BOOLEAN After)
{
  UINT8 Vmmc  = 0xFF;
  UINT8 Vqmmc = 0xFF;

  EFI_STATUS VmmcStatus  = MshcLdoRead (SD_LDO_VMMC, &Vmmc);
  EFI_STATUS VqmmcStatus = MshcLdoRead (SD_LDO_VQMMC, &Vqmmc);

  DEBUG ((EFI_D_ERROR,
          "B2L SD: PLL_MMC=%08X MUX=%08X DIV=%08X USER=%08X ACLK=%08X SDCLKIN=%08X QCH=%08X\n",
          MmioRead32 (PLL_CON0_PLL_MMC),
          MmioRead32 (CLK_CON_MUX_CLK_FSYS1_MMC_CARD),
          MmioRead32 (CLK_CON_DIV_CLK_FSYS1_MMC_CARD),
          MmioRead32 (PLL_CON0_MUX_FSYS1_MMC_CARD_USER),
          MmioRead32 (CLK_CON_GAT_MMC_CARD_I_ACLK),
          MmioRead32 (CLK_CON_GAT_MMC_CARD_SDCLKIN),
          MmioRead32 (QCH_CON_MMC_CARD_QCH)));

  DEBUG ((EFI_D_ERROR,
          "B2L SD: GPF1 CON=%08X PUD=%08X DRV=%08X GPA1 CON=%08X DAT=%08X (tray %a)\n",
          MmioRead32 (GPF1_BASE + GPIO_CON),
          MmioRead32 (GPF1_BASE + GPIO_PUD),
          MmioRead32 (GPF1_BASE + GPIO_DRV),
          MmioRead32 (GPA1_BASE + GPIO_CON),
          MmioRead32 (GPA1_BASE + GPIO_DAT),
          (MmioRead32 (GPA1_BASE + GPIO_DAT) & (1U << SD_CARD_DETECT_PIN)) ? "out" : "in"));

  DEBUG ((EFI_D_ERROR,
          "B2L SD: LDO15 vmmc=%02X (%r) LDO2 vqmmc=%02X (%r); 2.8 V on is E8\n",
          Vmmc, VmmcStatus, Vqmmc, VqmmcStatus));

  if (After) {
    mReport->Ldo15After = EFI_ERROR (VmmcStatus) ? 0xFF : Vmmc;
    mReport->Ldo2After  = EFI_ERROR (VqmmcStatus) ? 0xFF : Vqmmc;
  } else {
    mReport->PllCon0     = MmioRead32 (PLL_CON0_PLL_MMC);
    mReport->Mux         = MmioRead32 (CLK_CON_MUX_CLK_FSYS1_MMC_CARD);
    mReport->Div         = MmioRead32 (CLK_CON_DIV_CLK_FSYS1_MMC_CARD);
    mReport->Gpa1Dat     = MmioRead32 (GPA1_BASE + GPIO_DAT);
    mReport->Gpf1Con     = MmioRead32 (GPF1_BASE + GPIO_CON);
    mReport->Ldo15Before = EFI_ERROR (VmmcStatus) ? 0xFF : Vmmc;
    mReport->Ldo2Before  = EFI_ERROR (VqmmcStatus) ? 0xFF : Vqmmc;

    if (!(mReport->Gpa1Dat & (1U << SD_CARD_DETECT_PIN))) {
      mReport->Flags |= B2L_SD_FLAG_TRAY_IN;
    }
  }
}

EFI_STATUS
MshcBoardSetVoltage (
  IN OUT MSHC_HOST *Host,
  IN     UINT32     Millivolts)
{
  (VOID)Host;

  if (mSpeedyProtocol == NULL) {
    return EFI_NOT_READY;
  }

  // 3.3 V Class Signalling runs from the 2.8 V Supply, as under the Vendor Kernel.
  if (Millivolts == 3300) {
    return MshcLdoSet (SD_LDO_VQMMC, TRUE);
  }

  if (Millivolts == 1800 && B2L_SD_ENABLE_UHS) {
    UINT8      Value = 0xFF;
    EFI_STATUS Status;

    //
    // Only the Bus Supply moves; the Card Supply (LDO15) stays at 2.8 V. The
    // Caller has stopped the Card Clock and Waits 10 ms before it Restarts
    // it; the LDO slews at 12 mV/us (Linux regulator-ramp-delay), so 1 V
    // takes under 0.1 ms.
    //
    Status = MshcLdoSetTo (SD_LDO_VQMMC, S2MPS19_LDO_VSEL_1V8, TRUE, &Value);

    if (mReport != NULL) {
      mReport->Ldo2Uhs = Value;

      if (EFI_ERROR (Status)) {
        mReport->Flags |= B2L_SD_FLAG_1V8_REFUSED;
      }
    }

    return Status;
  }

  DEBUG ((EFI_D_ERROR, "%a: %u mV is not Offered in this Build.\n", __FUNCTION__, Millivolts));

  if (mReport != NULL && Millivolts == 1800) {
    mReport->Flags |= B2L_SD_FLAG_1V8_REFUSED;
  }

  return EFI_UNSUPPORTED;
}

EFI_STATUS
MshcBoardPowerCycle (IN OUT MSHC_HOST *Host)
{
  (VOID)Host;

  if (mSpeedyProtocol == NULL) {
    return EFI_NOT_READY;
  }

  DEBUG ((EFI_D_ERROR, "%a: Power Cycling the Card.\n", __FUNCTION__));

  if (mReport != NULL) {
    mReport->PowerCycles++;
  }

  // Off at 2.8 V: a Bus Supply left at 1.8 V by a Failed Switch goes back
  // to the 3.3 V Class Setting before anything is Powered again.
  MshcLdoSet (SD_LDO_VQMMC, FALSE);
  MshcLdoSet (SD_LDO_VMMC, FALSE);

  gBS->Stall (50000);

  return MshcPowerOn ();
}

/**
  Called by MshcDxe (import-sd-firmware.py adds the Calls) after every CMD19
  Tuning Run with one Bit per Sample Phase that Read the Pattern Correctly.
**/
VOID
B2lSdNoteTuning (
  IN MSHC_HOST *Host,
  IN UINT32     Passed)
{
  (VOID)Host;

  if (mReport != NULL) {
    mReport->TuningPass = (UINT8)Passed;
    mReport->TuningRuns++;
  }
}

/**
  Called by MshcDxe when it has Finished Configuring a Card, with the Outcome.
  Records the Bus Mode and the Card Clock; at SDR104 also sets the Card Read
  Threshold to one Block, as Linux does for every SDR104 Read.
**/
VOID
B2lSdNoteCard (
  IN MSHC_HOST  *Host,
  IN EFI_STATUS  Status,
  IN BOOLEAN     Offered,
  IN BOOLEAN     At1V8)
{
  UINT32 ClkDiv;
  UINT32 Clock;

  if (mReport == NULL || Host == NULL) {
    return;
  }

  ClkDiv = MmioRead32 (Host->BaseAddress + MSHC_REG_CLKDIV) & 0xFF;
  Clock  = (UINT32)(Host->CiuClockHz / (Host->ClkSelDivider + 1));

  if (ClkDiv != 0) {
    Clock /= 2 * ClkDiv;
  }

  mReport->CardClockHz = Clock;
  mReport->ClkSel      = MmioRead32 (Host->BaseAddress + Host->ClkSelOffset);
  mReport->UhsReg      = MmioRead32 (Host->BaseAddress + MSHC_REG_UHS);

  if (Offered) {
    mReport->Flags |= B2L_SD_FLAG_S18A;
  }

  if (EFI_ERROR (Status)) {
    mReport->Mode = B2L_SD_MODE_NONE;
    if (mReport->Status == 0) {
      mReport->Status = (UINT32)Status;
    }
    return;
  }

  if (At1V8) {
    mReport->Flags |= B2L_SD_FLAG_BUS_1V8;
    mReport->Mode   = (Clock > 110000000) ? B2L_SD_MODE_SDR104 : B2L_SD_MODE_SDR50;
  } else {
    mReport->Mode   = (Clock > 26000000) ? B2L_SD_MODE_HS : B2L_SD_MODE_DS;
  }

  if ((MmioRead32 (Host->BaseAddress + MSHC_REG_VERID) & 0xFFFF) < MSHC_VERID_240A) {
    return;
  }

  if (mReport->Mode == B2L_SD_MODE_SDR104) {
    MmioWrite32 (Host->BaseAddress + MSHC_REG_CDTHRCTL, MSHC_CDTHRCTL_READ_512);
    mReport->Flags |= B2L_SD_FLAG_READ_THRESHOLD;
  } else if (mReport->Flags & B2L_SD_FLAG_READ_THRESHOLD) {
    // A later Identification (after a Power Cycle) ended below SDR104.
    MmioWrite32 (Host->BaseAddress + MSHC_REG_CDTHRCTL, 0);
    mReport->Flags &= ~(UINT32)B2L_SD_FLAG_READ_THRESHOLD;
  }
}

UINTN
MshcBoardGetHostCount (VOID)
{
  return 1;
}

EFI_STATUS
MshcBoardInit (
  IN     UINTN      Index,
  IN OUT MSHC_HOST *Host)
{
  EFI_MEMORY_REGION_DESCRIPTOR MemRegion;
  EFI_STATUS                   Status;

  if (Index != 0) {
    return EFI_NOT_FOUND;
  }

  Status = LocateMemoryRegionByName ("MSHC", &MemRegion);
  if (EFI_ERROR (Status)) {
    DEBUG ((EFI_D_ERROR, "%a: Failed to Locate the MSHC Memory Region! Status = %r\n", __FUNCTION__, Status));
    return Status;
  }

  Host->ControllerId       = Index;
  Host->BaseAddress        = MemRegion.Address;
  Host->Coherent           = FALSE;
  Host->ClkSelTiming       = MSHC_TIMING_SDR;
  Host->ClkSelTimingSdr50  = MSHC_TIMING_SDR50;
  Host->ClkSelTimingSdr104 = MSHC_TIMING_SDR104;
  Host->ClkSelDivider      = MSHC_CLKSEL_DIV;

  // GpioDxe is what Maps both Pin Controllers; its Protocol is the Proof.
  Status = gBS->LocateProtocol (&gEfiGpioProtocolGuid, NULL, (VOID **)&mGpioProtocol);
  if (EFI_ERROR (Status)) {
    DEBUG ((EFI_D_ERROR, "%a: Failed to Locate the GPIO Protocol! Status = %r\n", __FUNCTION__, Status));
    return Status;
  }

  Status = gBS->LocateProtocol (&gEfiSpeedyProtocolGuid, NULL, (VOID **)&mSpeedyProtocol);
  if (EFI_ERROR (Status)) {
    DEBUG ((EFI_D_ERROR, "%a: Failed to Locate the SPEEDY Protocol! Status = %r\n", __FUNCTION__, Status));
    return Status;
  }

  MshcReportCreate ();
  MshcReportState (FALSE);

  mReport->Stage = B2L_SD_STAGE_ENTERED;

  if (B2L_SD_PROBE_ONLY) {
    DEBUG ((EFI_D_ERROR, "B2L SD: Probe Only, the Slot is left Untouched.\n"));
    return MshcReportStop (EFI_UNSUPPORTED);
  }

  Status = MshcCheckClocks (Host);
  if (EFI_ERROR (Status)) {
    return MshcReportStop (Status);
  }

  mReport->Stage = B2L_SD_STAGE_CLOCKS;

  MshcSetupCardDetect ();

  // An Empty Tray gets no Power and no Pin Change.
  if (!MshcBoardIsCardPresent (Host)) {
    mReport->Stage = B2L_SD_STAGE_NO_TRAY;
    return EFI_SUCCESS;
  }

  Status = MshcPowerOn ();

  MshcReportState (TRUE);

  if (EFI_ERROR (Status)) {
    return MshcReportStop (Status);
  }

  mReport->Stage = B2L_SD_STAGE_POWERED;

  MshcSetupPins ();

  mReport->Stage = B2L_SD_STAGE_READY;

  return EFI_SUCCESS;
}

BOOLEAN
MshcBoardIsCardPresent (IN MSHC_HOST *Host)
{
  (VOID)Host;

  if (mGpioProtocol == NULL) {
    return FALSE;
  }

  // Low: the Tray is in. A Tray that only holds a SIM reads the same.
  return !(MmioRead32 (GPA1_BASE + GPIO_DAT) & (1U << SD_CARD_DETECT_PIN));
}

BOOLEAN
MshcBoardIsReadOnly (IN MSHC_HOST *Host)
{
  (VOID)Host;
  return FALSE;
}

VOID
MshcBoardPostReset (IN OUT MSHC_HOST *Host)
{
  //
  // The 990 turns on the Controller's own Clock Gating here. Linux runs this
  // Slot without it, so the Clock is left Free Running: the Kernel that takes
  // the Card over later finds it Clocked.
  //
  (VOID)Host;
}
