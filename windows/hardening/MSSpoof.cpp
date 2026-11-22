#include "MSSpoof.h"

#include <cstdio>

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#if defined(PRISMSHADE_SPOOF) && PRISMSHADE_SPOOF

namespace prismshade::windows::spoof {
namespace {

// Documented by the OS but not by a header we can include here.
constexpr ULONG kThreadHideFromDebugger = 17;
constexpr ULONG kProcessDebugPort = 7;
constexpr ULONG kProcessDebugObject = 30;
constexpr ULONG kProcessDebugFlags = 31;

using NtSetInformationThreadFn = LONG(NTAPI *)(HANDLE, ULONG, void *, ULONG);
using NtQueryInformationProcessFn = LONG(NTAPI *)(HANDLE, ULONG, void *, ULONG, ULONG *);

struct PEBView {
   unsigned char pad0[2];
   unsigned char beingDebugged;
   unsigned char pad1[1];
};

// A debugger attached at start, or one that asked to be notified, is the whole
// point of this. Either is treated as a machine that should not run this image.
bool debugger_attached(HMODULE ntdll)
{
   if (IsDebuggerPresent()) return true;

   BOOL remote = FALSE;
   if (CheckRemoteDebuggerPresent(GetCurrentProcess(), &remote) && remote) return true;

   const auto peb = reinterpret_cast<PEBView *>(__readgsqword(0x60));
   if (peb != nullptr && peb->beingDebugged != 0) return true;

   // NtGlobalFlag carries the loader's debug heap bits at 0xBC in the PEB on x64.
   const auto globalFlag = *reinterpret_cast<unsigned long *>(reinterpret_cast<unsigned char *>(peb) + 0xBC);
   if ((globalFlag & 0x70) != 0) return true;

   if (ntdll == nullptr) return false;

   const auto query = reinterpret_cast<NtQueryInformationProcessFn>(GetProcAddress(ntdll, "NtQueryInformationProcess"));
   if (query == nullptr) return false;

   ULONG_PTR port = 0;
   if (query(GetCurrentProcess(), kProcessDebugPort, &port, sizeof(port), nullptr) >= 0 && port != 0) return true;

   HANDLE object = nullptr;
   if (query(GetCurrentProcess(), kProcessDebugObject, &object, sizeof(object), nullptr) >= 0 && object != nullptr) {
      return true;
   }

   ULONG flags = 0;
   if (query(GetCurrentProcess(), kProcessDebugFlags, &flags, sizeof(flags), nullptr) >= 0 && flags == 0) {
      return true;   // no-debug flag cleared means a debugger owns the process
   }

   return false;
}

// A thread that has asked the OS to hide it gets no debug events, which is what
// stops a live attach from breaking in and reading state out of the loop.
void hide_thread(HMODULE ntdll)
{
   if (ntdll == nullptr) return;

   const auto set = reinterpret_cast<NtSetInformationThreadFn>(GetProcAddress(ntdll, "NtSetInformationThread"));
   if (set == nullptr) return;

   set(GetCurrentThread(), kThreadHideFromDebugger, nullptr, 0);
}

// Kernel debug registers hold the breakpoints a patcher sets before it starts
// stepping. Clearing them costs a debugger its first foothold.
void clear_hardware_breakpoints()
{
   CONTEXT context{};
   context.ContextFlags = CONTEXT_DEBUG_REGISTERS;

   if (!GetThreadContext(GetCurrentThread(), &context)) return;

   context.Dr0 = 0;
   context.Dr1 = 0;
   context.Dr2 = 0;
   context.Dr3 = 0;
   context.Dr6 = 0;
   context.Dr7 = 0;
   SetThreadContext(GetCurrentThread(), &context);
}

// The loader is done with the headers by the time this runs, so a dump taken after
// it has no section table, no imports and no entry point to point a disassembler at.
void erase_headers()
{
   auto base = reinterpret_cast<unsigned char *>(GetModuleHandleW(nullptr));
   if (base == nullptr) return;

   SYSTEM_INFO info{};
   GetSystemInfo(&info);
   const SIZE_T page = info.dwPageSize != 0 ? info.dwPageSize : 0x1000;

   DWORD previous = 0;
   if (!VirtualProtect(base, page, PAGE_READWRITE, &previous)) return;

   SecureZeroMemory(base, page);
   FlushInstructionCache(GetCurrentProcess(), base, page);

   DWORD ignored = 0;
   VirtualProtect(base, page, previous, &ignored);
}

} // namespace

bool enabled() { return true; }

void apply(const char *where)
{
   // Order matters: the checks run before the thread goes quiet, because a hidden
   // thread reports no debug events either way.
   const HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");

   if (debugger_attached(ntdll)) {
      std::fprintf(stderr, "%s: refusing to run under a debugger\n", where);
      ExitProcess(0);
   }

   hide_thread(ntdll);
   clear_hardware_breakpoints();
   erase_headers();
}

} // namespace prismshade::windows::spoof

#else

namespace prismshade::windows::spoof {

bool enabled() { return false; }

void apply(const char *) {}

} // namespace prismshade::windows::spoof

#endif
