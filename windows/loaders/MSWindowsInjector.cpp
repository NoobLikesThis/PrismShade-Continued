#include "../platform/MSWin32.h"
#include "MSSeal.h"
#include <fstream>
#include <iterator>
#include <vector>
#include <string>
#include "MSWindowsLoader.h"
#include "MSLoaderPreflight.h"
#include "../external/MSExternalDepth.h"
#include "../external/MSExternalReader.h"
#include "MSManualMap.h"
#include "../bridge/MSBridgeLayout.h"
#include "MSLoaderInject.h"
#include "MSTpDispatch.h"
#include "MSDebugHold.h"
#include "../transport/MSDepthPacket.h"
#include "MSOffsetDump.h"

#include <tlhelp32.h>
#include <cstdio>
#include <filesystem>
#include <limits>
#include "MSApiResolve.h"

using namespace prismshade::windows;

namespace prismshade::windows {
// Defined in MSManualMap.cpp beside the private-file primitives: %TEMP%
// records are created with an owner-only DACL and read back through these.
bool write_handoff_record(const std::filesystem::path &path, const void *data, std::size_t size);
bool read_handoff_record(const std::filesystem::path &path, std::string &text);
}


static_assert(SnapshotErrorBadLength == static_cast<std::uint32_t>(ERROR_BAD_LENGTH));
static_assert(SnapshotErrorPartialCopy == static_cast<std::uint32_t>(ERROR_PARTIAL_COPY));

static std::uintptr_t module_base(DWORD process, const std::wstring &name, bool exactPath, DWORD &error, unsigned &retries)
{
   retries = 0;
   for (;;) {
      error = ERROR_SUCCESS;
      Handle snapshot(CreateToolhelp32Snapshot(TH32CS_SNAPMODULE | TH32CS_SNAPMODULE32, process));
      if (snapshot) {
         MODULEENTRY32W entry{};
         entry.dwSize = sizeof(entry);
         if (Module32FirstW(snapshot.get(), &entry)) {
            do {
               const wchar_t *observed = exactPath ? entry.szExePath : entry.szModule;
               if (_wcsicmp(observed, name.c_str()) == 0) return reinterpret_cast<std::uintptr_t>(entry.modBaseAddr);
            } while (Module32NextW(snapshot.get(), &entry));
         }
         error = GetLastError();
         if (error == ERROR_NO_MORE_FILES) error = ERROR_MOD_NOT_FOUND;
      } else {
         error = GetLastError();
      }
      if (!retry_module_snapshot(error, retries)) return 0;
      ++retries;
      Sleep(SnapshotRetryDelayMilliseconds);
   }
}


static void target_status(HANDLE process, const char *stage)
{
   const DWORD preservedError = GetLastError();
   const DWORD waited = WaitForSingleObject(process, 0);
   const DWORD waitError = waited == WAIT_FAILED ? GetLastError() : ERROR_SUCCESS;
   DWORD code = 0;
   const BOOL observed = GetExitCodeProcess(process, &code);
   const DWORD exitError = observed ? ERROR_SUCCESS : GetLastError();
   std::printf("LOAD stage=%s target-wait=%lu wait-error=%lu exit-observed=%u exit-code=%lu (0x%08lx) exit-query-error=%lu\n",
      stage, waited, waitError, observed ? 1U : 0U, code, code, exitError);
   SetLastError(preservedError);
}

static bool remote_call(HANDLE process, std::uintptr_t address, void *argument, DWORD &result, bool &finished)
{
   LPTHREAD_START_ROUTINE routine = nullptr;
   static_assert(sizeof(routine) == sizeof(address));
   std::memcpy(&routine, &address, sizeof(routine));
   Handle thread(CreateRemoteThread(process, nullptr, 0, routine, argument, 0, nullptr));
   if (!thread) return false;
   const DWORD waited = WaitForSingleObject(thread.get(), 15000);
   finished = waited == WAIT_OBJECT_0;
   if (!finished) {
      if (waited != WAIT_FAILED) SetLastError(waited == WAIT_TIMEOUT ? WAIT_TIMEOUT : ERROR_GEN_FAILURE);
      // The call is abandoned, not killed: terminating a thread inside
      // LoadLibrary or the CRT can leave the client's loader lock or heap held
      // forever.  The target is treated as lost and the thread is left to
      // finish or die with the process.
      return false;
   }
   return GetExitCodeThread(thread.get(), &result) != FALSE;
}


static int failure(const char *operation)
{
   std::fprintf(stderr, "%s failed: Windows error %lu\n", operation, GetLastError());
   return 1;
}

#ifndef PRISMSHADE_CONTROLLER
static int detection_failure()
{
   std::fwprintf(stderr, L"%ls\n", prismshade::windows::manual_map_detection_message());
   std::fflush(stderr);
   return static_cast<int>(prismshade::windows::manual_map_detection_exit_code());
}
#endif

int prismshade::windows::manual_command(int count, wchar_t **arguments)
{
   if (count != 4) {
      std::fputs("usage: prismshade-injector.exe manual <x64 PID> <absolute DLL path>\n", stderr);
      return 2;
   }
   wchar_t *end = nullptr;
   const unsigned long long number = wcstoull(arguments[2], &end, 10);
   if (*arguments[2] == L'\0' || *end != L'\0' || number == 0 || number > std::numeric_limits<DWORD>::max()) return 2;
   const DWORD target = static_cast<DWORD>(number);
   std::error_code pathError;
   const auto path = std::filesystem::canonical(arguments[3], pathError);
   if (pathError) {
      std::fprintf(stderr, "DLL path unavailable: %s\n", pathError.message().c_str());
      return 1;
   }
   std::printf("LOAD stage=manual-map action=start pid=%lu\n", target);
   // manual_map_pid opens the target through NtOpenProcess with the minimal
   // injection mask; no CREATE_THREAD, no DUP_HANDLE, no long-lived handle.
   // bringUp commits the bridge page the stub publishes depth through.  Without
   // it the stub reaches stage 2 and refuses with ERROR_INVALID_HANDLE, which is
   // exactly what a live run reported as "mapped but no depth".
   const bool ok = manual_map_pid(target, path, true, 0, true);
   std::printf("LOAD stage=manual-map result=%u\n", ok ? 1U : 0U);
   return ok ? 0 : 1;
}

int prismshade::windows::probe_command(int count, wchar_t **arguments)
{
   if (count < 3) {
      std::fputs("usage: prismshade-injector.exe probe <PID> [samples]\n", stderr);
      return 2;
   }
   wchar_t *end = nullptr;
   const unsigned long long number = wcstoull(arguments[2], &end, 10);
   if (*arguments[2] == L'\0' || *end != L'\0' || number == 0
      || number > std::numeric_limits<DWORD>::max())
      return 2;
   unsigned long samples = 20;
   if (count >= 4) {
      wchar_t *tail = nullptr;
      const unsigned long parsed = wcstoul(arguments[3], &tail, 10);
      if (*arguments[3] == L'\0' || *tail != L'\0' || parsed == 0 || parsed > 200) return 2;
      samples = parsed;
   }

   ExternalReader reader;
   std::wstring stage;
   const bool attached = reader.attach(static_cast<std::uint32_t>(number), &stage);
   std::printf("PROBE stage=attach ok=%u detail=%ls\n", attached ? 1U : 0U, stage.c_str());
   if (!attached) return 1;

   std::wstring image;
   if (reader.image(&image)) std::printf("PROBE stage=image path=%ls\n", image.c_str());
   const std::wstring name = image.empty() ? std::wstring(L"RobloxPlayerBeta.exe")
      : std::filesystem::path(image).filename().wstring();
   ExternalReader::Module module{};
   const bool found = reader.module(name, &module);
   std::printf("PROBE stage=module name=%ls found=%u base=0x%llx size=0x%llx\n", name.c_str(),
      found ? 1U : 0U, static_cast<unsigned long long>(module.base),
      static_cast<unsigned long long>(module.size));
   if (!found) return 1;

   LARGE_INTEGER frequency{}, started{}, ended{};
   QueryPerformanceFrequency(&frequency);
   // Ticks are accumulated raw and converted once: a microsecond round is
   // coarser than a single read and would report zero for every sample.
   unsigned long long ticks = 0;
   unsigned long long worstTicks = 0;
   unsigned long long sink = 0;
   unsigned ok = 0;
   for (unsigned long index = 0; index < samples; ++index) {
      std::uint64_t word = 0;
      QueryPerformanceCounter(&started);
      const bool good = reader.read(module.base, &word, sizeof(word));
      QueryPerformanceCounter(&ended);
      const auto elapsed = static_cast<unsigned long long>(ended.QuadPart - started.QuadPart);
      ticks += elapsed;
      if (elapsed > worstTicks) worstTicks = elapsed;
      if (good) {
         ++ok;
         sink ^= word;
      }
   }
   const auto to_nanoseconds = [&frequency](unsigned long long value) {
      return value * 1000000000ull / static_cast<unsigned long long>(frequency.QuadPart);
   };
   std::printf("PROBE stage=read samples=%lu ok=%u avg-ns=%llu worst-ns=%llu sink=0x%llx alive=%u\n",
      samples, ok, to_nanoseconds(ticks / samples), to_nanoseconds(worstTicks), sink,
      reader.alive() ? 1U : 0U);
   const bool healthy = ok == samples && reader.alive();
   std::printf("PROBE result=%s\n", healthy ? "ok" : "degraded");
   return healthy ? 0 : 1;
}

int prismshade::windows::loader_command(int count, wchar_t **arguments)
{
   if (count != 4) {
      std::fputs("usage: prismshade-injector.exe loader <x64 PID> <absolute DLL path>\n", stderr);
      return 2;
   }
   wchar_t *end = nullptr;
   const unsigned long long number = wcstoull(arguments[2], &end, 10);
   if (*arguments[2] == L'\0' || *end != L'\0' || number == 0
      || number > std::numeric_limits<DWORD>::max())
      return 2;
   const DWORD target = static_cast<DWORD>(number);
   std::error_code pathError;
   const auto path = std::filesystem::canonical(arguments[3], pathError);
   if (pathError) {
      std::fprintf(stderr, "DLL path unavailable: %s\n", pathError.message().c_str());
      return 1;
   }

   std::printf("LOAD stage=loader action=start pid=%lu dll=%ls\n", target, path.c_str());
   std::wstring stage;
   const bool ok = loader_inject(target, path, &stage);
   std::printf("LOAD stage=loader result=%u stage=%ls\n", ok ? 1U : 0U, stage.c_str());
   return ok ? 0 : 1;
}

int prismshade::windows::runtime_command(int count, wchar_t **arguments, std::uint64_t expectedCreation)
{
   if (count < 2) {
      std::fputs("usage: prismshade-injector.exe <command>\n"
         "  external <PID> [frames]     stream synthesised depth (0 = until the game exits)\n"
         "  external --self-test       depth pipe round-trip check\n"
         "  probe <PID> [samples]      read rate and module base, read-only\n"
         "  start|stop <PID> <dll>     controller for the hook path\n"
         "  manual|loader <PID> <dll>  delivery experiments\n"
         "  watch <PID> [seconds]      stage + published depth of a mapped stub\n"
         "  dump <pid> [outdir] [--cache]  offsets dump\n", stderr);
      return 2;
   }
   if (count != 4 || (wcscmp(arguments[1], L"start") != 0 && wcscmp(arguments[1], L"stop") != 0)) {
      std::fputs("usage: prismshade-injector.exe {start|stop} <x64 PID> <absolute DLL path>\n", stderr);
      return 2;
   }
   wchar_t *end = nullptr;
   const unsigned long long number = wcstoull(arguments[2], &end, 10);
   if (*arguments[2] == L'\0' || *end != L'\0' || number == 0 || number > std::numeric_limits<DWORD>::max()) return 2;
   const DWORD target = static_cast<DWORD>(number);
   const bool start = wcscmp(arguments[1], L"start") == 0;
   std::error_code pathError;
   const auto path = std::filesystem::canonical(arguments[3], pathError);
   if (pathError) {
      std::fprintf(stderr, "DLL path unavailable: %s\n", pathError.message().c_str());
      return 1;
   }
   std::printf("LOAD stage=open-target action=%s pid=%lu creation=%llu\n", start ? "start" : "stop", target,
      static_cast<unsigned long long>(expectedCreation));
   Handle process(OpenProcess(PROCESS_CREATE_THREAD | PROCESS_DUP_HANDLE | PROCESS_QUERY_INFORMATION
      | PROCESS_VM_OPERATION | PROCESS_VM_WRITE | PROCESS_VM_READ | SYNCHRONIZE, FALSE, target));
   if (!process) return failure("OpenProcess");
   if (expectedCreation != 0) {
      FILETIME created{}, exited{}, kernel{}, user{};
      std::uint64_t observedCreation = 0;
      if (!GetProcessTimes(process.get(), &created, &exited, &kernel, &user)) return failure("GetProcessTimes");
      std::memcpy(&observedCreation, &created, sizeof(observedCreation));
      if (observedCreation != expectedCreation) {
         std::fputs("Target process changed before runtime delivery.\n", stderr);
         return 1;
      }
   }
   using Architecture = BOOL (WINAPI *)(HANDLE, USHORT *, USHORT *);
   const auto architecture = function_address<Architecture>(GetModuleHandleW(L"kernel32.dll"), "IsWow64Process2");
   USHORT machine = 0;
   USHORT native = 0;
   if (!architecture || !architecture(process.get(), &machine, &native)) return failure("IsWow64Process2");
   ProcessArchitecture observedArchitecture{false, MachineUnknown, machine, native};
   using ProcessInformation = BOOL (WINAPI *)(HANDLE, PROCESS_INFORMATION_CLASS, LPVOID, DWORD);
   const auto processInformation = function_address<ProcessInformation>(GetModuleHandleW(L"kernel32.dll"), "GetProcessInformation");
   PROCESS_MACHINE_INFORMATION machineInformation{};
   DWORD machineError = ERROR_PROC_NOT_FOUND;
   if (processInformation) {
      observedArchitecture.machineQuerySucceeded = processInformation(process.get(), ProcessMachineTypeInfo,
         &machineInformation, sizeof(machineInformation)) != FALSE;
      machineError = observedArchitecture.machineQuerySucceeded ? ERROR_SUCCESS : GetLastError();
      observedArchitecture.processMachine = machineInformation.ProcessMachine;
   }
   std::printf("LOAD stage=architecture process-machine=0x%04x query-succeeded=%u query-error=%lu wow-machine=0x%04x native-machine=0x%04x\n",
      observedArchitecture.processMachine, observedArchitecture.machineQuerySucceeded ? 1U : 0U, machineError, machine, native);
   const bool unavailableMachineQuery = machineError == ERROR_PROC_NOT_FOUND || machineError == ERROR_INVALID_PARAMETER
      || machineError == ERROR_NOT_SUPPORTED || machineError == ERROR_CALL_NOT_IMPLEMENTED;
   if (!observedArchitecture.machineQuerySucceeded && !unavailableMachineQuery) {
      SetLastError(machineError);
      return failure("GetProcessInformation ProcessMachineTypeInfo");
   }
   const bool x64 = supports_x64_runtime(observedArchitecture);
   if (!x64) {
      std::fputs("This test kit requires a confirmed AMD64 target process; runtime loading was not attempted.\n", stderr);
      return 1;
   }
   if (start) {
      PROCESS_MITIGATION_DYNAMIC_CODE_POLICY dynamicCode{};
      PROCESS_MITIGATION_BINARY_SIGNATURE_POLICY signature{};
      if (!GetProcessMitigationPolicy(process.get(), ProcessDynamicCodePolicy, &dynamicCode, sizeof(dynamicCode)))
         return failure("GetProcessMitigationPolicy dynamic code");
      if (!GetProcessMitigationPolicy(process.get(), ProcessSignaturePolicy, &signature, sizeof(signature)))
         return failure("GetProcessMitigationPolicy signature");
      std::printf("LOAD stage=mitigation-preflight dynamic-code=0x%08lx signature=0x%08lx\n", dynamicCode.Flags, signature.Flags);
      const auto blocked = loader_block(dynamicCode.ProhibitDynamicCode != 0,
         signature.MicrosoftSignedOnly != 0, signature.StoreSignedOnly != 0);
      if (blocked != LoaderBlock::None) {
         const char *reason = blocked == LoaderBlock::DynamicCode ? "dynamic-code modification prohibited"
            : "runtime signature excluded by target policy";
         std::fprintf(stderr, "Runtime preparation declined: %s; no runtime delivery was attempted.\n", reason);
         target_status(process.get(), "mitigation-preflight-blocked");
         return 1;
      }
   }

   // Local loading resolves the exported entry RVA; DllMain performs no capture work.
   std::puts("LOAD stage=local-export-validation begin");
   // The shipped payload is sealed (tools/harden/seal.py), so it is not a
   // loadable PE on disk.  Validate the unsealed image, and delete the temp
   // copy as soon as this scope ends.
   std::filesystem::path localPath = path;
   std::filesystem::path tempPayload;
   {
      std::ifstream sealedInput(path, std::ios::binary);
      std::vector<std::uint8_t> payload((std::istreambuf_iterator<char>(sealedInput)),
         std::istreambuf_iterator<char>());
      const std::size_t onDisk = payload.size();
      if (prismshade::windows::unseal_payload(payload) && payload.size() != onDisk) {
         tempPayload = std::filesystem::temp_directory_path()
            / (L"ps-" + std::to_wstring(GetCurrentProcessId()));
         std::error_code dirError;
         std::filesystem::create_directories(tempPayload, dirError);
         tempPayload /= path.filename();
         // This file is loaded: %TEMP% is writable by every process of this
         // user, so it is created fresh with an owner-only DACL instead of
         // truncated into whatever sits at the path.
         if (!write_handoff_record(tempPayload, payload.data(), payload.size())) {
            std::error_code cleanup;
            std::filesystem::remove(tempPayload, cleanup);
            tempPayload.clear();
            std::fputs("Payload staging failed: no private file\n", stderr);
            return 1;
         }
         localPath = tempPayload;
      }
   }
   struct TempPayloadGuard
   {
      std::filesystem::path file;
      ~TempPayloadGuard()
      {
         if (file.empty()) return;
         std::error_code ignored;
         std::filesystem::remove(file, ignored);
         if (file.parent_path().filename().wstring().rfind(L"ps-", 0) == 0)
            std::filesystem::remove(file.parent_path(), ignored);
      }
   } tempGuard{tempPayload};
   HMODULE local = LoadLibraryExW(localPath.c_str(), nullptr,
      LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
   if (!local) return failure("LoadLibraryExW (local DLL validation)");
   const auto entry = GetProcAddress(local, start ? "DxCacheOpen" : "DxCacheClose");
   if (!entry) {
      FreeLibrary(local);
      return failure("runtime export lookup");
   }
   const std::uintptr_t entryOffset = reinterpret_cast<std::uintptr_t>(entry) - reinterpret_cast<std::uintptr_t>(local);
   DWORD lookupError = ERROR_SUCCESS;
   unsigned snapshotRetries = 0;
   std::uintptr_t remote = module_base(target, path.filename().wstring(), false, lookupError, snapshotRetries);
   std::printf("LOAD stage=initial-module-lookup found=%u error=%lu snapshot-retries=%u\n",
      remote != 0 ? 1U : 0U, lookupError, snapshotRetries);
   const bool inspectionFailed = remote == 0 && lookupError != ERROR_MOD_NOT_FOUND;
   if (inspectionFailed) {
      FreeLibrary(local);
      std::fprintf(stderr, "Target module inspection failed: Windows error %lu; runtime entry was not invoked.\n", lookupError);
      target_status(process.get(), "initial-module-lookup-failed");
      return 1;
   }
   if (start && remote == 0) {
      const FARPROC load = GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "LoadLibraryW");
      HMODULE owner = nullptr;
      if (!load || !GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS
         | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, reinterpret_cast<LPCWSTR>(load), &owner)) {
         FreeLibrary(local);
         return failure("LoadLibraryW owner lookup");
      }
      wchar_t ownerPath[MAX_PATH]{};
      GetModuleFileNameW(owner, ownerPath, MAX_PATH);
      DWORD ownerError = ERROR_SUCCESS;
      const auto ownerRemote = module_base(target, std::filesystem::path(ownerPath).filename().wstring(), false, ownerError, snapshotRetries);
      std::printf("LOAD stage=loader-module-lookup found=%u error=%lu snapshot-retries=%u\n",
         ownerRemote != 0 ? 1U : 0U, ownerError, snapshotRetries);
      if (ownerRemote == 0) {
         FreeLibrary(local);
         std::fprintf(stderr, "Windows loader module was not observed in the target: lookup error %lu.\n", ownerError);
         target_status(process.get(), "loader-module-lookup-failed");
         return 1;
      }
      const std::uintptr_t loadRemote = ownerRemote + reinterpret_cast<std::uintptr_t>(load)
         - reinterpret_cast<std::uintptr_t>(owner);
      const std::wstring name = localPath.wstring();   // unsealed copy, when sealed
      const SIZE_T bytes = (name.size() + 1) * sizeof(wchar_t);
      void *storage = VirtualAllocEx(process.get(), nullptr, bytes, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
      SIZE_T wrote = 0;
      bool finished = true;
      DWORD loaded = 0;
      bool called = storage && WriteProcessMemory(process.get(), storage, name.c_str(), bytes, &wrote) && wrote == bytes;
      if (called) {
         std::puts("LOAD stage=remote-library begin");
         called = remote_call(process.get(), loadRemote, storage, loaded, finished);
         const DWORD callError = GetLastError();
         std::printf("LOAD stage=remote-library result=%u finished=%u thread-code=%lu (0x%08lx)\n", called ? 1U : 0U, finished ? 1U : 0U, loaded, loaded);
         SetLastError(callError);
      }
      const DWORD error = GetLastError();
      if (storage && finished) VirtualFreeEx(process.get(), storage, 0, MEM_RELEASE);
      if (!called) {
         FreeLibrary(local);
         SetLastError(error);
         target_status(process.get(), "remote-library-failed");
         return failure("remote LoadLibraryW");
      }
      remote = module_base(target, path.filename().wstring(), false, lookupError, snapshotRetries);
      std::printf("LOAD stage=loaded-module-lookup found=%u error=%lu snapshot-retries=%u\n",
         remote != 0 ? 1U : 0U, lookupError, snapshotRetries);
   }
   FreeLibrary(local);
   if (remote == 0) {
      std::fprintf(stderr, "Runtime DLL was not observed: module lookup error %lu; runtime entry was not invoked.\n", lookupError);
      target_status(process.get(), "loaded-module-lookup-failed");
      return 1;
   }
   DWORD result = 0;
   bool finished = true;
   std::printf("LOAD stage=runtime-entry action=%s begin\n", start ? "start" : "stop");
   if (!remote_call(process.get(), remote + entryOffset, nullptr, result, finished)) {
      target_status(process.get(), "runtime-entry-failed");
      return failure("runtime entry");
   }
   std::printf("LOAD stage=runtime-entry result=%lu (0x%08lx)\n", result, result);
   if (result != ERROR_SUCCESS) {
      std::fprintf(stderr, "Runtime entry returned Windows error %lu\n", result);
      return 1;
   }
   std::printf("Runtime %s confirmed: pid=%lu DLL=%ls\n", start ? "start" : "stop", target, path.c_str());
   return 0;
}


#ifndef PRISMSHADE_CONTROLLER
// The section base has to survive between two commands: `launchsection` maps the
// image into a suspended child, `bringup` installs the slot once the device
// exists.  One line in the temp folder, keyed by pid, same shape as the bridge
// handoff the loader route already uses.
static bool section_handoff_path(DWORD pid, wchar_t *out, std::size_t outCount)
{
   wchar_t folder[MAX_PATH]{};
   if (GetTempPathW(MAX_PATH, folder) == 0) return false;
   _snwprintf_s(out, outCount, _TRUNCATE, L"%lsprismshade-section-%lu.txt", folder,
      static_cast<unsigned long>(pid));
   return true;
}

static std::uint64_t process_creation(DWORD pid)
{
   Handle query(OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid));
   if (!query) return 0;
   FILETIME created{}, exited{}, kernel{}, user{};
   if (!GetProcessTimes(query.get(), &created, &exited, &kernel, &user)) return 0;
   std::uint64_t value = 0;
   std::memcpy(&value, &created, sizeof(value));
   return value;
}

static void write_section_base(DWORD pid, std::uintptr_t base)
{
   wchar_t path[MAX_PATH]{};
   if (!section_handoff_path(pid, path, MAX_PATH)) return;
   char text[64]{};
   const int length = _snprintf_s(text, sizeof(text), _TRUNCATE, "%llx %llx\n",
      static_cast<unsigned long long>(base),
      static_cast<unsigned long long>(process_creation(pid)));
   if (length > 0 && !write_handoff_record(path, text, static_cast<std::size_t>(length)))
      std::fputs("section handoff write failed\n", stderr);
}

static bool read_section_base(DWORD pid, std::uintptr_t *base)
{
   wchar_t path[MAX_PATH]{};
   if (base == nullptr || !section_handoff_path(pid, path, MAX_PATH)) return false;
   std::string text;
   if (!read_handoff_record(path, text)) {
      std::fputs("section handoff record unreadable\n", stderr);
      return false;
   }
   char *end = nullptr;
   const unsigned long long parsed = std::strtoull(text.c_str(), &end, 16);
   if (end == nullptr || *end == 0 || parsed == 0) return false;
   const unsigned long long creation = std::strtoull(end, &end, 16);
   const std::uint64_t current = process_creation(pid);
   if (creation == 0 || current == 0 || creation != current) {
      std::fputs("bringup: handoff belongs to another process instance\n", stderr);
      return false;
   }
   // The record is only a hint: the address has to be the mapped view in that
   // process, not a number an earlier run left behind.
   Handle process(OpenProcess(PROCESS_QUERY_INFORMATION | PROCESS_VM_READ, FALSE, pid));
   MEMORY_BASIC_INFORMATION info{};
   if (!process
      || VirtualQueryEx(process.get(),
            reinterpret_cast<LPCVOID>(static_cast<std::uintptr_t>(parsed)), &info,
            sizeof(info)) != sizeof(info)
      || info.State != MEM_COMMIT || (info.Protect & (PAGE_NOACCESS | PAGE_GUARD)) != 0) {
      std::fputs("bringup: handoff address is not mapped in the target\n", stderr);
      return false;
   }
   *base = static_cast<std::uintptr_t>(parsed);
   return true;
}

// Live read of what the mapped stub is doing: its progress word and the depth
// record it publishes into the bridge page.  Read-only, so a client can be
// watched after `manual` without anything else being attached to it.
static int watch_command(int count, wchar_t **arguments)
{
   if (count < 3) {
      std::fputs("usage: prismshade-injector.exe watch <x64 PID> [seconds]\n", stderr);
      return 2;
   }
   wchar_t *end = nullptr;
   const unsigned long long parsed = wcstoull(arguments[2], &end, 10);
   if (*arguments[2] == L'\0' || *end != L'\0' || parsed == 0 || parsed > MAXDWORD) return 2;
   const DWORD target = static_cast<DWORD>(parsed);
   const unsigned seconds = count > 3
      ? static_cast<unsigned>(wcstoul(arguments[3], nullptr, 10)) : 10U;
   Handle process(OpenProcess(PROCESS_VM_READ | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, target));
   if (!process) {
      std::fprintf(stderr, "watch: open failed error=%lu\n", GetLastError());
      return 1;
   }
   const ULONGLONG deadline = GetTickCount64() + static_cast<ULONGLONG>(seconds) * 1000ULL;
   DWORD lastStage = 0xFFFFFFFF;
   std::uint64_t lastSequence = 0;
   std::uint64_t lastMsaaStage = 0;
   std::uint64_t lastOmCount = 0;
   unsigned published = 0;
   while (GetTickCount64() < deadline) {
      DWORD exitCode = 0;
      if (!GetExitCodeProcess(process.get(), &exitCode) || exitCode != STILL_ACTIVE) {
         std::printf("WATCH exited code=0x%08lx published=%u\n",
            static_cast<unsigned long>(exitCode), published);
         return 1;
      }
      std::uintptr_t stageAddress = 0;
      if (manual_map_progress_address(target, &stageAddress) && stageAddress != 0) {
         DWORD stage = 0;
         SIZE_T got = 0;
         if (ReadProcessMemory(process.get(), reinterpret_cast<LPCVOID>(stageAddress),
                &stage, sizeof(stage), &got) && got == sizeof(stage) && stage != lastStage) {
            std::printf("WATCH stage=%lu\n", static_cast<unsigned long>(stage));
            std::fflush(stdout);
            lastStage = stage;
         }
      }
      std::uintptr_t bridge = 0;
      DWORD bridgeBytes = 0;
      if (manual_map_bridge_address(target, &bridge, &bridgeBytes) && bridge != 0
          && bridgeBytes > BridgeSharedOffset + sizeof(BridgeSharedDepth)) {
         // Minimal slot-33 body: entry count and the last depth view it saw.
         // Printed only when the count moves, so a quiet client stays quiet.
         {
            std::uint64_t omCount = 0;
            std::uint64_t omDsv = 0;
            SIZE_T omGot = 0;
            if (bridgeBytes > psbridge::kOmRecordDsv + 8
                && ReadProcessMemory(process.get(),
                   reinterpret_cast<LPCVOID>(bridge + psbridge::kOmRecordCount),
                   &omCount, sizeof(omCount), &omGot) && omGot == sizeof(omCount)
                && ReadProcessMemory(process.get(),
                   reinterpret_cast<LPCVOID>(bridge + psbridge::kOmRecordDsv),
                   &omDsv, sizeof(omDsv), &omGot) && omGot == sizeof(omDsv)
                && omCount != lastOmCount) {
               lastOmCount = omCount;
               std::printf("WATCH om33 count=%llu dsv=0x%llx\n",
                  static_cast<unsigned long long>(omCount),
                  static_cast<unsigned long long>(omDsv));
               std::fflush(stdout);
            }
         }
         std::uint64_t key = 0;
         BridgeSharedDepth record{};
         SIZE_T keyGot = 0;
         SIZE_T recordGot = 0;
         if (ReadProcessMemory(process.get(), reinterpret_cast<LPCVOID>(bridge + BridgeKeyOffset),
                &key, sizeof(key), &keyGot) && keyGot == sizeof(key)
             && ReadProcessMemory(process.get(),
                reinterpret_cast<LPCVOID>(bridge + BridgeSharedOffset),
                &record, sizeof(record), &recordGot) && recordGot == sizeof(record)
             && record.sequence != 0 && (record.sequence & 1U) == 0
             && record.sequence != lastSequence) {
            lastSequence = record.sequence;
            ++published;
            std::printf("WATCH depth seq=%llu %ux%u format=%u\n",
               static_cast<unsigned long long>(record.sequence),
               bridge_field32(record.width, key, BridgeLaneSharedWidth),
               bridge_field32(record.height, key, BridgeLaneSharedHeight),
               bridge_field32(record.format, key, BridgeLaneSharedFormat));
            std::fflush(stdout);
         }
         std::uint64_t msaa[5]{};
         SIZE_T msaaGot = 0;
         if (bridgeBytes > psbridge::kMsaaNote + sizeof(msaa)
             && ReadProcessMemory(process.get(),
                reinterpret_cast<LPCVOID>(bridge + psbridge::kMsaaNote),
                msaa, sizeof(msaa), &msaaGot) && msaaGot == sizeof(msaa)
             && msaa[0] == 0x4d534141ULL && msaa[4] != lastMsaaStage) {
            lastMsaaStage = msaa[4];
            std::printf("WATCH msaa format=%llu samples=%llu size=%llux%llu stage=%llu\n",
               static_cast<unsigned long long>(msaa[1]),
               static_cast<unsigned long long>(msaa[2]),
               static_cast<unsigned long long>(msaa[3] >> 32),
               static_cast<unsigned long long>(msaa[3] & 0xFFFFFFFFULL),
               static_cast<unsigned long long>(msaa[4]));
            std::fflush(stdout);
         }
      }
      Sleep(200);
   }
   std::printf("WATCH done published=%u stage=%lu\n", published,
      static_cast<unsigned long>(lastStage));
   return 0;
}

namespace {

// An elevated token does not carry SeDebugPrivilege enabled; a protected client
// refuses PROCESS_VM_WRITE to a process that has not enabled it, even when the
// caller is administrator.  STATUS_ACCESS_DENIED from NtOpenProcess on a tester's
// machine was exactly that, with the launcher already elevated.
void enable_debug_privilege()
{
   HANDLE token = nullptr;
   if (!OpenProcessToken(GetCurrentProcess(), TOKEN_ADJUST_PRIVILEGES | TOKEN_QUERY, &token)) return;
   LUID luid{};
   if (LookupPrivilegeValueW(nullptr, SE_DEBUG_NAME, &luid)) {
      TOKEN_PRIVILEGES privileges{};
      privileges.PrivilegeCount = 1;
      privileges.Privileges[0].Luid = luid;
      privileges.Privileges[0].Attributes = SE_PRIVILEGE_ENABLED;
      AdjustTokenPrivileges(token, FALSE, &privileges, sizeof(privileges), nullptr, nullptr);
   }
   CloseHandle(token);
}

} // namespace

int wmain(int count, wchar_t **arguments)
{
   enable_debug_privilege();
   // The kit ships PrismShade's dxgi.dll beside this executable, and the app folder
   // is searched before System32 for a dependency.  Loading d3d11.dll then pulls
   // that proxy in, and the device context it hands back lives outside d3d11, so
   // the slot translation reads a pointer below the module and refuses it
   // (`PATCHOM slot-translate-failed`).  Every DLL this host loads is a system
   // one, so resolve them from System32 and leave the kit's proxy to the game.
   SetDefaultDllDirectories(LOAD_LIBRARY_SEARCH_SYSTEM32);

   // Present RVA probe, run from a copy of this exe in a folder without the
   // kit's dxgi: it measures System32's swapchain slot 8 and writes the RVA to
   // a file the parent reads.
   if (count >= 2 && wcscmp(arguments[1], L"present-probe") == 0) {
      const DWORD64 rva = prismshade::windows::manual_map_probe_present_rva();
      wchar_t temp[MAX_PATH]{};
      if (GetTempPathW(MAX_PATH, temp) != 0) {
         wchar_t file[MAX_PATH]{};
         _snwprintf_s(file, MAX_PATH, _TRUNCATE, L"%lsps-present-rva.txt", temp);
         HANDLE out = CreateFileW(file, GENERIC_WRITE, FILE_SHARE_READ, nullptr,
            CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
         if (out != INVALID_HANDLE_VALUE) {
            char text[32]{};
            const int length = _snprintf_s(text, sizeof(text), _TRUNCATE, "%llx",
               static_cast<unsigned long long>(rva));
            DWORD wrote = 0;
            if (length > 0) WriteFile(out, text, static_cast<DWORD>(length), &wrote, nullptr);
            CloseHandle(out);
         }
      }
      return rva != 0 ? 0 : 1;
   }

   // Offsets harvested from a live client: `dump <pid> [outdir]`.  Read-only,
   // and the folder it writes is self-contained (kit binaries + offsets).
   if (count >= 2 && wcscmp(arguments[1], L"dump") == 0) {
      if (count < 3) {
         std::fputs("usage: prismshade-injector.exe dump <pid> [outdir]\n", stderr);
         return 2;
      }
      wchar_t *end = nullptr;
      const unsigned long parsed = wcstoul(arguments[2], &end, 10);
      if (end == nullptr || *end != L'\0' || parsed == 0 || parsed > MAXDWORD) {
         std::fputs("usage: prismshade-injector.exe dump <pid> [outdir]\n", stderr);
         return 2;
      }
      std::filesystem::path out;
      if (count >= 4) {
         out = arguments[3];
      } else {
         wchar_t module[MAX_PATH]{};
         GetModuleFileNameW(nullptr, module, MAX_PATH);
         out = std::filesystem::path(module).parent_path()
            / (std::wstring(L"offsets-") + std::to_wstring(parsed));
      }
      // The launcher's per-build cache only reads offsets.json back; copying the
      // whole kit beside it on every refresh was wasted disk and time.  `--cache`
      // keeps the dump to the two offset files.
      const bool shipKit = !(count >= 5 && wcscmp(arguments[4], L"--cache") == 0);
      std::wstring error;
      if (!dump_offsets(static_cast<std::uint32_t>(parsed), out, &error, shipKit)) {
         std::fwprintf(stderr, L"dump failed: %ls\n", error.c_str());
         return 1;
      }
      std::wprintf(L"dump wrote %ls\n", out.c_str());
      return 0;
   }
   // Second pass over a live client: patch the renderer's own context objects, once
   // they exist, from this process.  Read-only on the client's module.
   if (count >= 3 && wcscmp(arguments[1], L"rehunt") == 0) {
      const unsigned long parsed = wcstoul(arguments[2], nullptr, 10);
      const DWORD waitMs = count >= 4 ? static_cast<DWORD>(_wtoi(arguments[3])) : 20000;
      if (parsed == 0 || parsed > MAXDWORD) {
         std::fputs("usage: prismshade-injector.exe rehunt <pid> [waitMs]\n", stderr);
         return 2;
      }
      return prismshade::windows::manual_map_rehunt(static_cast<DWORD>(parsed), waitMs) ? 0 : 1;
   }
   // Arm the producer's hardware breakpoint on a client that is already running.
   if (count >= 3 && wcscmp(arguments[1], L"arm") == 0) {
      const unsigned long parsed = wcstoul(arguments[2], nullptr, 10);
      const DWORD waitMs = count >= 4 ? static_cast<DWORD>(_wtoi(arguments[3])) : 20000;
      if (parsed == 0 || parsed > MAXDWORD) {
         std::fputs("usage: prismshade-injector.exe arm <pid> [waitMs]\n", stderr);
         return 2;
      }
      return prismshade::windows::manual_map_arm_break(static_cast<DWORD>(parsed), waitMs) ? 0 : 1;
   }
   // Delivery through LoadLibraryW from a cave in a module the client already
   // maps: file-backed image, loader entry, no allocation of our own.
   // Hold a debug object on a live client for a bounded time.  Used to test whether
   // the client's guard terminates the session, and to keep that branch closed while
   // a soak measures depth.
   if (count >= 3 && wcscmp(arguments[1], L"hold") == 0) {
      const unsigned long parsed = wcstoul(arguments[2], nullptr, 10);
      const unsigned long holdMs = count >= 4
         ? wcstoul(arguments[3], nullptr, 10) : 130000UL;
      if (parsed == 0 || parsed > MAXDWORD) {
         std::fputs("usage: prismshade-injector.exe hold <pid> [milliseconds]\n", stderr);
         return 2;
      }
      const bool held = prismshade::windows::debug_hold(static_cast<std::uint32_t>(parsed),
         holdMs);
      std::fprintf(stderr, "HOLD result=%u\n", held ? 1U : 0U);
      return held ? 0 : 1;
   }
   if (count >= 3 && wcscmp(arguments[1], L"poolprobe") == 0) {
      const unsigned long probePid = wcstoul(arguments[2], nullptr, 10);
      if (probePid == 0 || probePid > MAXDWORD) {
         std::fputs("usage: prismshade-injector.exe poolprobe <pid>\n", stderr);
         return 2;
      }
      prismshade::windows::probe_worker_factories(static_cast<DWORD>(probePid));
      return 0;
   }
   if (count >= 4 && wcscmp(arguments[1], L"loadlib") == 0) {
      const unsigned long parsed = wcstoul(arguments[2], nullptr, 10);
      if (parsed == 0 || parsed > MAXDWORD) {
         std::fputs("usage: prismshade-injector.exe loadlib <pid> <dll>\n", stderr);
         return 2;
      }
      std::uintptr_t base = 0;
      if (!prismshade::windows::manual_map_load_library(static_cast<DWORD>(parsed),
            std::filesystem::path(arguments[3]), &base)) {
         std::fputs("loadlib failed", stderr);
         return 1;
      }
      std::wprintf(L"loadlib ok base=0x%llx", static_cast<unsigned long long>(base));
      // The loader gives the module its DllMain and nothing else, so the bridge
      // and the switches have to be handed over by hand.  The export builds its
      // own page; the call is the only thing this side owes it.
      // The full bring-up builder already exists: it allocates the bridge, finds
      // the live swapchain, fills a real ManualMapArg and calls the module's own
      // entry.  The loader route reuses it rather than growing a second copy.
      wchar_t bringText[8]{};
      if (GetEnvironmentVariableW(L"PRISMSHADE_BRINGUP", bringText, 8) > 0
          && bringText[0] == L'1') {
         const bool brought = prismshade::windows::manual_map_bringup_stub(
            static_cast<DWORD>(parsed));
         std::printf("LOADLIB bringup=%u\n", brought ? 1U : 0U);
         return brought ? 0 : 1;
      }
      Handle process(OpenProcess(PROCESS_CREATE_THREAD | PROCESS_QUERY_INFORMATION
            | PROCESS_VM_OPERATION | PROCESS_VM_READ | PROCESS_VM_WRITE, FALSE,
         static_cast<DWORD>(parsed)));
      if (process) {
         HMODULE local = LoadLibraryExW(std::filesystem::path(arguments[3]).c_str(),
            nullptr, DONT_RESOLVE_DLL_REFERENCES);
         const std::uintptr_t offset = local != nullptr
            ? reinterpret_cast<std::uintptr_t>(GetProcAddress(local, "MsDxProbeAttach"))
               - reinterpret_cast<std::uintptr_t>(local)
            : 0;
         DWORD attach = 0;
         bool finished = false;
         const bool called = offset != 0
            && remote_call(process.get(), base + offset, nullptr, attach, finished);
         std::printf("LOADLIB attach=%u result=%lu finished=%u\n", called ? 1U : 0U,
            static_cast<unsigned long>(attach), finished ? 1U : 0U);
      }
      return 0;
   }
   if (count >= 4 && wcscmp(arguments[1], L"launchsection") == 0) {
      // launchsection <exe> <dll> [args...]: create the client suspended, map the
      // image section into it before its first instruction runs, then resume.
      // Nothing of ours executes yet - the entry needs a device that does not
      // exist until the client has initialised - so the slot install waits for
      // `bringup`.  The point of the early map is that the guard's baseline, if
      // it takes one, already contains the view.
      std::wstring commandLine = L"\"" + std::wstring(arguments[2]) + L"\"";
      for (int index = 4; index < count; ++index) {
         commandLine += L" ";
         commandLine += arguments[index];
      }
      std::vector<wchar_t> mutableLine(commandLine.begin(), commandLine.end());
      mutableLine.push_back(L'\0');
      STARTUPINFOW startup{};
      startup.cb = sizeof(startup);
      PROCESS_INFORMATION info{};
      if (!CreateProcessW(arguments[2], mutableLine.data(), nullptr, nullptr, FALSE,
             CREATE_SUSPENDED | CREATE_NEW_PROCESS_GROUP, nullptr, nullptr,
             &startup, &info)) {
         std::printf("launchsection create-failed error=%lu\n", GetLastError());
         return 1;
      }
      std::uintptr_t base = 0;
      const bool mapped = prismshade::windows::manual_map_section(info.dwProcessId,
         std::filesystem::path(arguments[3]), &base);
      if (mapped) write_section_base(info.dwProcessId, base);
      ResumeThread(info.hThread);
      // A launch-time map leaves no stage word behind - the entry never runs - so
      // the child's exit code is the only evidence it gives.  Three seconds is
      // enough for a guard kill and short enough not to hold the runner up.
      DWORD exitCode = STILL_ACTIVE;
      // 45 s, not 3: the launch-time cell survived the first three seconds and
      // died inside the next minute, so a short probe reads as "alive" and the
      // exit code - the only evidence this route leaves - is never captured.
      const bool exited = WaitForSingleObject(info.hProcess, 45000) == WAIT_OBJECT_0;
      if (exited) GetExitCodeProcess(info.hProcess, &exitCode);
      CloseHandle(info.hThread);
      CloseHandle(info.hProcess);
      std::printf("launchsection pid=%lu mapped=%u base=0x%llx exited=%u code=0x%08lx\n",
         static_cast<unsigned long>(info.dwProcessId), mapped ? 1U : 0U,
         static_cast<unsigned long long>(base), exited ? 1U : 0U,
         static_cast<unsigned long>(exitCode));
      return mapped ? 0 : 1;
   }
   if (count >= 4 && wcscmp(arguments[1], L"bringup") == 0) {
      const unsigned long parsed = wcstoul(arguments[2], nullptr, 10);
      if (parsed == 0 || parsed > MAXDWORD) return 2;
      std::uintptr_t base = 0;
      if (!read_section_base(static_cast<DWORD>(parsed), &base)) {
         std::fputs("bringup no-section-base\n", stderr);
         return 1;
      }
      const bool brought = prismshade::windows::manual_map_bringup_section(
         static_cast<DWORD>(parsed), base, std::filesystem::path(arguments[3]));
      std::printf("bringup=%u base=0x%llx\n", brought ? 1U : 0U,
         static_cast<unsigned long long>(base));
      if (!brought && prismshade::windows::manual_map_detection_triggered())
         return detection_failure();
      return brought ? 0 : 1;
   }
   if (count >= 4 && wcscmp(arguments[1], L"setmode") == 0) {
      const unsigned long parsed = wcstoul(arguments[2], nullptr, 10);
      if (parsed == 0 || parsed > MAXDWORD) return 2;
      std::uintptr_t bridge = 0;
      DWORD bridgeBytes = 0;
      if (!prismshade::windows::manual_map_bridge_address(
             static_cast<DWORD>(parsed), &bridge, &bridgeBytes)
          || bridge == 0) {
         std::fputs("setmode no-bridge\n", stderr);
         return 1;
      }
      if (bridgeBytes < 0x16F0 + sizeof(std::uint64_t)) {
         std::fputs("setmode bridge-too-small\n", stderr);
         return 1;
      }
      wchar_t *modeEnd = nullptr;
      const std::uint64_t mode = wcstoull(arguments[3], &modeEnd, 10);
      if (arguments[3][0] == L'\0' || modeEnd == nullptr || *modeEnd != L'\0') return 2;
      HANDLE process = OpenProcess(PROCESS_VM_OPERATION | PROCESS_VM_WRITE,
         FALSE, static_cast<DWORD>(parsed));
      if (process == nullptr) { std::fputs("setmode open-failed\n", stderr); return 1; }
      DWORD old = 0;
      const std::uintptr_t at = bridge + 0x16F0;
      if (!VirtualProtectEx(process, reinterpret_cast<void *>(at), sizeof(mode),
             PAGE_READWRITE, &old)) {
         std::fputs("setmode protect-failed\n", stderr);
         CloseHandle(process);
         return 1;
      }
      SIZE_T written = 0;
      const bool wrote = WriteProcessMemory(process, reinterpret_cast<void *>(at),
         &mode, sizeof(mode), &written) && written == sizeof(mode);
      VirtualProtectEx(process, reinterpret_cast<void *>(at), sizeof(mode), old, &old);
      CloseHandle(process);
      std::printf("setmode=%llu ok=%u\n",
         static_cast<unsigned long long>(mode), wrote ? 1U : 0U);
      return wrote ? 0 : 1;
   }
   if (count >= 4 && (wcscmp(arguments[1], L"patchom") == 0
          || wcscmp(arguments[1], L"restoreom") == 0)) {
      const unsigned long parsed = wcstoul(arguments[2], nullptr, 10);
      if (parsed == 0 || parsed > MAXDWORD) return 2;
      std::uintptr_t base = 0;
      if (!read_section_base(static_cast<DWORD>(parsed), &base)) {
         std::fputs("patchom no-section-base\n", stderr);
         return 1;
      }
      wchar_t *slotEnd = nullptr;
      const unsigned long slotValue = count > 4
         ? wcstoul(arguments[4], &slotEnd, 10) : 33UL;
      if (count > 4 && (arguments[4][0] == L'\0' || *slotEnd != L'\0' || slotValue >= 64)) {
         std::fputs("patchom: slot index must be 0..63\n", stderr);
         return 2;
      }
      const std::size_t slotIndex = static_cast<std::size_t>(slotValue);
      const bool patched = prismshade::windows::manual_map_patch_om(
         static_cast<DWORD>(parsed), base, std::filesystem::path(arguments[3]),
         slotIndex, wcscmp(arguments[1], L"restoreom") == 0);
      std::printf("patchom=%u slot=%llu\n", patched ? 1U : 0U,
         static_cast<unsigned long long>(slotIndex));
      if (!patched && prismshade::windows::manual_map_detection_triggered())
         return detection_failure();
      return patched ? 0 : 1;
   }
   if (count >= 5 && wcscmp(arguments[1], L"mapdisguised") == 0) {
      const unsigned long parsed = wcstoul(arguments[2], nullptr, 10);
      if (parsed == 0 || parsed > MAXDWORD) return 2;
      // Name what the handle was refused on: a Store build under WindowsApps, a
      // client at a different integrity level, or the same one as us all look the
      // same once NtOpenProcess returns ACCESS_DENIED.
      {
         const DWORD target = static_cast<DWORD>(parsed);
         HANDLE query = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, target);
         if (query != nullptr) {
            wchar_t path[MAX_PATH]{};
            DWORD size = MAX_PATH;
            if (QueryFullProcessImageNameW(query, 0, path, &size))
               std::printf("TARGET path=%ls\n", path);
            auto integrity = [](HANDLE process) -> const char * {
               HANDLE token = nullptr;
               if (!OpenProcessToken(process, TOKEN_QUERY, &token)) return "unknown";
               TOKEN_MANDATORY_LABEL *label = nullptr;
               DWORD bytes = 0;
               if (!GetTokenInformation(token, TokenIntegrityLevel, nullptr, 0, &bytes) && GetLastError() == ERROR_INSUFFICIENT_BUFFER) {
                  label = static_cast<TOKEN_MANDATORY_LABEL *>(malloc(bytes));
                  if (label != nullptr && !GetTokenInformation(token, TokenIntegrityLevel, label, bytes, &bytes)) {
                     free(label);
                     label = nullptr;
                  }
               }
               const char *name = "unknown";
               if (label != nullptr) {
                  const DWORD rid = *GetSidSubAuthority(label->Label.Sid,
                     static_cast<DWORD>(*GetSidSubAuthorityCount(label->Label.Sid) - 1));
                  name = rid >= SECURITY_MANDATORY_SYSTEM_RID ? "system"
                     : rid >= SECURITY_MANDATORY_HIGH_RID ? "high"
                     : rid >= SECURITY_MANDATORY_MEDIUM_RID ? "medium" : "low";
                  free(label);
               }
               CloseHandle(token);
               return name;
            };
            std::printf("TARGET integrity=%s self=%s\n", integrity(query), integrity(GetCurrentProcess()));
            CloseHandle(query);
         } else {
            std::printf("TARGET query-denied error=%lu\n", GetLastError());
         }
      }
      std::uintptr_t base = 0;
      if (!prismshade::windows::manual_map_disguised(static_cast<DWORD>(parsed),
            std::filesystem::path(arguments[3]), std::filesystem::path(arguments[4]),
            &base)) {
         if (prismshade::windows::manual_map_detection_triggered())
            return detection_failure();
         std::fputs("mapdisguised failed", stderr);
         return 1;
      }
      write_section_base(static_cast<DWORD>(parsed), base);
      std::wprintf(L"mapdisguised ok base=0x%llx", static_cast<unsigned long long>(base));
      wchar_t bringText[8]{};
      if (GetEnvironmentVariableW(L"PRISMSHADE_BRINGUP", bringText, 8) > 0
          && bringText[0] == L'1') {
         const bool brought = prismshade::windows::manual_map_bringup_section(
            static_cast<DWORD>(parsed), base, std::filesystem::path(arguments[3]));
         std::printf("\nmapdisguised bringup=%u\n", brought ? 1U : 0U);
         if (!brought) {
            if (prismshade::windows::manual_map_detection_triggered())
               return detection_failure();
            std::fputs("mapdisguised bringup failed\n", stderr);
            return 1;
         }
      }
      return 0;
   }
   if (count >= 4 && wcscmp(arguments[1], L"mapsection") == 0) {
      const unsigned long parsed = wcstoul(arguments[2], nullptr, 10);
      std::uintptr_t base = 0;
      if (parsed == 0 || parsed > MAXDWORD) return 2;
      if (!prismshade::windows::manual_map_section(static_cast<DWORD>(parsed),
            std::filesystem::path(arguments[3]), &base)) {
         std::fputs("mapsection failed", stderr);
         return 1;
      }
      std::wprintf(L"mapsection ok base=0x%llx", static_cast<unsigned long long>(base));
      // The section route's bring-up: bridge, swapchain and entry, with the entry
      // taken from the file because the view is not in the module list.
      wchar_t bringText[8]{};
      if (GetEnvironmentVariableW(L"PRISMSHADE_BRINGUP", bringText, 8) > 0
          && bringText[0] == L'1') {
         const bool brought = prismshade::windows::manual_map_bringup_section(
            static_cast<DWORD>(parsed), base, std::filesystem::path(arguments[3]));
         std::printf("\nmapsection bringup=%u\n", brought ? 1U : 0U);
         if (!brought) {
            if (prismshade::windows::manual_map_detection_triggered())
               return detection_failure();
            std::fputs("mapsection bringup failed\n", stderr);
            return 1;
         }
      }
      return 0;
   }
   if (count >= 2 && wcscmp(arguments[1], L"manual") == 0)
      return manual_command(count, arguments);
   if (count >= 2 && wcscmp(arguments[1], L"loader") == 0)
      return loader_command(count, arguments);
   if (count >= 2 && wcscmp(arguments[1], L"probe") == 0)
      return probe_command(count, arguments);
   if (count >= 2 && wcscmp(arguments[1], L"watch") == 0)
      return watch_command(count, arguments);
   if (count >= 2 && wcscmp(arguments[1], L"external") == 0)
      return external_command(count, arguments);
   return runtime_command(count, arguments);
}
#endif
