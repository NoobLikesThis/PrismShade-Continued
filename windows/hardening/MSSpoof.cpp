#include "MSSpoof.h"
#include "MSIntegrity.h"
#include "MSVirtualMachine.h"

#include <cstdint>
#include <cstdio>
#include <string>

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

   constexpr Sealed(const char *text, std::size_t size, std::uint8_t mask) : length(size), key(mask)
   {
      for (std::size_t at = 0; at < size && at < sizeof(data); ++at) {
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

constexpr Sealed kNoDebugger{"refusing to run: debugger", sizeof("refusing to run: debugger") - 1, 0x5A};
constexpr Sealed kNoPatch{"refusing to run: image changed", sizeof("refusing to run: image changed") - 1, 0x33};
constexpr Sealed kNoHook{"refusing to run: hooked", sizeof("refusing to run: hooked") - 1, 0x47};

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
      auto *thunks = reinterpret_cast<IMAGE_THUNK_DATA *>(base + (descriptor->FirstThunk != 0
         ? descriptor->FirstThunk : descriptor->OriginalFirstThunk));
      for (; thunks->u1.Function != 0; ++thunks) {
         if (thunks->u1.Ordinal != 0) continue;
         const auto *name = reinterpret_cast<const IMAGE_IMPORT_BY_NAME *>(
            base + static_cast<std::size_t>(thunks->u1.AddressOfData));
         if (std::strcmp(reinterpret_cast<const char *>(name->Name), "MiniDumpWriteDump") != 0) continue;
         DWORD previous = 0;
         if (VirtualProtect(&thunks->u1.Function, sizeof(void *), PAGE_READWRITE, &previous)) {
            thunks->u1.Function = reinterpret_cast<ULONG_PTR>(&no_minidump);
            VirtualProtect(&thunks->u1.Function, sizeof(void *), previous, &previous);
         }
      }
   }
}

// A security decision made by bytecode: the first 256 bytes of this image's code
// section are hashed by the VM and by a C loop, and the two must agree. A patched
// interpreter, a patched program or a patched code page all break the agreement.
bool bytecode_integrity()
{
   const auto base = reinterpret_cast<const unsigned char *>(GetModuleHandleW(nullptr));
   if (base == nullptr) return false;
   const auto dos = reinterpret_cast<const IMAGE_DOS_HEADER *>(base);
   if (dos->e_magic != IMAGE_DOS_SIGNATURE) return false;
   const auto nt = reinterpret_cast<const IMAGE_NT_HEADERS *>(base + dos->e_lfanew);
   const auto *section = IMAGE_FIRST_SECTION(nt);
   for (int index = 0; index < nt->FileHeader.NumberOfSections; ++index, ++section) {
      if ((section->Characteristics & IMAGE_SCN_MEM_EXECUTE) == 0) continue;
      const auto *code = base + section->VirtualAddress;
      const std::size_t size = section->Misc.VirtualSize < 256 ? section->Misc.VirtualSize : 256;
      if (size == 0) continue;

      // The expected value is written by the packer into the DOS header's reserved
      // words. A development or unpacked image leaves it zero and skips the check;
      // a shipped image carries the digest of its plaintext, so a patched page does
      // not match even though both sides are looking at memory.
      std::uint64_t expected = 0;
      std::memcpy(&expected, base + 0x28, sizeof(expected));
      if (expected == 0) return true;

      std::uint64_t computed = 0;
      if (!vm::fingerprint(code, size, computed)) return false;
      return computed == expected;
   }
   return false;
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
// One entry has to survive: the TLS directory. ntdll reads it from the image headers
// every time a thread starts, and a process whose headers are gone cannot create
// another thread - the controller threw "resource unavailable" on its first worker
// because of exactly that. The TLS directory goes back into the zeroed page; nothing
// else does.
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

   FlushInstructionCache(GetCurrentProcess(), base, page);

   DWORD ignored = 0;
   VirtualProtect(base, page, previous, &ignored);
}

// One exit for every reason, so a patcher cannot tell from the outside which check
// fired - and so there is no single branch that says "this is the debugger test".
// The person's app is the launcher; a refusal must take it with us rather than
// leave a window saying the engine stopped. Only images that are ours are touched,
// and the current process is always skipped.
void close_host_app()
{
   const DWORD self = GetCurrentProcessId();
   HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
   if (snapshot == INVALID_HANDLE_VALUE) return;

   PROCESSENTRY32W entry{};
   entry.dwSize = sizeof(entry);
   if (Process32FirstW(snapshot, &entry)) {
      do {
         if (entry.th32ProcessID == self) continue;
         if (_wcsicmp(entry.szExeFile, L"PrismShade.exe") != 0
            && _wcsicmp(entry.szExeFile, L"injector.exe") != 0) continue;
         HANDLE process = OpenProcess(PROCESS_TERMINATE, FALSE, entry.th32ProcessID);
         if (process != nullptr) {
            TerminateProcess(process, 0);
            CloseHandle(process);
         }
      } while (Process32NextW(snapshot, &entry));
   }
   CloseHandle(snapshot);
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
   ExitProcess(0);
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

   return 0;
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

   // The sealed program is the one check whose logic is not x64 in this image. A
   // patched handler or blob returns a different value and the process refuses.
   {
      std::size_t count = 0;
      const auto *program = vm::sealed_program(count);
      std::uint64_t value = 0;
      if (!vm::run(program, count, 0x5EED5EED5EED5EEDULL, value) || value != vm::kExpectedResult) {
         refuse(kNoPatch.open());
      }
   }

   if (!bytecode_integrity()) refuse(kNoPatch.open());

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
