// SPDX-License-Identifier: BSD-2-Clause-Patent
#ifndef B2L_BOOT_PAYLOAD_H
#define B2L_BOOT_PAYLOAD_H
#include <Uefi.h>
#include "BootMetadata.h"
#include "b2l_card_args.h"
#define B2L_BOOT_SEED_SIZE 256U

// Returns an AllocatePool-owned Mach-O buffer from the current BOOT image.
// This path only reads storage. It never opens a device for writing.
EFI_STATUS B2lLoadBootPayload(VOID **Kernel, UINTN *KernelSize, UINT8 Seed[B2L_BOOT_SEED_SIZE], UINT8 WifiMac[6],
                               struct b2l_run_control *Run);
// The Wi-Fi firmware block that package-boot.py may append after the kernel
// (b2l_wifi_fw.h), as read: an AllocatePool-owned copy. Only after a
// successful B2lLoadBootPayload. NOT_FOUND: the image carries none. The
// block's checksum is left to the kernel; a block that cannot be read or
// whose header is wrong is not handed on, and the boot goes on without it.
EFI_STATUS B2lLoadWifiFirmware(VOID **Block, UINTN *Size);
// Public LUN identity from the actual loaded BOOT partition's parent path.
// Returns NOT_FOUND for filesystem fallback or an unrecognized controller.
EFI_STATUS B2lGetBootUfsLun(UINT32 *Lun);
// The microSD card that MshcDxe brought up, if it carries exactly one GPT
// partition labelled b2lroot. Blocks is the whole card in 512-byte blocks.
// RootIsHfs tells whether that partition starts with an HFS+/HFSX volume.
// Read-only; NOT_FOUND leaves the card alone for the rest of the boot.
EFI_STATUS B2lFindSdCard(UINT64 *Blocks, BOOLEAN *RootIsHfs);
// The 64-byte record (layout version 2) the SD board library leaves in a
// configuration table (B2lSdReport.h in uefi/S5E9820PlatformMshcLib).
// NOT_FOUND: firmware built without SD support. Words: magic, version, stage,
// status, flags, PLL_CON0, mux, divider, GPA1 DAT, GPF1 CON; four LDO bytes; a
// power-cycle count; mode, tuning pass mask, tuning runs, LDO2 byte after the
// 1.8 V write; card clock in Hz; final CLKSEL; final UHS_REG.
#define B2L_SD_REPORT_BYTES 64U
EFI_STATUS B2lSdFirmwareReport(UINT8 Report[B2L_SD_REPORT_BYTES]);
// Byte reader over that b2lroot partition after a successful B2lFindSdCard.
EFI_STATUS B2lSdRootDisk(VOID **DiskIo, UINT32 *MediaId, UINT64 *Bytes);
// The first 1024 bytes of the card's one b2largs partition, for
// b2l_card_args_apply(): 0 with Block filled, else a B2L_CARD_ARGS_ storage
// code (no partition, more than one or too small, read error). Only after a
// successful B2lFindSdCard; a card that was not handed over supplies nothing.
INTN B2lSdCardArgsBlock(UINT8 Block[B2L_CARD_ARGS_BLOCK]);
#endif
