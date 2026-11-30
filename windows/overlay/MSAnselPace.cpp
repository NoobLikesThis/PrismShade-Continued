#include "MSAnselPace.h"

#include <windows.h>

#include <cstring>

namespace prismshade::windows {
namespace {

using SleepFn = void(WINAPI *)(DWORD);
using WaitFn = DWORD(WINAPI *)(HANDLE, DWORD);
using WaitExFn = DWORD(WINAPI *)(HANDLE, DWORD, BOOL);

SleepFn g_sleep = nullptr;
WaitFn g_wait = nullptr;
WaitExFn g_waitEx = nullptr;
DWORD g_period = 6;

// Only waits in the 60 Hz band are clamped. A longer wait is the module idling,
// and pulling it down to the refresh period would spin a thread for nothing.
bool in_loop_band(DWORD milliseconds)
{
   return milliseconds >= 8 && milliseconds <= 40;
}

void WINAPI paced_sleep(DWORD milliseconds)
{
   if (in_loop_band(milliseconds) && milliseconds > g_period) milliseconds = g_period;
   if (g_sleep != nullptr) g_sleep(milliseconds);
}

DWORD WINAPI paced_wait(HANDLE handle, DWORD milliseconds)
{
   if (milliseconds != INFINITE && in_loop_band(milliseconds) && milliseconds > g_period) {
      milliseconds = g_period;
   }
   return g_wait != nullptr ? g_wait(handle, milliseconds) : WAIT_FAILED;
}

DWORD WINAPI paced_wait_ex(HANDLE handle, DWORD milliseconds, BOOL alertable)
{
   if (milliseconds != INFINITE && in_loop_band(milliseconds) && milliseconds > g_period) {
      milliseconds = g_period;
   }
   return g_waitEx != nullptr ? g_waitEx(handle, milliseconds, alertable) : WAIT_FAILED;
}

bool patch_imports(HMODULE module)
{
   auto *base = reinterpret_cast<unsigned char *>(module);
   const auto *dos = reinterpret_cast<const IMAGE_DOS_HEADER *>(base);
   if (dos->e_magic != IMAGE_DOS_SIGNATURE) return false;
   const auto *nt = reinterpret_cast<const IMAGE_NT_HEADERS *>(base + dos->e_lfanew);
   if (nt->Signature != IMAGE_NT_SIGNATURE) return false;
   const auto &directory = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
   if (directory.VirtualAddress == 0 || directory.Size == 0) return false;
   auto *descriptor = reinterpret_cast<IMAGE_IMPORT_DESCRIPTOR *>(base + directory.VirtualAddress);
   bool patched = false;
   for (; descriptor->Name != 0; ++descriptor) {
      auto *thunk = reinterpret_cast<IMAGE_THUNK_DATA *>(
         base + (descriptor->OriginalFirstThunk != 0 ? descriptor->OriginalFirstThunk : descriptor->FirstThunk));
      auto *slot = reinterpret_cast<IMAGE_THUNK_DATA *>(base + descriptor->FirstThunk);
      for (; thunk->u1.AddressOfData != 0; ++thunk, ++slot) {
         if ((thunk->u1.Ordinal & IMAGE_ORDINAL_FLAG) != 0) continue;
         const auto *import = reinterpret_cast<const IMAGE_IMPORT_BY_NAME *>(base + thunk->u1.AddressOfData);
         const char *text = reinterpret_cast<const char *>(import->Name);
         void *replacement = nullptr;
         if (std::strcmp(text, "Sleep") == 0) replacement = reinterpret_cast<void *>(&paced_sleep);
         else if (std::strcmp(text, "WaitForSingleObject") == 0) replacement = reinterpret_cast<void *>(&paced_wait);
         else if (std::strcmp(text, "WaitForSingleObjectEx") == 0) replacement = reinterpret_cast<void *>(&paced_wait_ex);
         if (replacement == nullptr) continue;
         DWORD previous = 0;
         if (!VirtualProtect(&slot->u1.Function, sizeof(void *), PAGE_READWRITE, &previous)) continue;
         slot->u1.Function = reinterpret_cast<ULONG_PTR>(replacement);
         VirtualProtect(&slot->u1.Function, sizeof(void *), previous, &previous);
         patched = true;
      }
   }
   return patched;
}

} // namespace

bool pace_ansel(unsigned int refreshHz)
{
   static HMODULE patched = nullptr;
   HMODULE module = GetModuleHandleW(L"NvCamera64.dll");
   if (module == nullptr || module == patched) return false;
   HMODULE kernel = GetModuleHandleW(L"kernel32.dll");
   if (kernel == nullptr) return false;
   g_sleep = reinterpret_cast<SleepFn>(GetProcAddress(kernel, "Sleep"));
   g_wait = reinterpret_cast<WaitFn>(GetProcAddress(kernel, "WaitForSingleObject"));
   g_waitEx = reinterpret_cast<WaitExFn>(GetProcAddress(kernel, "WaitForSingleObjectEx"));
   if (g_sleep == nullptr || g_wait == nullptr || g_waitEx == nullptr) return false;
   g_period = refreshHz != 0 ? (1000u + refreshHz - 1) / refreshHz : 6u;
   if (g_period == 0) g_period = 1;
   if (!patch_imports(module)) return false;
   patched = module;
   return true;
}

} // namespace prismshade::windows
