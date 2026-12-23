// SPDX-License-Identifier: GPL-2.0-only
#ifndef EFILIB_H
#define EFILIB_H
#include <efi.h>
extern EFI_BOOT_SERVICES *BS;
extern EFI_GUID EfiDtbTableGuid, LoadedImageProtocol;
void Print(const char16_t *fmt, ...);
void InitializeLib(EFI_HANDLE image, EFI_SYSTEM_TABLE *table);
EFI_STATUS LibGetSystemConfigurationTable(EFI_GUID *guid, VOID **data);
EFI_MEMORY_DESCRIPTOR *LibMemoryMap(UINTN *, UINTN *, UINTN *, UINT32 *);
void FreePool(void *);
#endif
