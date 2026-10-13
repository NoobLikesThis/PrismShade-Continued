#include "../platform/MSWin32.h"
#include "MSWindowsLoader.h"
#include "MSLoaderPreflight.h"

#include <tlhelp32.h>
#include <cstdio>
#include <filesystem>
#include <limits>

using namespace prismshade::windows;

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
      return false;
   }
   return GetExitCodeThread(thread.get(), &result) != FALSE;
}

static int failure(const char *operation)
{
   std::fprintf(stderr, "%s failed: Windows error %lu\n", operation, GetLastError());
   return 1;
}

int prismshade::windows::runtime_command(int count, wchar_t **arguments, std::uint64_t expectedCreation)
{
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
   Handle process(OpenProcess(PROCESS_CREATE_THREAD | PROCESS_QUERY_INFORMATION | PROCESS_VM_OPERATION
      | PROCESS_VM_WRITE | PROCESS_VM_READ | SYNCHRONIZE, FALSE, target));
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
   HMODULE local = LoadLibraryExW(path.c_str(), nullptr,
      LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
   if (!local) return failure("LoadLibraryExW (local DLL validation)");
   const auto entry = GetProcAddress(local, start ? "prism_runtime_start" : "prism_runtime_stop");
   if (!entry) {
      FreeLibrary(local);
      return failure("runtime export lookup");
   }
   const std::uintptr_t entryOffset = reinterpret_cast<std::uintptr_t>(entry) - reinterpret_cast<std::uintptr_t>(local);
   DWORD lookupError = ERROR_SUCCESS;
   unsigned snapshotRetries = 0;
   std::uintptr_t remote = module_base(target, path.wstring(), true, lookupError, snapshotRetries);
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
      const std::wstring name = path.wstring();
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
      remote = module_base(target, name, true, lookupError, snapshotRetries);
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
int wmain(int count, wchar_t **arguments)
{
   return runtime_command(count, arguments);
}
#endif
