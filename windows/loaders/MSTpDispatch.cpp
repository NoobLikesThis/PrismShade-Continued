// Entry dispatch through the target's own thread pool.
//
// This target terminates every thread we create (thread exit 0xc000029c, even for
// a stub that only stores one dword) and never delivers user APCs, because none of
// its threads sit in an alertable wait.  What it does honour is a completed I/O on
// one of its own completion ports, because that is serviced by a worker thread it
// already owns.  The technique is the reference project's (MappingDLL-main,
// Manual/injector.cpp, TpIo::DispatchFakeTpIo): find the pool and its port inside
// the target, plant a fake I/O object there, and post a completion so the pool
// calls the planted address.
//
// Everything here is discovery and one NtSetIoCompletion; the caller owns the stub
// page and the completion signalling.

#include "MSTpDispatch.h"

#include <windows.h>
#include <tlhelp32.h>

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <vector>

namespace prismshade::windows {

static char g_stageText[96] = "start";
static void set_stage2(const char *tag, long a, long b)
{
   unsigned used = 0;
   for (const char *q = tag; *q && used < sizeof(g_stageText) - 1; ++q) g_stageText[used++] = *q;
   for (int i = 0; i < 2; ++i) {
      const long value = i == 0 ? a : b;
      g_stageText[used++] = ' ';
      bool negative = value < 0;
      unsigned long long magnitude = negative ? static_cast<unsigned long long>(-value)
                                             : static_cast<unsigned long long>(value);
      if (negative && used < sizeof(g_stageText) - 1) g_stageText[used++] = '-';
      char digits[24];
      int count = 0;
      if (magnitude == 0) digits[count++] = '0';
      while (magnitude != 0) { digits[count++] = static_cast<char>('0' + (magnitude % 10)); magnitude /= 10; }
      while (count > 0 && used < sizeof(g_stageText) - 1) g_stageText[used++] = digits[--count];
   }
   g_stageText[used] = 0;
}
const char *dispatch_stage() { return g_stageText; }

namespace {

constexpr ULONG kProcessHandleInformation = 51;
constexpr NTSTATUS kInfoLengthMismatch = static_cast<NTSTATUS>(0xC0000004L);
constexpr ULONG kWorkerFactoryBasicInformation = 7;
constexpr DWORD kIoCompletionModifyState = 0x0002;

using NtQueryInformationProcessFn = NTSTATUS(NTAPI *)(HANDLE, ULONG, PVOID, ULONG, PULONG);
using NtQueryInformationWorkerFactoryFn = NTSTATUS(NTAPI *)(HANDLE, ULONG, PVOID, ULONG, PULONG);
using NtQueryObjectFn = NTSTATUS(NTAPI *)(HANDLE, ULONG, PVOID, ULONG, PULONG);
using NtSetIoCompletionFn = NTSTATUS(NTAPI *)(HANDLE, PVOID, PVOID, NTSTATUS, ULONG_PTR);
using NtDuplicateObjectFn = NTSTATUS(NTAPI *)(HANDLE, HANDLE, HANDLE, PHANDLE, ACCESS_MASK,
   ULONG, ULONG);

template <class Fn>
Fn nt_api(const char *name)
{
   const HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
   if (!ntdll) return nullptr;
   return reinterpret_cast<Fn>(reinterpret_cast<void *>(GetProcAddress(ntdll, name)));
}

#pragma pack(push, 8)
struct HandleEntry {
   ULONG_PTR HandleValue;
   ULONG_PTR HandleCount;
   ULONG_PTR PointerCount;
   ACCESS_MASK GrantedAccess;
   ULONG ObjectTypeIndex;
   ULONG HandleAttributes;
   ULONG Reserved;
};

struct HandleSnapshot {
   ULONG_PTR NumberOfHandles;
   ULONG_PTR Reserved;
   HandleEntry Entries[1];
};

struct WorkerFactoryInfo {
   LARGE_INTEGER Timeout;
   LARGE_INTEGER RetryTimeout;
   LARGE_INTEGER IdleTimeout;
   BOOLEAN Paused;
   BOOLEAN TimerSet;
   BOOLEAN QueuedToExWorker;
   BOOLEAN MayCreate;
   BOOLEAN CreateInProgress;
   BOOLEAN InsertedIntoQueue;
   BOOLEAN Shutdown;
   ULONG BindingCount;
   ULONG ThreadMinimum;
   ULONG ThreadMaximum;
   ULONG PendingWorkerCount;
   ULONG WaitingWorkerCount;
   ULONG TotalWorkerCount;
   ULONG ReleaseCount;
   LONGLONG InfiniteWaitGoal;
   PVOID StartRoutine;
   PVOID StartParameter;
   HANDLE ProcessId;
   SIZE_T StackReserve;
   SIZE_T StackCommit;
   NTSTATUS LastThreadCreationStatus;
};

struct UnicodeView {
   USHORT Length;
   USHORT MaximumLength;
   ULONG Padding;
   PWSTR Buffer;
};
#pragma pack(pop)

static_assert(offsetof(HandleSnapshot, Entries) == 0x10, "handle snapshot header");
static_assert(sizeof(HandleEntry) == 0x28, "handle snapshot entry");
static_assert(offsetof(WorkerFactoryInfo, StartParameter) == 0x50, "worker factory start parameter");

struct Template {
   std::uint64_t vfuncs = 0;
   std::uint64_t directCallback = 0;
   bool ok = false;
};

bool query_handles(HANDLE process, std::vector<std::uint8_t> &out)
{
   const auto fn = nt_api<NtQueryInformationProcessFn>("NtQueryInformationProcess");
   if (!fn) return false;

   ULONG size = 0x20000;
   for (int attempt = 0; attempt < 12; ++attempt) {
      out.assign(size, 0);
      ULONG returned = 0;
      const NTSTATUS status = fn(process, kProcessHandleInformation, out.data(), size, &returned);
      if (status == kInfoLengthMismatch) {
         size = returned > size ? returned + 0x2000 : size * 2;
         continue;
      }
      if (status < 0) return false;
      return true;
   }
   return false;
}

std::size_t entry_count(const std::vector<std::uint8_t> &buffer)
{
   if (buffer.size() < offsetof(HandleSnapshot, Entries)) return 0;
   const auto *snapshot = reinterpret_cast<const HandleSnapshot *>(buffer.data());
   const std::size_t maximum =
      (buffer.size() - offsetof(HandleSnapshot, Entries)) / sizeof(HandleEntry);
   return snapshot->NumberOfHandles > maximum ? maximum : snapshot->NumberOfHandles;
}

bool local_type_name(HANDLE object, wchar_t *out, std::size_t count)
{
   const auto fn = nt_api<NtQueryObjectFn>("NtQueryObject");
   if (!fn || count < 2) return false;

   std::uint8_t buffer[0x400]{};
   if (fn(object, 2, buffer, sizeof(buffer), nullptr) < 0) return false;
   const auto *view = reinterpret_cast<const UnicodeView *>(buffer);
   if (!view->Buffer || view->Length == 0 || view->Length > 0x300) return false;
   if (static_cast<std::size_t>(view->Length) / 2 + 1 > count) return false;
   std::memcpy(out, view->Buffer, view->Length);
   out[view->Length / 2] = 0;
   return true;
}

int local_type_index(HANDLE handle)
{
   std::vector<std::uint8_t> buffer;
   if (!query_handles(GetCurrentProcess(), buffer)) return -1;
   const auto *snapshot = reinterpret_cast<const HandleSnapshot *>(buffer.data());
   const std::size_t count = entry_count(buffer);
   for (std::size_t i = 0; i < count; ++i) {
      if (snapshot->Entries[i].HandleValue == reinterpret_cast<ULONG_PTR>(handle))
         return static_cast<int>(snapshot->Entries[i].ObjectTypeIndex);
   }
   return -1;
}

bool snapshot_values(std::vector<ULONG_PTR> &out)
{
   out.clear();
   std::vector<std::uint8_t> buffer;
   if (!query_handles(GetCurrentProcess(), buffer)) return false;
   const auto *snapshot = reinterpret_cast<const HandleSnapshot *>(buffer.data());
   const std::size_t count = entry_count(buffer);
   for (std::size_t i = 0; i < count; ++i) out.push_back(snapshot->Entries[i].HandleValue);
   return true;
}

void NTAPI dummy_io_callback(PTP_CALLBACK_INSTANCE, PVOID, PVOID, ULONG, ULONG_PTR, PTP_IO) {}

// The pool object's layout is not documented, so a real one is created and the two
// function pointers are read out of it; the target's copy is found by adding the
// ntdll delta.
Template build_template(int &workerFactoryTypeIndex)
{
   workerFactoryTypeIndex = -1;
   Template result;

   std::vector<ULONG_PTR> before;
   snapshot_values(before);

   char directory[MAX_PATH]{};
   char path[MAX_PATH]{};
   GetTempPathA(MAX_PATH, directory);
   GetTempFileNameA(directory, "psx", 0, path);

   HANDLE file = CreateFileA(path, GENERIC_READ | GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
      FILE_ATTRIBUTE_TEMPORARY | FILE_FLAG_DELETE_ON_CLOSE | FILE_FLAG_OVERLAPPED, nullptr);
   if (file != INVALID_HANDLE_VALUE) {
      PTP_IO io = CreateThreadpoolIo(file, dummy_io_callback, nullptr, nullptr);
      if (io) {
         result.vfuncs = *reinterpret_cast<std::uint64_t *>(reinterpret_cast<std::uint8_t *>(io) + 0x08);
         result.directCallback =
            *reinterpret_cast<std::uint64_t *>(reinterpret_cast<std::uint8_t *>(io) + 0x100);
         result.ok = result.vfuncs != 0 && result.directCallback != 0;
         CloseThreadpoolIo(io);
      }
      CloseHandle(file);
   }

   // Type index comes from the same snapshot entry, not a second lookup.
   const auto scan_for_factory = [&]() {
      std::vector<std::uint8_t> buffer;
      if (!query_handles(GetCurrentProcess(), buffer)) return -1;
      const auto *snap = reinterpret_cast<const HandleSnapshot *>(buffer.data());
      const std::size_t total = entry_count(buffer);
      wchar_t name[128]{};
      for (std::size_t i = 0; i < total; ++i) {
         const HANDLE value = reinterpret_cast<HANDLE>(snap->Entries[i].HandleValue);
         if (!local_type_name(value, name, 128)) continue;
         if (wcscmp(name, L"TpWorkerFactory") == 0)
            return static_cast<int>(snap->Entries[i].ObjectTypeIndex);
      }
      return -1;
   };

   workerFactoryTypeIndex = scan_for_factory();
   if (workerFactoryTypeIndex < 0) {
      // No threadpool I/O yet: create a plain pool and rescan.
      PTP_POOL extra = CreateThreadpool(nullptr);
      workerFactoryTypeIndex = scan_for_factory();
      if (extra) CloseThreadpool(extra);
   }

   return result;
}

std::uint64_t target_ntdll_base(DWORD pid)
{
   const HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPMODULE | TH32CS_SNAPMODULE32, pid);
   if (snapshot == INVALID_HANDLE_VALUE) return 0;

   MODULEENTRY32W module{};
   module.dwSize = sizeof(module);
   std::uint64_t base = 0;
   if (Module32FirstW(snapshot, &module)) {
      do {
         if (_wcsicmp(module.szModule, L"ntdll.dll") == 0) {
            base = reinterpret_cast<std::uint64_t>(module.modBaseAddr);
            break;
         }
      } while (Module32NextW(snapshot, &module));
   }
   CloseHandle(snapshot);
   return base;
}

HANDLE duplicate_port(HANDLE process, HANDLE port)
{
   HANDLE local = nullptr;
   if (DuplicateHandle(process, port, GetCurrentProcess(), &local, kIoCompletionModifyState,
          FALSE, 0))
      return local;
   if (DuplicateHandle(process, port, GetCurrentProcess(), &local, 0, FALSE,
          DUPLICATE_SAME_ACCESS))
      return local;
   return nullptr;
}

} // namespace

bool dispatch_via_thread_pool(HANDLE process, DWORD pid, void *stub,
   std::uint64_t remotePage, std::uint64_t argument)
{
   const auto setIo = nt_api<NtSetIoCompletionFn>("NtSetIoCompletion");
   const auto queryFactory =
      nt_api<NtQueryInformationWorkerFactoryFn>("NtQueryInformationWorkerFactory");
   set_stage2("no-api", 0, 0);
   if (!setIo || !queryFactory) return false;

   // Object type index of a completion port in this process.
   HANDLE probe = CreateIoCompletionPort(INVALID_HANDLE_VALUE, nullptr, 0, 1);
   set_stage2("no-probe", 0, 0);
   if (!probe) return false;
   const int ioTypeIndex = local_type_index(probe);
   CloseHandle(probe);
   set_stage2("no-io-type idx=", ioTypeIndex ? ioTypeIndex : 0, 0);
   if (ioTypeIndex < 0) return false;

   int workerFactoryTypeIndex = -1;
   const Template tpl = build_template(workerFactoryTypeIndex);
   set_stage2("no-template ok=", tpl.ok ? 1 : 0, workerFactoryTypeIndex);
   if (!tpl.ok || workerFactoryTypeIndex < 0) return false;

   const std::uint64_t localNtdll =
      reinterpret_cast<std::uint64_t>(GetModuleHandleW(L"ntdll.dll"));
   const std::uint64_t remoteNtdll = target_ntdll_base(pid);
   set_stage2("no-ntdll", static_cast<long>(localNtdll), static_cast<long>(remoteNtdll));
   if (!localNtdll || !remoteNtdll) return false;
   const auto ntdllDelta = static_cast<std::int64_t>(remoteNtdll - localNtdll);

   std::vector<std::uint8_t> handleBuffer;
   set_stage2("no-handles", 0, 0);
   if (!query_handles(process, handleBuffer)) return false;
   const auto *snapshot = reinterpret_cast<const HandleSnapshot *>(handleBuffer.data());
   const std::size_t count = entry_count(handleBuffer);

   std::vector<ULONG_PTR> ports;
   std::vector<ULONG_PTR> factories;
   for (std::size_t i = 0; i < count; ++i) {
      const int type = static_cast<int>(snapshot->Entries[i].ObjectTypeIndex);
      if (type == ioTypeIndex) ports.push_back(snapshot->Entries[i].HandleValue);
      else if (type == workerFactoryTypeIndex) factories.push_back(snapshot->Entries[i].HandleValue);
   }
   set_stage2("no-ports ports=", static_cast<long>(ports.size()), static_cast<long>(factories.size()));
   if (ports.empty() || factories.empty()) return false;

   std::uint64_t pool = 0;
   HANDLE portValue = nullptr;
   for (ULONG_PTR factoryValue : factories) {
      HANDLE factory = nullptr;
      if (!DuplicateHandle(process, reinterpret_cast<HANDLE>(factoryValue), GetCurrentProcess(),
             &factory, 0x0008 /* WORKER_FACTORY_QUERY_INFORMATION */, FALSE, 0)
         && !DuplicateHandle(process, reinterpret_cast<HANDLE>(factoryValue), GetCurrentProcess(),
            &factory, 0, FALSE, DUPLICATE_SAME_ACCESS))
         continue;

      WorkerFactoryInfo info{};
      const NTSTATUS status = queryFactory(factory, kWorkerFactoryBasicInformation, &info,
         sizeof(info), nullptr);
      CloseHandle(factory);
      if (status < 0) continue;

      const auto candidatePool = reinterpret_cast<std::uint64_t>(info.StartParameter);
      if (!candidatePool || (candidatePool & 7)) continue;

      std::uint64_t candidatePort = 0;
      if (!ReadProcessMemory(process, reinterpret_cast<LPCVOID>(candidatePool + 0x40),
             &candidatePort, sizeof(candidatePort), nullptr))
         continue;
      if (!candidatePort) continue;
      if (std::find(ports.begin(), ports.end(), static_cast<ULONG_PTR>(candidatePort))
         == ports.end())
         continue;

      pool = candidatePool;
      portValue = reinterpret_cast<HANDLE>(static_cast<ULONG_PTR>(candidatePort));
      break;
   }
   set_stage2("no-pool pair", static_cast<long>(ports.size()), static_cast<long>(factories.size()));
   if (!pool || !portValue) return false;

   const HANDLE port = duplicate_port(process, portValue);
   set_stage2("no-port-dup", 0, 0);
   if (!port) return false;

   const std::uint64_t cave = remotePage;
   const auto selfAddress = [cave](std::size_t offset) { return cave + offset; };

   std::uint8_t fake[0x130]{};
   const auto put = [&fake](std::size_t offset, std::uint64_t value) {
      std::memcpy(fake + offset, &value, sizeof(value));
   };
   put(0x00, 2);
   put(0x08, static_cast<std::uint64_t>(tpl.vfuncs) + static_cast<std::uint64_t>(ntdllDelta));
   put(0x28, selfAddress(0x28));
   put(0x30, selfAddress(0x28));
   put(0x38, 1);
   put(0x50, reinterpret_cast<std::uint64_t>(stub));
   put(0x58, reinterpret_cast<std::uint64_t>(stub));
   put(0x90, pool);
   put(0x98, selfAddress(0x98));
   put(0xA0, selfAddress(0x98));
   put(0x100, static_cast<std::uint64_t>(tpl.directCallback) + static_cast<std::uint64_t>(ntdllDelta));
   put(0x118, 1);

   SIZE_T written = 0;
   if (!WriteProcessMemory(process,
          reinterpret_cast<LPVOID>(static_cast<ULONG_PTR>(cave)), fake, sizeof(fake), &written)
      || written != sizeof(fake)) {
      set_stage2("fake-write", 0, 0);
      CloseHandle(port);
      return false;
   }

   // The pool hands the completion key to the planted callback as its context
   // argument, so the caller can make the worker call `stub(argument)` with any
   // value -- a module path for LoadLibraryA, for instance -- instead of the
   // fake object's own address.
   const std::uint64_t context = argument != 0 ? argument : selfAddress(0xC8);
   const NTSTATUS posted = setIo(port,
      reinterpret_cast<PVOID>(static_cast<ULONG_PTR>(context)), stub, 0, 0);
   set_stage2(posted >= 0 ? "posted" : "post-failed", static_cast<long>(posted), 0);
   CloseHandle(port);
   return posted >= 0;
}

} // namespace prismshade::windows
