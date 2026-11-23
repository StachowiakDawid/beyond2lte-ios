// SPDX-License-Identifier: BSD-2-Clause
// systemd-boot entries that need U-Boot itself: U-Boot does not let a
// program end its parent (systemd-boot), so leave a marker in RAM that
// survives a warm reset and reset. U-Boot's bootcmd (b2l_menu_request)
// finds the marker before it touches UFS and clears it.
//   no options    "B2LM": show the U-Boot boot menu
//   options ios   "B2LI": start iOS from the SD card (Mu UEFI hangs on a
//                 UFS controller U-Boot initialised, so no chainloading)
#include <Uefi.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Library/UefiRuntimeServicesTableLib.h>
#include <Library/UefiLib.h>
#include <Protocol/LoadedImage.h>

#define MARKER_ADDR  0x8F000000ULL
#define MARKER_MENU  0x4D4C3242U   // "B2LM"
#define MARKER_IOS   0x494C3242U   // "B2LI"

// TRUE if the entry's options (UCS-2, from systemd-boot) start with "ios".
STATIC BOOLEAN WantsIos (EFI_HANDLE ImageHandle)
{
  EFI_LOADED_IMAGE_PROTOCOL *Self;
  CONST CHAR16 *O;
  UINTN Chars;
  if (EFI_ERROR (gBS->HandleProtocol (ImageHandle, &gEfiLoadedImageProtocolGuid, (VOID **)&Self)) ||
      Self->LoadOptions == NULL) return FALSE;
  O = Self->LoadOptions;
  Chars = Self->LoadOptionsSize / sizeof (CHAR16);
  while (Chars > 0 && *O == L' ') { O++; Chars--; }
  return Chars >= 3 && (O[0] | 0x20) == L'i' && (O[1] | 0x20) == L'o' && (O[2] | 0x20) == L's';
}

EFI_STATUS EFIAPI B2lUbootMenuMain (IN EFI_HANDLE ImageHandle, IN EFI_SYSTEM_TABLE *SystemTable)
{
  EFI_PHYSICAL_ADDRESS Page = MARKER_ADDR;
  volatile UINT32 *Marker;
  EFI_STATUS Status;
  BOOLEAN Ios = WantsIos (ImageHandle);
  UINT32 Want = Ios ? MARKER_IOS : MARKER_MENU;

  // Own the page first, so nothing of U-Boot's lives there.
  Status = gBS->AllocatePages (AllocateAddress, EfiLoaderData, 1, &Page);
  if (EFI_ERROR (Status)) {
    Print (L"Back to U-Boot menu: 0x%lx is in use (%r); not resetting.\r\n", MARKER_ADDR, Status);
    gBS->Stall (5000000);
    return Status;
  }
  Marker = (volatile UINT32 *)(UINTN)MARKER_ADDR;
  Marker[0] = Want;
  Marker[1] = ~Want;
  // Write the line back to RAM before the reset.
  __asm__ volatile ("dc civac, %0\n\tdsb sy" : : "r" (MARKER_ADDR) : "memory");
  Print (Ios ? L"Restarting into beyond2lte-ios (SD card)...\r\n" : L"Restarting into the U-Boot menu...\r\n");
  gBS->Stall (500000);
  gRT->ResetSystem (EfiResetWarm, EFI_SUCCESS, 0, NULL);
  return EFI_DEVICE_ERROR;
}
