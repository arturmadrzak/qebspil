// SPDX-License-Identifier: GPL-2.0-only
#ifndef EFI_H
#define EFI_H
#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include <uchar.h>
typedef void VOID;
typedef uint64_t EFI_STATUS;
typedef uint64_t EFI_PHYSICAL_ADDRESS;
typedef size_t UINTN;
typedef uint8_t UINT8;
typedef uint16_t UINT16;
typedef uint32_t UINT32;
typedef uint64_t UINT64;
typedef bool BOOLEAN;
typedef struct { uint32_t Data1; uint16_t Data2, Data3; uint8_t Data4[8]; } EFI_GUID;
typedef void EFI_LOADED_IMAGE_PROTOCOL;
typedef void *EFI_FILE_HANDLE;
typedef void *EFI_EVENT;
#define EFIERR(n) (UINT64_C(0x8000000000000000) | (n))
#define EFI_SUCCESS 0
#define TRUE true
#define FALSE false
#define EFI_LOAD_ERROR EFIERR(1)
#define EFI_INVALID_PARAMETER EFIERR(2)
#define EFI_NOT_FOUND EFIERR(14)
#define EFI_UNSUPPORTED EFIERR(3)
#define EFI_NOT_READY EFIERR(6)
#define EFI_VOLUME_CORRUPTED EFIERR(10)
#define EFI_DEVICE_ERROR EFIERR(7)
#define EFI_ERROR(s) ((int64_t)(s) < 0)

#define EFI_PAGE_SIZE 4096
#define EFI_MEMORY_WP UINT64_C(0x1000)
#define EFI_MEMORY_RP UINT64_C(0x2000)
#define EFI_MEMORY_RO UINT64_C(0x20000)
#define EfiMemoryMappedIO 11
typedef struct {
	UINT32 Type;
	EFI_PHYSICAL_ADDRESS PhysicalStart, VirtualStart;
	UINT64 NumberOfPages, Attribute;
} EFI_MEMORY_DESCRIPTOR;
typedef void *EFI_HANDLE;
typedef void EFI_SYSTEM_TABLE;
#define EFIAPI
typedef struct {
	UINT64 Signature;
	UINT32 Revision, HeaderSize, CRC32, Reserved;
} EFI_TABLE_HEADER;
typedef struct {
	EFI_STATUS (*Stall)(UINTN us);
	EFI_STATUS (*HandleProtocol)(EFI_HANDLE, EFI_GUID *, VOID **);
} EFI_BOOT_SERVICES;

#endif
