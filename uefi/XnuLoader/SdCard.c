// SPDX-License-Identifier: BSD-2-Clause
// Find the SD card root that firmware's MshcDxe left running. Read-only.
#include "BootPayload.h"
#include "BootDevicePath.h"
#include <Protocol/BlockIo.h>
#include <Protocol/DiskIo.h>
#include <Protocol/PartitionInfo.h>
#include <Protocol/DevicePath.h>
#include <Library/BaseLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/DevicePathLib.h>
#include <Library/MemoryAllocationLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Library/UefiLib.h>

EFI_STATUS B2lSdFirmwareReport(UINT8 Report[B2L_SD_REPORT_BYTES]) {
  STATIC CONST EFI_GUID Guid = { 0x6f0b3a52, 0x1d87, 0x4c3e, { 0xa9, 0x14, 0x7b, 0x2e, 0x5c, 0x80, 0xd3, 0x61 } };
  if (Report == NULL) return EFI_INVALID_PARAMETER;
  for (UINTN Index = 0; Index < gST->NumberOfTableEntries; Index++) {
    CONST UINT32 *Words = gST->ConfigurationTable[Index].VendorTable;
    if (!CompareGuid(&gST->ConfigurationTable[Index].VendorGuid, &Guid) || Words == NULL) continue;
    // "B2SD", layout version 1.
    if (Words[0] != 0x44533242 || Words[1] != 1) return EFI_INCOMPATIBLE_VERSION;
    CopyMem(Report, Words, B2L_SD_REPORT_BYTES);
    return EFI_SUCCESS;
  }
  return EFI_NOT_FOUND;
}

STATIC EFI_DISK_IO_PROTOCOL *mRootDisk;
STATIC UINT32 mRootMedia;
STATIC UINT64 mRootBytes;

// GPT names are case-insensitive for this port, like the kernel's label check.
STATIC BOOLEAN RootLabel(CONST CHAR16 *Name) {
  STATIC CONST CHAR16 Want[] = L"b2lroot";
  for (UINTN I = 0; I < sizeof(Want) / sizeof(Want[0]); I++) {
    CHAR16 C = Name[I];
    if (C >= L'A' && C <= L'Z') C = (CHAR16)(C - L'A' + L'a');
    if (C != Want[I]) return FALSE;
  }
  return TRUE;
}

EFI_STATUS B2lSdRootDisk(VOID **DiskIo, UINT32 *MediaId, UINT64 *Bytes) {
  if (DiskIo == NULL || MediaId == NULL || Bytes == NULL) return EFI_INVALID_PARAMETER;
  if (mRootDisk == NULL) return EFI_NOT_FOUND;
  *DiskIo = mRootDisk; *MediaId = mRootMedia; *Bytes = mRootBytes;
  return EFI_SUCCESS;
}

EFI_STATUS B2lFindSdCard(UINT64 *Blocks, BOOLEAN *RootIsHfs) {
  EFI_HANDLE *Handles = NULL;
  UINTN Count = 0;
  UINT64 Whole = 0;
  UINTN Cards = 0, Roots = 0;
  EFI_STATUS Status;
  if (Blocks == NULL || RootIsHfs == NULL) return EFI_INVALID_PARAMETER;
  *Blocks = 0; *RootIsHfs = FALSE;
  mRootDisk = NULL; mRootMedia = 0; mRootBytes = 0;
  Status = gBS->LocateHandleBuffer(ByProtocol, &gEfiBlockIoProtocolGuid, NULL, &Count, &Handles);
  if (EFI_ERROR(Status)) return Status;
  for (UINTN Index = 0; Index < Count; Index++) {
    EFI_BLOCK_IO_PROTOCOL *Block;
    EFI_DEVICE_PATH_PROTOCOL *Path;
    EFI_PARTITION_INFO_PROTOCOL *Partition;
    EFI_DISK_IO_PROTOCOL *Disk;
    int IsPartition;
    if (EFI_ERROR(gBS->HandleProtocol(Handles[Index], &gEfiBlockIoProtocolGuid, (VOID **)&Block)) ||
        Block->Media == NULL || !Block->Media->MediaPresent || Block->Media->BlockSize != 512 ||
        Block->Media->LastBlock == MAX_UINT64 ||
        EFI_ERROR(gBS->HandleProtocol(Handles[Index], &gEfiDevicePathProtocolGuid, (VOID **)&Path)) ||
        b2l_boot_sd_path(Path, GetDevicePathSize(Path), &IsPartition)) continue;
    if (!IsPartition) {
      if (Block->Media->LogicalPartition) continue;
      Cards++; Whole = Block->Media->LastBlock + 1;
      continue;
    }
    if (!Block->Media->LogicalPartition ||
        EFI_ERROR(gBS->HandleProtocol(Handles[Index], &gEfiPartitionInfoProtocolGuid, (VOID **)&Partition)) ||
        Partition->Type != PARTITION_TYPE_GPT || !RootLabel(Partition->Info.Gpt.PartitionName) ||
        EFI_ERROR(gBS->HandleProtocol(Handles[Index], &gEfiDiskIoProtocolGuid, (VOID **)&Disk))) continue;
    Roots++;
    mRootDisk = Disk; mRootMedia = Block->Media->MediaId;
    mRootBytes = (Block->Media->LastBlock + 1) * 512;
  }
  FreePool(Handles);
  // One card, one b2lroot, and a size the kernel transport accepts
  // (block addressed beyond doubt: above 4 GiB, at most 2 TiB).
  if (Cards != 1 || Roots != 1 || Whole <= 8388608ULL || Whole > 4294967296ULL ||
      mRootBytes < 4096 || mRootBytes > Whole * 512) {
    if (Cards) Print(L"B2L: SD card without a usable b2lroot partition (cards %u, b2lroot %u); card ignored\r\n",
                     (UINT32)Cards, (UINT32)Roots);
    mRootDisk = NULL;
    return EFI_NOT_FOUND;
  }
  UINT8 Header[4];
  if (!EFI_ERROR(mRootDisk->ReadDisk(mRootDisk, mRootMedia, 1024, sizeof(Header), Header)) &&
      Header[0] == 'H' && ((Header[1] == '+' && Header[2] == 0 && Header[3] == 4) ||
                           (Header[1] == 'X' && Header[2] == 0 && Header[3] == 5))) *RootIsHfs = TRUE;
  *Blocks = Whole;
  return EFI_SUCCESS;
}
