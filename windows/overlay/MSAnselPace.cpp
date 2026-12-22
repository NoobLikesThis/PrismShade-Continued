#include "MSAnselPace.h"

#include <windows.h>

#include <cstring>
#include <vector>

namespace prismshade::windows {
namespace {

using SleepFn = void(WINAPI *)(DWORD);

SleepFn g_sleep = nullptr;
DWORD g_period = 6;
HMODULE g_module = nullptr;
bool g_patched = false;
std::vector<ULONG_PTR *> g_slots;
std::vector<ULONG_PTR> g_originals;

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

struct PageSearch {
   HWND self;
   bool found;
};

BOOL CALLBACK page_window(HWND candidate, LPARAM data)
{
   auto *search = reinterpret_cast<PageSearch *>(data);
   if (candidate == search->self) return TRUE;
   DWORD owner = 0;
   GetWindowThreadProcessId(candidate, &owner);
   if (owner != GetCurrentProcessId()) return TRUE;
   if (!IsWindowVisible(candidate)) return TRUE;
   wchar_t className[64]{};
   if (GetClassNameW(candidate, className, 64) != 0 && wcscmp(className, L"IME") == 0) return TRUE;
   RECT bounds{};
   if (!GetWindowRect(candidate, &bounds)) return TRUE;
   if (bounds.right - bounds.left < 64 || bounds.bottom - bounds.top < 64) return TRUE;
   search->found = true;
   return FALSE;
}

bool ansel_page_open(HWND self)
{
   PageSearch search{self, false};
   EnumWindows(page_window, reinterpret_cast<LPARAM>(&search));
   return search.found;
}

bool collect_sleep_slots(HMODULE module)
{
   auto *base = reinterpret_cast<unsigned char *>(module);
   const auto *dos = reinterpret_cast<const IMAGE_DOS_HEADER *>(base);
   if (dos->e_magic != IMAGE_DOS_SIGNATURE) return false;
   const auto *nt = reinterpret_cast<const IMAGE_NT_HEADERS *>(base + dos->e_lfanew);
   if (nt->Signature != IMAGE_NT_SIGNATURE) return false;
   const auto &directory = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
   if (directory.VirtualAddress == 0 || directory.Size == 0) return false;
   auto *descriptor = reinterpret_cast<IMAGE_IMPORT_DESCRIPTOR *>(base + directory.VirtualAddress);
   for (; descriptor->Name != 0; ++descriptor) {
      auto *thunk = reinterpret_cast<IMAGE_THUNK_DATA *>(
         base + (descriptor->OriginalFirstThunk != 0 ? descriptor->OriginalFirstThunk : descriptor->FirstThunk));
      auto *slot = reinterpret_cast<IMAGE_THUNK_DATA *>(base + descriptor->FirstThunk);
      for (; thunk->u1.AddressOfData != 0; ++thunk, ++slot) {
         if ((thunk->u1.Ordinal & IMAGE_ORDINAL_FLAG) != 0) continue;
         const auto *import = reinterpret_cast<const IMAGE_IMPORT_BY_NAME *>(base + thunk->u1.AddressOfData);
         if (std::strcmp(reinterpret_cast<const char *>(import->Name), "Sleep") != 0) continue;
         g_slots.push_back(&slot->u1.Function);
         g_originals.push_back(slot->u1.Function);
      }
   }
   return !g_slots.empty();
}

void write_slot(ULONG_PTR *slot, ULONG_PTR value)
{
   DWORD previous = 0;
   if (!VirtualProtect(slot, sizeof(ULONG_PTR), PAGE_READWRITE, &previous)) return;
   *slot = value;
   VirtualProtect(slot, sizeof(ULONG_PTR), previous, &previous);
}

} // namespace

bool ansel_page_visible(void *selfWindow)
{
   if (GetModuleHandleW(L"NvCamera64.dll") == nullptr) return false;
   return ansel_page_open(static_cast<HWND>(selfWindow));
}

bool pace_ansel(unsigned int refreshHz, void *selfWindow)
{
   HMODULE module = GetModuleHandleW(L"NvCamera64.dll");
   if (module == nullptr) {
      if (g_patched) {
         for (std::size_t i = 0; i < g_slots.size(); ++i) write_slot(g_slots[i], g_originals[i]);
         g_patched = false;
      }
      g_module = nullptr;
      g_slots.clear();
      g_originals.clear();
      return false;
   }
   if (module != g_module) {
      g_module = module;
      g_patched = false;
      g_slots.clear();
      g_originals.clear();
   }
   HMODULE kernel = GetModuleHandleW(L"kernel32.dll");
   if (kernel == nullptr) return false;
   if (g_sleep == nullptr) g_sleep = reinterpret_cast<SleepFn>(GetProcAddress(kernel, "Sleep"));
   if (g_sleep == nullptr) return false;

   const bool open = ansel_page_open(static_cast<HWND>(selfWindow));
   if (open && !g_patched) {
      if (!collect_sleep_slots(module)) return false;
      g_period = refreshHz != 0 ? (1000u + refreshHz - 1) / refreshHz : 6u;
      if (g_period == 0) g_period = 1;
      for (ULONG_PTR *slot : g_slots) write_slot(slot, reinterpret_cast<ULONG_PTR>(&paced_sleep));
      g_patched = true;
      return true;
   }
   if (!open && g_patched) {
      for (std::size_t i = 0; i < g_slots.size(); ++i) write_slot(g_slots[i], g_originals[i]);
      g_patched = false;
      return true;
   }
   return false;
}

} // namespace prismshade::windows
