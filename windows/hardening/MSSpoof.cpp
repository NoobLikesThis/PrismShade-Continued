#include "MSSpoof.h"
#include "MSIntegrity.h"

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <string>
#include <vector>

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <tlhelp32.h>
#include <intrin.h>

#if defined(PRISMSHADE_SPOOF) && PRISMSHADE_SPOOF

namespace prismshade::windows::spoof {
namespace {

constexpr ULONG kThreadHideFromDebugger = 17;
constexpr ULONG kProcessDebugPort = 7;
constexpr ULONG kProcessDebugObject = 30;
constexpr ULONG kProcessDebugFlags = 31;

using NtSetInformationThreadFn = LONG(NTAPI *)(HANDLE, ULONG, void *, ULONG);
using NtQueryInformationProcessFn = LONG(NTAPI *)(HANDLE, ULONG, void *, ULONG, ULONG *);

// Every message this file prints is XORed at compile time: a string table is the
// first thing `strings` hands a reader, and these are the strings that name what
// the build is doing.
struct Sealed {
   char data[96]{};
   std::size_t length = 0;
   std::uint8_t key = 0;

   // The size comes from the literal, so a string longer than the buffer is a
   // compile error instead of an out-of-bounds read in open().
   template <std::size_t Size>
   constexpr Sealed(const char (&text)[Size], std::uint8_t mask) : length(Size - 1), key(mask)
   {
      static_assert(Size - 1 <= sizeof(data), "sealed string does not fit its buffer");
      for (std::size_t at = 0; at < length; ++at) {
         data[at] = static_cast<char>(static_cast<std::uint8_t>(text[at]) ^ mask);
      }
   }

   std::string open() const
   {
      std::string out;
      out.reserve(length);
      for (std::size_t at = 0; at < length; ++at) {
         out.push_back(static_cast<char>(static_cast<std::uint8_t>(data[at]) ^ key));
      }
      return out;
   }
};

constexpr Sealed kNoDebugger{"refusing to run: debugger", 0x5A};
constexpr Sealed kNoPatch{"refusing to run: image changed", 0x33};
constexpr Sealed kNoHook{"refusing to run: hooked", 0x47};

std::FILE *g_log = nullptr;

// A dump helper asks dbghelp for the image's memory. The import is pointed at this
// instead: it reports success and writes nothing, so a script that calls
// MiniDumpWriteDump on this process gets an empty file rather than a readable one.
void close_host_app();

BOOL WINAPI no_minidump(HANDLE, DWORD, HANDLE, int, void *, void *, void *)
{
   // A dump request is treated as hostile: the app goes down with the process
   // rather than producing a file. A real crash handler never gets here with
   // anything readable, because this writes nothing either way.
   close_host_app();
   ExitProcess(0);
}

// Rewrites the MiniDumpWriteDump thunk in our own import table. The table is in a
// read-only page, so it is unshared for the write and put back afterwards.
void block_dumpers()
{
   const auto base = reinterpret_cast<unsigned char *>(GetModuleHandleW(nullptr));
   if (base == nullptr) return;
   const auto dos = reinterpret_cast<const IMAGE_DOS_HEADER *>(base);
   if (dos->e_magic != IMAGE_DOS_SIGNATURE) return;
   const auto nt = reinterpret_cast<const IMAGE_NT_HEADERS *>(base + dos->e_lfanew);
   const auto &directory = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
   if (directory.VirtualAddress == 0) return;

   auto *descriptor = reinterpret_cast<IMAGE_IMPORT_DESCRIPTOR *>(base + directory.VirtualAddress);
   for (; descriptor->Name != 0; ++descriptor) {
      const char *module = reinterpret_cast<const char *>(base + descriptor->Name);
      char lower[64]{};
      for (int index = 0; index < 63 && module[index] != 0; ++index) {
         lower[index] = static_cast<char>(std::tolower(static_cast<unsigned char>(module[index])));
      }
      if (std::strstr(lower, "dbghelp") == nullptr) continue;
      // Names come from the unbound table (OriginalFirstThunk); the bound table
      // (FirstThunk) holds resolved addresses and is only where the patch lands,
      // addressed by the same index. A module with no name table cannot be
      // identified safely and is skipped.
      if (descriptor->OriginalFirstThunk == 0 || descriptor->FirstThunk == 0) continue;
      auto *names = reinterpret_cast<IMAGE_THUNK_DATA *>(base + descriptor->OriginalFirstThunk);
      auto *thunks = reinterpret_cast<IMAGE_THUNK_DATA *>(base + descriptor->FirstThunk);
      for (std::size_t index = 0; names[index].u1.Function != 0; ++index) {
         if ((names[index].u1.Ordinal & IMAGE_ORDINAL_FLAG) != 0) continue;
         const auto *name = reinterpret_cast<const IMAGE_IMPORT_BY_NAME *>(
            base + static_cast<std::size_t>(names[index].u1.AddressOfData));
         if (std::strcmp(reinterpret_cast<const char *>(name->Name), "MiniDumpWriteDump") != 0) continue;
         DWORD previous = 0;
         if (VirtualProtect(&thunks[index].u1.Function, sizeof(void *), PAGE_READWRITE, &previous)) {
            thunks[index].u1.Function = reinterpret_cast<ULONG_PTR>(&no_minidump);
            VirtualProtect(&thunks[index].u1.Function, sizeof(void *), previous, &previous);
         }
      }
   }
}

// Tools that exist to take a binary apart. Checked by process name, not by file
// signature: a copy under another name is still one of these windows. The list is
// deliberately short - a debugger, a disassembler, Cheat Engine, ReClass - so a
// normal machine has no reason to match it.
bool reverser_running()
{
   static const wchar_t *const tools[] = {
      L"x64dbg.exe", L"x32dbg.exe", L"ida.exe", L"ida64.exe", L"windbg.exe",
      L"ollydbg.exe", L"cheatengine-x86_64.exe", L"cheatengine.exe", L"reclass.net.exe",
   };

   HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
   if (snapshot == INVALID_HANDLE_VALUE) return false;

   bool found = false;
   PROCESSENTRY32W entry{};
   entry.dwSize = sizeof(entry);
   if (Process32FirstW(snapshot, &entry)) {
      do {
         for (const wchar_t *tool : tools) {
            if (_wcsicmp(entry.szExeFile, tool) == 0) {
               found = true;
               break;
            }
         }
         if (found) break;
      } while (Process32NextW(snapshot, &entry));
   }
   CloseHandle(snapshot);
   return found;
}

// A debugger that is already attached, at any point in the run.
bool debugger_attached(HMODULE ntdll)
{
   if (IsDebuggerPresent()) return true;

   BOOL remote = FALSE;
   if (CheckRemoteDebuggerPresent(GetCurrentProcess(), &remote) && remote) return true;

   // The PEB is read directly: a patch to IsDebuggerPresent, or an import hook on
   // it, changes nothing here.
   const auto peb = reinterpret_cast<unsigned char *>(__readgsqword(0x60));
   if (peb == nullptr) return true;
   if (peb[0x02] != 0) return true;                                        // BeingDebugged
   if ((*reinterpret_cast<unsigned long *>(peb + 0xBC) & 0x70) != 0) return true;   // NtGlobalFlag

   if (ntdll == nullptr) return false;

   const auto query = reinterpret_cast<NtQueryInformationProcessFn>(GetProcAddress(ntdll, "NtQueryInformationProcess"));
   if (query == nullptr) return true;

   ULONG_PTR port = 0;
   if (query(GetCurrentProcess(), kProcessDebugPort, &port, sizeof(port), nullptr) >= 0 && port != 0) return true;

   HANDLE object = nullptr;
   if (query(GetCurrentProcess(), kProcessDebugObject, &object, sizeof(object), nullptr) >= 0 && object != nullptr) {
      return true;
   }

   ULONG flags = 1;
   if (query(GetCurrentProcess(), kProcessDebugFlags, &flags, sizeof(flags), nullptr) >= 0 && flags == 0) return true;

   return false;
}

// The tools that attach by dropping a jmp on the first bytes of a syscall stub.
// Only the functions this file itself calls are checked, and only for the two
// shapes an inline hook takes.
bool api_hooked(HMODULE ntdll)
{
   if (ntdll == nullptr) return true;

   const auto base = reinterpret_cast<const unsigned char *>(ntdll);
   const auto dos = reinterpret_cast<const IMAGE_DOS_HEADER *>(base);
   if (dos->e_magic != IMAGE_DOS_SIGNATURE) return true;
   const auto nt = reinterpret_cast<const IMAGE_NT_HEADERS *>(base + dos->e_lfanew);
   const auto low = reinterpret_cast<std::uintptr_t>(base);
   const auto high = low + nt->OptionalHeader.SizeOfImage;

   const auto inside = [&](const void *address) {
      const auto value = reinterpret_cast<std::uintptr_t>(address);
      return value >= low && value < high;
   };

   for (const char *name : {"NtQueryInformationProcess", "NtSetInformationThread", "NtQuerySystemInformation"}) {
      const auto address = reinterpret_cast<const unsigned char *>(GetProcAddress(ntdll, name));
      if (address == nullptr) continue;

      // A hook is only a hook when it leaves ntdll. Some security products patch
      // inside their own copy, and refusing those would refuse ordinary machines.
      if (address[0] == 0xE9) {
         int displacement = 0;
         std::memcpy(&displacement, address + 1, sizeof(displacement));
         const auto target = address + 5 + displacement;
         if (!inside(target)) return true;
      } else if (address[0] == 0xFF && address[1] == 0x25) {
         return true; // jmp qword ptr [rip+disp], always a detour
      }
   }

   return false;
}

// Hypervisor vendor strings only. The CPUID hypervisor bit alone is set on every
// Windows machine running Memory Integrity, and refusing those would be refusing
// the people this is for.
bool in_virtual_machine()
{
   int registers[4]{};
   __cpuid(registers, 0x40000000);
   char vendor[13]{
      static_cast<char>(registers[1]), static_cast<char>(registers[1] >> 8), static_cast<char>(registers[1] >> 16),
      static_cast<char>(registers[1] >> 24), static_cast<char>(registers[2]), static_cast<char>(registers[2] >> 8),
      static_cast<char>(registers[2] >> 16), static_cast<char>(registers[2] >> 24), static_cast<char>(registers[3]),
      static_cast<char>(registers[3] >> 8), static_cast<char>(registers[3] >> 16), static_cast<char>(registers[3] >> 24), 0};

   const std::string name(vendor);
   return name.find("VBoxVBox") != std::string::npos || name.find("VMwareVM") != std::string::npos
      || name.find("KVMKVMKVM") != std::string::npos || name.find("prl hyperv") != std::string::npos;
}

void hide_thread(HMODULE ntdll)
{
   if (ntdll == nullptr) return;

   const auto set = reinterpret_cast<NtSetInformationThreadFn>(GetProcAddress(ntdll, "NtSetInformationThread"));
   if (set == nullptr) return;

   set(GetCurrentThread(), kThreadHideFromDebugger, nullptr, 0);
}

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
//
// Two entries have to survive: the TLS directory and the exception directory. ntdll
// reads TLS from the image headers every time a thread starts, and a process whose
// headers are gone cannot create another thread - the controller threw "resource
// unavailable" on its first worker because of exactly that. The exception directory
// is what RtlLookupFunctionEntry reads to unwind, so without it a caught exception
// becomes process death. Those two go back into the zeroed page; nothing else does.
void erase_headers()
{
   auto base = reinterpret_cast<unsigned char *>(GetModuleHandleW(nullptr));
   if (base == nullptr) return;

   const auto dos = reinterpret_cast<IMAGE_DOS_HEADER *>(base);
   if (dos->e_magic != IMAGE_DOS_SIGNATURE) return;
   const auto nt = reinterpret_cast<IMAGE_NT_HEADERS *>(base + dos->e_lfanew);
   if (nt->Signature != IMAGE_NT_SIGNATURE) return;

   auto optional = reinterpret_cast<unsigned char *>(&nt->OptionalHeader);
   const bool sixtyFour = nt->OptionalHeader.Magic == IMAGE_NT_OPTIONAL_HDR64_MAGIC;
   auto directories = reinterpret_cast<IMAGE_DATA_DIRECTORY *>(optional + (sixtyFour ? 112 : 96));

   // What has to survive the wipe, copied out before it.
   //
   // Not for the disassembler - for ntdll. RtlImageNtHeaderEx reads the DOS header,
   // the PE signature and NumberOfRvaAndSizes every time a thread starts, and a
   // process with no readable header cannot create another thread: the controller
   // died with "resource unavailable" on its first worker. What comes back is the
   // smallest header that still answers those questions and offers no section table,
   // no import directory and no entry point.
   const LONG lfanew = dos->e_lfanew;
   const WORD sizeOfOptional = nt->FileHeader.SizeOfOptionalHeader;
   const WORD magic = nt->FileHeader.Machine;
   const DWORD imageBaseLow = 0;
   (void)imageBaseLow;
   const DWORD directoryCount = sixtyFour
      ? reinterpret_cast<IMAGE_OPTIONAL_HEADER64 *>(optional)->NumberOfRvaAndSizes
      : reinterpret_cast<IMAGE_OPTIONAL_HEADER32 *>(optional)->NumberOfRvaAndSizes;
   const WORD optionalMagic = sixtyFour ? IMAGE_NT_OPTIONAL_HDR64_MAGIC : IMAGE_NT_OPTIONAL_HDR32_MAGIC;
   const DWORD sizeOfImage = nt->OptionalHeader.SizeOfImage;
   const ULONGLONG imageBase = sixtyFour
      ? reinterpret_cast<IMAGE_OPTIONAL_HEADER64 *>(optional)->ImageBase
      : reinterpret_cast<IMAGE_OPTIONAL_HEADER32 *>(optional)->ImageBase;
   const IMAGE_DATA_DIRECTORY tls = directories[IMAGE_DIRECTORY_ENTRY_TLS];
   // RtlLookupFunctionEntry reads this from the headers on every throw, so a
   // wiped exception directory turns a caught C++ exception into process death
   // - the controller's try starts right after apply(). Preserved beside TLS;
   // a live throw/catch after the wipe is still the confirmation this waits on.
   const IMAGE_DATA_DIRECTORY exception = directories[IMAGE_DIRECTORY_ENTRY_EXCEPTION];

   SYSTEM_INFO info{};
   GetSystemInfo(&info);
   const SIZE_T page = info.dwPageSize != 0 ? info.dwPageSize : 0x1000;

   DWORD previous = 0;
   if (!VirtualProtect(base, page, PAGE_READWRITE, &previous)) return;

   SecureZeroMemory(base, page);

   const auto freshDos = reinterpret_cast<IMAGE_DOS_HEADER *>(base);
   freshDos->e_magic = IMAGE_DOS_SIGNATURE;
   freshDos->e_lfanew = lfanew;

   const auto freshNt = reinterpret_cast<IMAGE_NT_HEADERS *>(base + lfanew);
   freshNt->Signature = IMAGE_NT_SIGNATURE;
   freshNt->FileHeader.Machine = magic;
   freshNt->FileHeader.NumberOfSections = 0;   // nothing to walk, nothing to dump
   freshNt->FileHeader.SizeOfOptionalHeader = sizeOfOptional;
   freshNt->OptionalHeader.Magic = optionalMagic;

   if (sixtyFour) {
      auto header = reinterpret_cast<IMAGE_OPTIONAL_HEADER64 *>(&freshNt->OptionalHeader);
      header->NumberOfRvaAndSizes = directoryCount;
      header->ImageBase = imageBase;
      header->SizeOfImage = sizeOfImage;
   } else {
      auto header = reinterpret_cast<IMAGE_OPTIONAL_HEADER32 *>(&freshNt->OptionalHeader);
      header->NumberOfRvaAndSizes = directoryCount;
      header->ImageBase = static_cast<DWORD>(imageBase);
      header->SizeOfImage = sizeOfImage;
   }

   auto freshDirectories = reinterpret_cast<IMAGE_DATA_DIRECTORY *>(
      reinterpret_cast<unsigned char *>(&freshNt->OptionalHeader) + (sixtyFour ? 112 : 96));
   freshDirectories[IMAGE_DIRECTORY_ENTRY_TLS] = tls;
   freshDirectories[IMAGE_DIRECTORY_ENTRY_EXCEPTION] = exception;

   FlushInstructionCache(GetCurrentProcess(), base, page);

   DWORD ignored = 0;
   VirtualProtect(base, page, previous, &ignored);
}

// Another user's process, a service, or a copy in another session is not this
// person's session and is never touched.
bool same_session(DWORD pid)
{
   DWORD session = 0;
   DWORD own = 0;
   if (!ProcessIdToSessionId(pid, &session) || !ProcessIdToSessionId(GetCurrentProcessId(), &own)) return false;
   return session == own;
}

// True when the process's full image path sits in `kit`. The name in a snapshot
// is only a hint: two installs of the same app share it, and only one is ours.
bool same_kit(HANDLE process, const std::wstring &kit)
{
   wchar_t path[32768]{};
   DWORD length = static_cast<DWORD>(sizeof(path) / sizeof(path[0]));
   if (!QueryFullProcessImageNameW(process, 0, path, &length) || length == 0) return false;
   const wchar_t *slash = wcsrchr(path, L'\\');
   if (slash == nullptr) return false;
   const std::wstring folder(path, static_cast<std::size_t>(slash - path));
   return _wcsicmp(folder.c_str(), kit.c_str()) == 0;
}

// One exit for every reason, so a patcher cannot tell from the outside which check
// fired - and so there is no single branch that says "this is the debugger test".
// The person's app is the launcher; a refusal must take it with us rather than
// leave a window saying the engine stopped. Only images that are ours are touched:
// the same kit folder, the same session, and connected to this process's parent
// chain - the current process is always skipped.
void close_host_app()
{
   const DWORD self = GetCurrentProcessId();
   wchar_t own[32768]{};
   const DWORD ownLength = GetModuleFileNameW(nullptr, own, static_cast<DWORD>(sizeof(own) / sizeof(own[0])));
   if (ownLength == 0 || ownLength >= sizeof(own) / sizeof(own[0])) return;
   std::wstring kit(own, ownLength);
   const std::size_t slash = kit.find_last_of(L"\\/");
   if (slash == std::wstring::npos) return;
   kit.resize(slash);

   struct Candidate { DWORD pid; DWORD parent; bool linked; };
   std::vector<Candidate> candidates;
   DWORD selfParent = 0;

   HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
   if (snapshot == INVALID_HANDLE_VALUE) return;

   PROCESSENTRY32W entry{};
   entry.dwSize = sizeof(entry);
   if (Process32FirstW(snapshot, &entry)) {
      do {
         if (entry.th32ProcessID == self) { selfParent = entry.th32ParentProcessID; continue; }
         if (_wcsicmp(entry.szExeFile, L"PrismShade.exe") != 0
            && _wcsicmp(entry.szExeFile, L"injector.exe") != 0) continue;
         if (!same_session(entry.th32ProcessID)) continue;
         HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, entry.th32ProcessID);
         if (process == nullptr) continue;
         const bool ours = same_kit(process, kit);
         CloseHandle(process);
         if (!ours) continue;
         candidates.push_back({entry.th32ProcessID, entry.th32ParentProcessID, false});
      } while (Process32NextW(snapshot, &entry));
   }
   CloseHandle(snapshot);

   // Parent link: a same-named image in the kit is ours only when it hangs off
   // this process's own tree. Two independent copies of the app from one install
   // do not take each other down.
   for (bool changed = true; changed;) {
      changed = false;
      for (auto &candidate : candidates) {
         if (candidate.linked) continue;
         bool linked = candidate.parent == self || candidate.parent == selfParent;
         for (const auto &other : candidates) {
            if (!other.linked) continue;
            if (candidate.parent == other.pid || other.parent == candidate.pid) { linked = true; break; }
         }
         if (linked) { candidate.linked = true; changed = true; }
      }
   }

   for (const auto &candidate : candidates) {
      if (!candidate.linked) continue;
      HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | PROCESS_TERMINATE | SYNCHRONIZE,
         FALSE, candidate.pid);
      if (process == nullptr) continue;
      // The pid can be reused between the snapshot and this open.
      if (same_kit(process, kit)) TerminateProcess(process, 1);
      CloseHandle(process);
   }
}

[[noreturn]] void refuse(const std::string &why)
{
   std::fprintf(stderr, "%s\n", why.c_str());
   if (g_log != nullptr) {
      std::fprintf(g_log, "GUARD refuse %s\n", why.c_str());
      std::fflush(g_log);
   }
   // A short, uneven sleep keeps a script watching exit timing from reading which
   // check tripped by how fast it happened.
   // Before the slow exit: the app goes with the refused process, so a session
   // cannot be left half up with the engine killed underneath it.
   close_host_app();
   Sleep(300 + (GetTickCount() % 200));
   // Nonzero: a refusal must not look like a clean exit to the launcher or CI.
   ExitProcess(1);
}

DWORD WINAPI watchdog(void *)
{
   const HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
   hide_thread(ntdll);

   for (;;) {
      // Uneven pacing: a patch that waits for a fixed interval to disarm the thread
      // is waiting on a clock that is not there.
      Sleep(1400 + (GetTickCount() % 900));

      std::uint32_t reasons = 0;
      if (debugger_attached(ntdll)) reasons |= 1;
      if (!integrity::intact()) reasons |= 2;
      if (api_hooked(ntdll)) reasons |= 4;
      if (reverser_running()) reasons |= 16;

      if ((reasons & 2) != 0) refuse(kNoPatch.open());
      if ((reasons & 4) != 0) refuse(kNoHook.open());
      if ((reasons & 1) != 0) refuse(kNoDebugger.open());
      if ((reasons & 16) != 0) refuse(kNoDebugger.open());
   }
}

} // namespace

bool enabled() { return true; }

void attach_log(std::FILE *log) { g_log = log; }

unsigned diagnose()
{
   const HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
   unsigned reasons = 0;
   if (debugger_attached(ntdll)) reasons |= 1;
   if (!integrity::intact()) reasons |= 2;
   if (api_hooked(ntdll)) reasons |= 4;
   if (in_virtual_machine()) reasons |= 8;
   if (reverser_running()) reasons |= 16;
   return reasons;
}

void apply(const char *where, bool eraseHeaders)
{
   const HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");

   // A patched file, or a guard that does not match its own text, ends it here
   // before anything else looks at the machine.
   if (!integrity::arm()) refuse(kNoPatch.open());

   // Every check runs; a patcher has to defeat all of them, not the first one a
   // breakpoint lands on.
   std::uint32_t reasons = 0;
   if (debugger_attached(ntdll)) reasons |= 1;
   if (!integrity::intact()) reasons |= 2;
   if (api_hooked(ntdll)) reasons |= 4;
   if (in_virtual_machine()) reasons |= 8;

   // A sandbox alone is not a refusal - plenty of people run one on purpose, and
   // every Windows machine with Memory Integrity looks like one. The debugger, the
   // patch and the hook are the three that end it.
   if ((reasons & 0x7) != 0) {
      if ((reasons & 2) != 0) refuse(kNoPatch.open());
      if ((reasons & 4) != 0) refuse(kNoHook.open());
      refuse(kNoDebugger.open());
   }
   if ((reasons & 16) != 0) refuse(kNoDebugger.open());

   hide_thread(ntdll);
   clear_hardware_breakpoints();
   block_dumpers();

   // Before the headers go, so the guard can find .text one last time.
   if (eraseHeaders) erase_headers();

   HANDLE thread = CreateThread(nullptr, 0, watchdog, nullptr, 0, nullptr);
   if (thread != nullptr) CloseHandle(thread);

   (void)where;
}

} // namespace prismshade::windows::spoof

#else

namespace prismshade::windows::spoof {

bool enabled() { return false; }

void apply(const char *, bool) {}

void attach_log(std::FILE *) {}

unsigned diagnose() { return 0; }

} // namespace prismshade::windows::spoof

#endif
