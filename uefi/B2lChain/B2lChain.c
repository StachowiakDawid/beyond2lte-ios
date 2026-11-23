// SPDX-License-Identifier: BSD-2-Clause
// Start the beyond2lte-ios boot image from another UEFI (U-Boot's, under
// systemd-boot): find the Android v1 image whose kernel field is BootShim
// and which carries the B2LXNU02 trailer, leave boot services, and enter
// BootShim the way S-Boot does (EL1, MMU and caches off). BootShim then
// copies the Mu firmware volume to its fixed base and runs it; XnuLoader in
// that firmware reads the kernel trailer from the same partition itself.
#include <Uefi.h>
#include <Protocol/BlockIo.h>
#include <Protocol/LoadedImage.h>
#include <Library/BaseLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/MemoryAllocationLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Library/UefiLib.h>

#define FD_BASE   0xC9000000ULL
#define FD_SIZE   0x400000ULL
#define MAX_KERNEL_FIELD (16ULL << 20)

// B2lJump.S: clean and invalidate the data cache by set/way, turn the MMU
// and both caches off at EL1, invalidate I-cache and TLB, branch to Entry.
VOID EFIAPI B2lJump (UINT64 Entry);

STATIC UINT32 Le32 (CONST UINT8 *P) { return P[0] | (P[1] << 8) | (P[2] << 16) | ((UINT32)P[3] << 24); }
STATIC UINT64 Le64 (CONST UINT8 *P) { return Le32 (P) | ((UINT64)Le32 (P + 4) << 32); }

STATIC BOOLEAN Overlaps (UINT64 A, UINT64 ASize, UINT64 B, UINT64 BSize)
{
  return A < B + BSize && B < A + ASize;
}

STATIC UINT64 CurrentEl (VOID)
{
  UINT64 El;
  __asm__ volatile ("mrs %0, CurrentEL" : "=r" (El));
  return (El >> 2) & 3;
}

// Read Bytes at byte Offset of a partition through its BlockIo.
STATIC EFI_STATUS ReadBytes (EFI_BLOCK_IO_PROTOCOL *Block, UINT64 Offset, UINTN Bytes, VOID *Out)
{
  UINT32 Bs = Block->Media->BlockSize;
  UINT64 First = Offset / Bs, Last = (Offset + Bytes + Bs - 1) / Bs;
  UINTN  Span = (UINTN)((Last - First) * Bs);
  UINT8 *Tmp;
  EFI_STATUS Status;
  if (Last - 1 > Block->Media->LastBlock) return EFI_END_OF_MEDIA;
  // Page aligned: U-Boot's EFI disks refuse buffers below their IoAlign.
  Tmp = AllocatePages (EFI_SIZE_TO_PAGES (Span));
  if (Tmp == NULL) return EFI_OUT_OF_RESOURCES;
  Status = Block->ReadBlocks (Block, Block->Media->MediaId, First, Span, Tmp);
  if (!EFI_ERROR (Status)) CopyMem (Out, Tmp + (Offset - First * Bs), Bytes);
  FreePages (Tmp, EFI_SIZE_TO_PAGES (Span));
  return Status;
}

// Returns the kernel field (BootShim + FD + DTB) of a beyond2lte-ios image.
STATIC EFI_STATUS FindImage (UINT8 **Field, UINTN *FieldSize)
{
  EFI_HANDLE *Handles;
  UINTN Count, Found = 0;
  EFI_STATUS Status;
  *Field = NULL;
  Status = gBS->LocateHandleBuffer (ByProtocol, &gEfiBlockIoProtocolGuid, NULL, &Count, &Handles);
  if (EFI_ERROR (Status)) return Status;
  for (UINTN I = 0; I < Count && *Field == NULL; I++) {
    EFI_BLOCK_IO_PROTOCOL *Block;
    UINT8 Hdr[48], Trailer[8], Shim[64];
    UINT32 Page, Kernel;
    UINT64 Size;
    if (EFI_ERROR (gBS->HandleProtocol (Handles[I], &gEfiBlockIoProtocolGuid, (VOID **)&Block)) ||
        !Block->Media->MediaPresent || !Block->Media->LogicalPartition || Block->Media->BlockSize == 0) continue;
    Size = (Block->Media->LastBlock + 1) * Block->Media->BlockSize;
    if (EFI_ERROR (ReadBytes (Block, 0, sizeof (Hdr), Hdr)) || CompareMem (Hdr, "ANDROID!", 8) != 0) continue;
    Kernel = Le32 (Hdr + 8); Page = Le32 (Hdr + 36);
    if (Le32 (Hdr + 40) != 1 || Page < 2048 || Page > 65536 || (Page & (Page - 1)) != 0 ||
        Le32 (Hdr + 16) != 0 || Kernel < sizeof (Shim) || Kernel > MAX_KERNEL_FIELD ||
        Page + (UINT64)ALIGN_VALUE (Kernel, Page) + sizeof (Trailer) > Size) continue;
    if (EFI_ERROR (ReadBytes (Block, Page + ALIGN_VALUE (Kernel, Page), sizeof (Trailer), Trailer)) ||
        CompareMem (Trailer, "B2LXNU02", 8) != 0) continue;
    if (EFI_ERROR (ReadBytes (Block, Page, sizeof (Shim), Shim)) || CompareMem (Shim + 56, "ARM\x64", 4) != 0 ||
        Le64 (Shim + 8) != FD_BASE || Le64 (Shim + 16) != FD_SIZE || Kernel < sizeof (Shim) + FD_SIZE) {
      Print (L"B2L chain: partition %u has the trailer but not the expected BootShim; skipped\r\n", (UINT32)I);
      continue;
    }
    Found++;
    // Pages outside the FD target, so BootShim never copies over its source.
    for (UINTN Try = 0; Try < 4 && *Field == NULL; Try++) {
      EFI_PHYSICAL_ADDRESS Addr = 0;
      if (EFI_ERROR (gBS->AllocatePages (AllocateAnyPages, EfiLoaderData, EFI_SIZE_TO_PAGES (Kernel), &Addr))) break;
      if (Overlaps (Addr, Kernel, FD_BASE, FD_SIZE)) continue;   // keep it allocated, try again
      *Field = (UINT8 *)(UINTN)Addr;
    }
    if (*Field == NULL) { Status = EFI_OUT_OF_RESOURCES; break; }
    Status = ReadBytes (Block, Page, Kernel, *Field);
    if (EFI_ERROR (Status)) { *Field = NULL; break; }
    *FieldSize = Kernel;
    Print (L"B2L chain: beyond2lte-ios image on partition %u (block size %u), kernel field %u bytes\r\n",
           (UINT32)I, Block->Media->BlockSize, Kernel);
  }
  FreePool (Handles);
  if (*Field != NULL) return EFI_SUCCESS;
  if (!Found && !EFI_ERROR (Status)) Status = EFI_NOT_FOUND;
  return EFI_ERROR (Status) ? Status : EFI_NOT_FOUND;
}

// What this UEFI offers, for a report when no image was found.
STATIC VOID ListDisks (VOID)
{
  EFI_HANDLE *Handles;
  UINTN Count;
  if (EFI_ERROR (gBS->LocateHandleBuffer (ByProtocol, &gEfiBlockIoProtocolGuid, NULL, &Count, &Handles))) {
    Print (L"B2L chain: no BlockIo handles at all\r\n");
    return;
  }
  Print (L"B2L chain: %u BlockIo handles\r\n", (UINT32)Count);
  for (UINTN I = 0; I < Count; I++) {
    EFI_BLOCK_IO_PROTOCOL *Block;
    UINT8 Head[8];
    EFI_STATUS Read = EFI_NO_MEDIA;
    if (EFI_ERROR (gBS->HandleProtocol (Handles[I], &gEfiBlockIoProtocolGuid, (VOID **)&Block))) continue;
    ZeroMem (Head, sizeof (Head));
    if (Block->Media->MediaPresent && Block->Media->BlockSize) Read = ReadBytes (Block, 0, sizeof (Head), Head);
    Print (L" %2u: %a bs %u align %u blocks %lu read %r head %02x%02x%02x%02x%02x%02x%02x%02x\r\n",
           (UINT32)I, Block->Media->LogicalPartition ? "part" : "disk",
           Block->Media->BlockSize, Block->Media->IoAlign, Block->Media->LastBlock + 1, Read,
           Head[0], Head[1], Head[2], Head[3], Head[4], Head[5], Head[6], Head[7]);
  }
  FreePool (Handles);
}

EFI_STATUS EFIAPI B2lChainMain (IN EFI_HANDLE ImageHandle, IN EFI_SYSTEM_TABLE *SystemTable)
{
  EFI_LOADED_IMAGE_PROTOCOL *Self;
  UINT8 *Field;
  UINTN FieldSize, MapSize = 0, MapKey, DescSize;
  UINT32 DescVersion;
  EFI_MEMORY_DESCRIPTOR *Map = NULL;
  EFI_STATUS Status;
  UINT64 StackProbe = (UINT64)(UINTN)&MapSize;

  Print (L"beyond2lte-ios chainloader\r\n");
  if (CurrentEl () != 1) {
    Print (L"B2L chain: running at EL%u, the image needs EL1; not starting\r\n", (UINT32)CurrentEl ());
    goto Wait;
  }
  if (EFI_ERROR (gBS->HandleProtocol (ImageHandle, &gEfiLoadedImageProtocolGuid, (VOID **)&Self)) ||
      Overlaps ((UINT64)(UINTN)Self->ImageBase, Self->ImageSize, FD_BASE, FD_SIZE) ||
      Overlaps (StackProbe - 0x100000, 0x110000, FD_BASE, FD_SIZE)) {
    Print (L"B2L chain: this program or its stack lies inside 0x%lx..0x%lx; not starting\r\n",
           FD_BASE, FD_BASE + FD_SIZE);
    goto Wait;
  }
  Status = FindImage (&Field, &FieldSize);
  if (EFI_ERROR (Status)) {
    Print (L"B2L chain: no beyond2lte-ios image found (%r). Is the SD card in?\r\n", Status);
    ListDisks ();
    gBS->Stall (20000000);
    goto Wait;
  }
  Print (L"B2L chain: leaving boot services, entering BootShim at 0x%lx\r\n", (UINT64)(UINTN)Field);
  gBS->Stall (1500000);
  for (UINTN Try = 0; Try < 8; Try++) {
    Status = gBS->GetMemoryMap (&MapSize, Map, &MapKey, &DescSize, &DescVersion);
    if (Status == EFI_BUFFER_TOO_SMALL) {
      if (Map != NULL) FreePool (Map);
      MapSize += 8 * DescSize;
      Map = AllocatePool (MapSize);
      if (Map == NULL) { Status = EFI_OUT_OF_RESOURCES; break; }
      continue;
    }
    if (EFI_ERROR (Status)) break;
    Status = gBS->ExitBootServices (ImageHandle, MapKey);
    if (!EFI_ERROR (Status)) {
      B2lJump ((UINT64)(UINTN)Field);   // does not return
    }
    // The map changed between the two calls: fetch it again.
  }
  Print (L"B2L chain: ExitBootServices failed: %r\r\n", Status);
Wait:
  Print (L"Returning to the boot menu in 10 s.\r\n");
  gBS->Stall (10000000);
  return EFI_ABORTED;
}
