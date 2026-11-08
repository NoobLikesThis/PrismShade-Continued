#pragma once

// Shared contract between the kernel memory provider and its user-mode caller.
//
// Hyperion runs in user mode.  Everything the manual mapper does today --
// NtOpenProcess, NtAllocateVirtualMemory, NtWriteVirtualMemory,
// NtProtectVirtualMemory, NtQueryVirtualMemory -- is a user-mode syscall and can
// be observed, filtered or refused at that layer.  This driver performs the same
// four memory operations from ring 0 through Zw*, where the user-mode component
// never sees the call: no handle to the target is held in our process, no
// ntdll stub runs, and no user-mode hook is on the path.
//
// It deliberately does NOT create threads, patch code or hook anything.  It is
// a memory primitive: allocate, copy in, copy out, re-protect, free.

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define PSD_DEVICE_NAME L"\\Device\\DxCache"
#define PSD_LINK_NAME   L"\\DosDevices\\DxCache"
#define PSD_USER_PATH   L"\\\\.\\DxCache"

#ifndef CTL_CODE
#define CTL_CODE(device, function, method, access) \
   (((device) << 16) | ((access) << 14) | ((function) << 2) | (method))
#endif

#define PSD_FUNCTION_BASE 0x880

#define IOCTL_PSD_ALLOC  CTL_CODE(FILE_DEVICE_UNKNOWN, PSD_FUNCTION_BASE + 0, 0 /* METHOD_BUFFERED */, 0)
#define IOCTL_PSD_WRITE  CTL_CODE(FILE_DEVICE_UNKNOWN, PSD_FUNCTION_BASE + 1, 0, 0)
#define IOCTL_PSD_READ   CTL_CODE(FILE_DEVICE_UNKNOWN, PSD_FUNCTION_BASE + 2, 0, 0)
#define IOCTL_PSD_PROTECT CTL_CODE(FILE_DEVICE_UNKNOWN, PSD_FUNCTION_BASE + 3, 0, 0)
#define IOCTL_PSD_FREE   CTL_CODE(FILE_DEVICE_UNKNOWN, PSD_FUNCTION_BASE + 4, 0, 0)
#define IOCTL_PSD_PING   CTL_CODE(FILE_DEVICE_UNKNOWN, PSD_FUNCTION_BASE + 5, 0, 0)

typedef struct _PSD_REQUEST {
   uint32_t pid;       // target process id
   uint32_t protect;   // PAGE_* constant for ALLOC / PROTECT
   uint64_t address;   // target address for WRITE / READ / PROTECT / FREE
   uint64_t size;      // byte count
} PSD_REQUEST;

typedef struct _PSD_RESPONSE {
   int32_t  status;    // NTSTATUS mirror (0 = STATUS_SUCCESS)
   uint32_t pad;
   uint64_t address;   // base returned by ALLOC
} PSD_RESPONSE;

#ifdef __cplusplus
}
#endif
