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
#define B2L_SD_REPORT_VERSION     1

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
} B2L_SD_REPORT;
#pragma pack()

#endif /* _B2L_SD_REPORT_H_ */
