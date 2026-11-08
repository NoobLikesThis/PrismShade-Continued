#pragma once

#include "../platform/MSWin32.h"

// Direct NT syscall layer.
//
// Hyperion and BE-class anti-cheats inline-hook ntdll exports and watch the
// user-mode callbacks behind OpenProcess / WriteProcessMemory / VirtualProtectEx.
// The injector resolves the system service numbers (SSNs) from the on-disk copy
// of ntdll.dll — a clean file that no in-process hook has touched — and emits
// its own "mov r10, rcx; mov eax, ssn; syscall; ret" stubs in a private page.
// Calls therefore reach the kernel without crossing any user-mode hook.
//
// Only the primitives the manual mapper needs are exposed here. Everything is
// x64 Windows; the stub layout assumes the Windows x64 calling convention.

namespace prismshade::windows::nt {

using NtStatus = LONG;

// Minimal NT ABI types. The SDK's winternl.h defines these incompletely and
// drags in a lot of unrelated declarations, so they are declared locally.
struct UnicodeString {
   USHORT Length;
   USHORT MaximumLength;
   PWSTR  Buffer;
};

struct ObjectAttributes {
   ULONG          Length;
   HANDLE         RootDirectory;
   UnicodeString *ObjectName;
   ULONG          Attributes;
   PVOID          SecurityDescriptor;
   PVOID          SecurityQualityOfService;
};

struct ClientId {
   HANDLE UniqueProcess;
   HANDLE UniqueThread;
};

struct IoStatusBlock {
   union {
      NtStatus Status;
      PVOID    Pointer;
   };
   ULONG_PTR Information;
};

inline bool succeeded(NtStatus status)
{
   return status >= 0;
}

// Resolve every SSN and build the stub page. Safe to call repeatedly; the work
// happens once. Returns false if ntdll could not be parsed (no calls should be
// attempted after a failure).
bool initialize();

// Handle helpers. Both return nullptr on failure.
HANDLE open_process(DWORD pid, ACCESS_MASK access);
HANDLE open_thread(DWORD tid, ACCESS_MASK access);

// Kernel and memory primitives.
NtStatus NtClose(HANDLE handle);
NtStatus NtCreateSection(PHANDLE section, ACCESS_MASK access,
   ObjectAttributes *attributes, PLARGE_INTEGER maximumSize,
   ULONG pageAttributes, ULONG sectionAttributes, HANDLE file);
NtStatus NtMapViewOfSection(HANDLE section, HANDLE process, PVOID *baseAddress,
   ULONG_PTR zeroBits, SIZE_T commitSize, PLARGE_INTEGER sectionOffset,
   PSIZE_T viewSize, DWORD inheritDisposition, ULONG allocationType,
   ULONG win32Protect);
NtStatus NtUnmapViewOfSection(HANDLE process, PVOID baseAddress);
NtStatus NtWriteVirtualMemory(HANDLE process, PVOID baseAddress,
   const void *buffer, SIZE_T size, PSIZE_T written);
NtStatus NtReadVirtualMemory(HANDLE process, PVOID baseAddress,
   void *buffer, SIZE_T size, PSIZE_T read);
NtStatus NtProtectVirtualMemory(HANDLE process, PVOID *baseAddress,
   PSIZE_T regionSize, ULONG newProtect, PULONG oldProtect);
NtStatus NtAllocateVirtualMemory(HANDLE process, PVOID *baseAddress,
   ULONG_PTR zeroBits, PSIZE_T regionSize, ULONG allocationType, ULONG protect);
NtStatus NtFreeVirtualMemory(HANDLE process, PVOID *baseAddress,
   PSIZE_T regionSize, ULONG freeType);
// Copies the raw stubs the runtime installs as its memory shim, in this order:
// query, protect, allocate, free, terminate-thread.  The last one lets injected
// code leave a borrowed worker without returning into pool bookkeeping.
// Returns the number written (0 on failure).
std::size_t memory_stub_table(void **out, std::size_t capacity);
// Raw bytes of the NtQueryVirtualMemory stub, for delivery into another
// process: a guarded target kills the thread on the first ntdll call made from
// injected code, so the runtime needs its own syscall instruction.
const void *query_virtual_memory_stub(std::size_t *length);
NtStatus NtSuspendThread(HANDLE thread, PULONG previousCount);
NtStatus NtResumeThread(HANDLE thread, PULONG previousCount);
NtStatus NtGetContextThread(HANDLE thread, PCONTEXT context);
NtStatus NtSetContextThread(HANDLE thread, PCONTEXT context);

} // namespace prismshade::windows::nt
