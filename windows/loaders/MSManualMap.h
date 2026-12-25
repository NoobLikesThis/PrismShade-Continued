#pragma once

#include "../platform/MSWin32.h"
#include <cstdint>
#include <filesystem>

// Manual‑map injector for PrismShade Windows.
// Provides the manual sub‑command for prismshade‑injector.exe and the
// runtime exports that the manual‑map runtime DLL must provide.
//
// The API is intentionally small: a `manual_map` helper that the injector can
// invoke and two runtime functions.
//
// Injection primitives go through the direct-syscall layer (MSNtSyscall.h), so
// no user-mode hook on OpenProcess / NtWriteVirtualMemory / NtProtectVirtualMemory
// sees the operation.

namespace prismshade::windows {

// Payload written into the target process and passed as the `arg` pointer to
// the manual-map entry functions.  Both the injector and the DLL must agree on
// this layout (both are x64 MSVC, so packing is identical).
struct ManualMapArg {
   wchar_t eventName[128]; // name of the host-side completion event to set
   DWORD64 imageBase;      // remote base the DLL was mapped at
   DWORD   excDirRva;      // IMAGE_DIRECTORY_ENTRY_EXCEPTION VirtualAddress
   DWORD   excDirSize;     // IMAGE_DIRECTORY_ENTRY_EXCEPTION Size (bytes)
   DWORD   crtEntryRva;    // AddressOfEntryPoint (_DllMainCRTStartup) RVA
   DWORD64 eventHandle;    // reserved; zero means resolve the named event
   DWORD64 hookTargets[5]; // resolved d3d11/dxgi Present+Draw addresses in the target
   volatile DWORD stage;   // runtime writes its progress here, no CRT needed
   DWORD64 ntStub;         // executable NtQueryVirtualMemory stub inside the target (0 = none)
   DWORD   bringUp;        // 1 = live depth bring-up: publishers stay off
   DWORD64 factoryTarget;  // target-build dxgi!CreateDXGIFactory1 (0 = none)
   DWORD64 pdataFn;        // ntdll!RtlAddFunctionTable in the target (0 = none)
   DWORD64 pdataTable;     // remote base + exception directory RVA
   DWORD   pdataCount;     // RUNTIME_FUNCTION entry count
   DWORD64 bridgeBase;     // RW page the runtime stores depth frames into (0 = none)
   DWORD   bridgeSize;     // bytes committed at bridgeBase
   DWORD64 trampolineBase; // RWX page within rel32 range of hookTargets[0] (0 = none)
   DWORD   trampolineSize; // bytes committed at trampolineBase
   DWORD64 swapchainObject; // live IDXGISwapChain found externally (0 = none)
   DWORD   patchSwapchain; // 1 = install the Present hook; 0 = map only, touch nothing
   DWORD   hookLimit;      // how many of the five sites to hook (0 = none)
   DWORD   stopStage;      // bring-up bisect: capture_start returns after this step (0 = run it all)
   DWORD   bodyStage;      // detour bisect: 1 = stamp+original, 2 = +COM, 3 = +readback, 4 = full
   DWORD   structSize;     // sizeof(ManualMapArg) from the mapper; 0 = host built before this field
   DWORD   sampleOnPresent; // 1 = score depth candidates every Present, not only at the sky pass
   DWORD64 contextObject;  // first candidate context object found by the host
   DWORD   contextCount;   // how many candidates are in contextObjects
   DWORD   reserved0;      // padding to 8
   DWORD64 contextObjects[8]; // every candidate, so the runtime can try them all
   DWORD64 swapchainObjects[8]; // every object whose table is dxgi's swapchain vtable
   DWORD   swapchainObjectCount;
   DWORD   reserved1;
   DWORD64 factoryObjects[8];   // IDXGIFactory instances whose CreateSwapChain slots are dxgi code
   DWORD   factoryCount;
};

// Exported from PrismShadeRuntime.dll
extern "C" __declspec(dllexport) DWORD WINAPI DxCacheBegin(void *);
extern "C" __declspec(dllexport) DWORD WINAPI DxCacheEnd(void *);

// Helper that the injector calls to deliver the manual map. The caller owns
// `process` and must have granted PROCESS_VM_OPERATION | PROCESS_VM_READ |
// PROCESS_VM_WRITE; no thread-creation right is needed.
bool manual_map(HANDLE process, const std::filesystem::path &dllPath, bool start);

// Finds the client's live IDXGISwapChain by scanning for a method table whose
// Present slot is the build's own dxgi code.  The load route needs the object but
// not a mapping, so this is the scanner without the image work around it.
bool manual_map_find_swapchain(DWORD pid, std::uint64_t *swapchain);
// Exact Present RVA of this machine's System32 dxgi, measured by a probe chain.
// Returns 0 when this process has a foreign dxgi loaded (the kit's proxy).
DWORD64 manual_map_probe_present_rva();

// Re-arm the clear entry that already carries this module.  The producer publishes
// only while that entry is patched, so a host that sees the section go quiet asks
// for another window instead of re-mapping an image the client already has.
bool manual_map_rearm_clear(DWORD pid);

// Opens the target through NtOpenProcess with the minimal mask and performs the
// same map. Preferred by the controller: the process handle is created and
// destroyed inside one call instead of living in the caller.
bool manual_map_pid(DWORD pid, const std::filesystem::path &dllPath, bool start,
   std::uint64_t expectedCreation = 0, bool bringUp = false);

// Address inside the target where the mapped runtime writes its progress word
// (0 address returned when no mapping is registered for that pid).
bool manual_map_progress_address(DWORD pid, std::uintptr_t *address);

// Address and size of the bridge page committed in the target, so the injector
// can read frames with ReadProcessMemory and hold nothing inside the client.
bool manual_map_bridge_address(DWORD pid, std::uintptr_t *address, DWORD *size);

// Second pass over a client that is already mapped: wait, find the device-context
// objects again (the renderer creates its own after load), and repoint each one's
// vptr at a table whose clear slot is the producer's detour.  Only heap pointers are
// written and this process does the writing, so the client's module stays untouched.
bool manual_map_rehunt(DWORD pid, DWORD waitMs);

// Arms an execute breakpoint on the clear entry in every thread of a live client,
// after the producer has installed its vectored handler.  No byte of any module is
// written: the only state touched is a debug register in each thread context.
bool manual_map_arm_break(DWORD pid, DWORD waitMs);

// Delivers a module with LoadLibraryW run from a cave inside a module the client
// already maps.  No unbacked image, no page of our own, and the load is a normal
// loader entry - the shape that survives where a manual map does not.
bool manual_map_load_library(DWORD pid, const std::filesystem::path &dllPath,
   std::uintptr_t *outBase);

// Brings the depth stub up after any delivery that leaves a real module in the
// client: commits the argument page and the bridge page, starts the stub's own
// entry, and writes the bridge address where the host can read it.  Only runs when
// PRISMSHADE_BRINGUP=1.
bool manual_map_bringup_stub(DWORD pid);

// Maps an image section created in THIS process into the client with
// NtMapViewOfSection.  The client's NtCreateSection detour only inspects creates it
// performs itself, so nothing here meets it: no LoadLibrary, no create in the target.
bool manual_map_section(DWORD pid, const std::filesystem::path &dllPath,
   std::uintptr_t *outBase);

// Brings the stub up after a section map.  The entry is base + the file's export
// RVA: a section view has no module-list entry to resolve a name through.
bool manual_map_bringup_section(DWORD pid, std::uintptr_t imageBase,
   const std::filesystem::path &dllPath);

// MV's delivery: image section from a system DLL, our image written over its
// pages, host header page left intact.
bool manual_map_disguised(DWORD pid, const std::filesystem::path &stubPath,
   const std::filesystem::path &hostPath, std::uintptr_t *outBase);

// Writes the exported body into the live d3d11 slot from the host: no thread in
// the client, seeds the bridge and the original pointer through the image's
// exported seed struct first.
bool manual_map_patch_om(DWORD pid, std::uintptr_t imageBase,
   const std::filesystem::path &stubPath, std::size_t slotIndex = 33,
   bool restore = false);

// Set when the disguised-image guard refuses an image because an executable
// section reaches Hyperion's 0xA000 scan floor.  The host exits with
// manual_map_detection_exit_code() and prints manual_map_detection_message().
bool manual_map_detection_triggered();
std::uint32_t manual_map_detection_exit_code();
const wchar_t *manual_map_detection_message();
void manual_map_clear_detection();

} // namespace prismshade::windows
