/**
  What the board library found and did, left in a UEFI configuration table.

  The release firmware has no debug output, so this record is the only trace
  of the slot bring-up. XnuLoader prints it and passes it to the kernel
  (/chosen "b2l,sd-firmware"), which logs it. Keep the layout in step with
  uefi/XnuLoader/SdCard.c and xnu-overlay/bsd/dev/b2l_sd_transport.h.

  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#ifndef _B2L_SD_REPORT_H_
#define _B2L_SD_REPORT_H_

#define B2L_SD_REPORT_GUID \
  { 0x6f0b3a52, 0x1d87, 0x4c3e, { 0xa9, 0x14, 0x7b, 0x2e, 0x5c, 0x80, 0xd3, 0x61 } }

#define B2L_SD_REPORT_MAGIC       0x44533242   // "B2SD"
#define B2L_SD_REPORT_VERSION     2

//
// Stages, in the order MshcBoardInit reaches them.
//
#define B2L_SD_STAGE_ENTERED      1   // protocols located, state read
#define B2L_SD_STAGE_CLOCKS       2   // PLL_MMC locked and selected
#define B2L_SD_STAGE_NO_TRAY      3   // tray out: nothing powered (final)
#define B2L_SD_STAGE_POWERED      4   // both supplies at 2.8 V, read back
#define B2L_SD_STAGE_READY        5   // pins set; the driver may identify (final)

#define B2L_SD_FLAG_PROBE_ONLY    0x1
#define B2L_SD_FLAG_TRAY_IN       0x2
#define B2L_SD_FLAG_PLL_NO_LOCK   0x4   // PLL_MMC enabled and selected, lock flag clear
#define B2L_SD_FLAG_UHS_BUILD     0x8   // firmware built to offer 1.8 V (B2L_SD_ENABLE_UHS)
#define B2L_SD_FLAG_S18A          0x10  // the card accepted the 1.8 V request in ACMD41
#define B2L_SD_FLAG_BUS_1V8       0x20  // the voltage switch completed; the bus runs at 1.8 V
#define B2L_SD_FLAG_1V8_REFUSED   0x40  // the board refused or failed the 1.8 V supply write
#define B2L_SD_FLAG_READ_THRESHOLD 0x80 // SDR104: card read threshold set to one block

//
// Bus mode MshcDxe left the card in (from the voltage and the card clock).
//
#define B2L_SD_MODE_NONE          0   // no card configured
#define B2L_SD_MODE_DS            1   // default speed, 3.3 V class
#define B2L_SD_MODE_HS            2   // high speed, 3.3 V class
#define B2L_SD_MODE_SDR50         3   // UHS-I, 1.8 V
#define B2L_SD_MODE_SDR104        4   // UHS-I, 1.8 V, tuned

#pragma pack(1)
typedef struct {
  UINT32 Magic;
  UINT32 Version;
  UINT32 Stage;
  UINT32 Status;        // low 32 bits of the EFI_STATUS that stopped it, 0 if none
  UINT32 Flags;
  UINT32 PllCon0;
  UINT32 Mux;
  UINT32 Div;           // as found, before any change
  UINT32 Gpa1Dat;
  UINT32 Gpf1Con;       // as found
  UINT8  Ldo15Before;   // control bytes; 0xFF with a failed read
  UINT8  Ldo2Before;
  UINT8  Ldo15After;
  UINT8  Ldo2After;
  UINT32 PowerCycles;
  // Version 2.
  UINT8  Mode;          // B2L_SD_MODE_*
  UINT8  TuningPass;    // one bit per sample phase that read the tuning block, last run
  UINT8  TuningRuns;    // CMD19 tuning runs (one per UHS mode tried)
  UINT8  Ldo2Uhs;       // LDO2 byte read back after the 1.8 V write; 0xFF if never written
  UINT32 CardClockHz;   // card clock when MshcDxe finished
  UINT32 ClkSel;        // final CLKSEL (sample phase in bits 2:0)
  UINT32 UhsReg;        // final UHS_REG (bit 0: 1.8 V)
} B2L_SD_REPORT;
#pragma pack()

#endif /* _B2L_SD_REPORT_H_ */
