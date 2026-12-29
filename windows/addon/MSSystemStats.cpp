#include "MSSystemStats.h"

#ifndef NOMINMAX
#define NOMINMAX
#endif

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif

#include <windows.h>

#include <dxgi.h>
#include <pdh.h>
#include <pdhmsg.h>
#include <psapi.h>

#include <algorithm>
#include <atomic>
#include <vector>

#include "MSMenuModel.h"

namespace prismshade::menu {

namespace {

constexpr ULONGLONG kRequestMilliseconds = 2000;
constexpr DWORD kStepMilliseconds = 100;
constexpr int kStepsPerSample = 10;
// The graphics engines' instances follow the processes that use them, so
// the query is built again now and then to pick up new ones.
constexpr int kSamplesPerQuery = 30;

// What the drawing thread and the sampling thread share.
struct Shared {
   SRWLOCK lock = SRWLOCK_INIT;
   SystemSnapshot snapshot;
   std::atomic<std::uint32_t> game_process{0};
   std::atomic<ULONGLONG> wanted_until{0};
   std::atomic<bool> stop{false};
   std::atomic<bool> started{false};
};

Shared &shared()
{
   static Shared *instance = new Shared();

   return *instance;
}

// Its address names this module to GetModuleHandleExW.
const char kModuleAnchor = 0;

std::string narrow(const wchar_t *text)
{
   int length = WideCharToMultiByte(CP_UTF8, 0, text, -1, nullptr, 0, nullptr, nullptr);

   if (length <= 1) {
      return std::string();
   }

   std::string result(static_cast<std::size_t>(length - 1), '\0');
   WideCharToMultiByte(CP_UTF8, 0, text, -1, result.data(), length, nullptr, nullptr);

   return result;
}

std::string trimmed_name(std::string name)
{
   std::size_t first = name.find_first_not_of(' ');
   std::size_t last = name.find_last_not_of(' ');

   return first == std::string::npos ? std::string() : name.substr(first, last - first + 1);
}

std::uint64_t ticks(const FILETIME &time)
{
   return (static_cast<std::uint64_t>(time.dwHighDateTime) << 32) | time.dwLowDateTime;
}

std::string processor_name()
{
   wchar_t name[128]{};
   DWORD size = sizeof(name);
   LSTATUS status = RegGetValueW(HKEY_LOCAL_MACHINE, L"HARDWARE\\DESCRIPTION\\System\\CentralProcessor\\0", L"ProcessorNameString",
                                 RRF_RT_REG_SZ, nullptr, name, &size);

   return status == ERROR_SUCCESS ? trimmed_name(narrow(name)) : std::string();
}

// The adapter with the most dedicated memory: the discrete card where there
// is one, which is the one the game runs on in almost every case.
struct Adapter {
   std::string name;
   std::string counter_name;
   double memory = -1.0;
};

Adapter main_adapter()
{
   Adapter chosen;
   IDXGIFactory1 *factory = nullptr;

   if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory)))) {
      return chosen;
   }

   for (UINT index = 0;; index++) {
      IDXGIAdapter1 *adapter = nullptr;

      if (FAILED(factory->EnumAdapters1(index, &adapter)) || adapter == nullptr) {
         break;
      }

      DXGI_ADAPTER_DESC1 description{};
      bool described = SUCCEEDED(adapter->GetDesc1(&description));
      bool is_software = (description.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) != 0;
      double memory = static_cast<double>(description.DedicatedVideoMemory);

      if (described && !is_software && memory > chosen.memory) {
         chosen.name = trimmed_name(narrow(description.Description));
         chosen.counter_name = gpu_adapter_name(static_cast<std::uint32_t>(description.AdapterLuid.HighPart),
                                                description.AdapterLuid.LowPart);
         chosen.memory = memory;
      }

      adapter->Release();
   }

   factory->Release();

   return chosen;
}

// A process's share of every logical processor between two readings.
class ProcessClock {
public:
   double percent(HANDLE process, std::uint64_t now, DWORD processors)
   {
      FILETIME created{};
      FILETIME exited{};
      FILETIME kernel{};
      FILETIME user{};

      if (process == nullptr || !GetProcessTimes(process, &created, &exited, &kernel, &user)) {
         valid_ = false;
         return -1.0;
      }

      std::uint64_t busy = ticks(kernel) + ticks(user);
      double result = -1.0;
      bool has_previous = valid_ && now > previous_time_ && busy >= previous_busy_;

      if (has_previous) {
         double elapsed = static_cast<double>(now - previous_time_) * static_cast<double>(processors);
         result = std::min(100.0, 100.0 * static_cast<double>(busy - previous_busy_) / elapsed);
      }

      previous_busy_ = busy;
      previous_time_ = now;
      valid_ = true;

      return result;
   }

   void reset()
   {
      valid_ = false;
   }

private:
   std::uint64_t previous_busy_ = 0;
   std::uint64_t previous_time_ = 0;
   bool valid_ = false;
};

double working_set(HANDLE process)
{
   PROCESS_MEMORY_COUNTERS counters{};
   counters.cb = sizeof(counters);

   if (process == nullptr || !K32GetProcessMemoryInfo(process, &counters, sizeof(counters))) {
      return -1.0;
   }

   return static_cast<double>(counters.WorkingSetSize);
}

std::vector<GpuEngineReading> counter_readings(PDH_HCOUNTER counter)
{
   std::vector<GpuEngineReading> readings;
   DWORD size = 0;
   DWORD count = 0;
   const DWORD format = PDH_FMT_DOUBLE | PDH_FMT_NOCAP100;

   if (counter == nullptr || PdhGetFormattedCounterArrayW(counter, format, &size, &count, nullptr) != static_cast<PDH_STATUS>(PDH_MORE_DATA)) {
      return readings;
   }

   std::vector<unsigned char> buffer(size);
   auto *items = reinterpret_cast<PDH_FMT_COUNTERVALUE_ITEM_W *>(buffer.data());

   if (PdhGetFormattedCounterArrayW(counter, format, &size, &count, items) != ERROR_SUCCESS) {
      return readings;
   }

   readings.reserve(count);

   for (DWORD index = 0; index < count; index++) {
      bool usable = items[index].FmtValue.CStatus == PDH_CSTATUS_VALID_DATA || items[index].FmtValue.CStatus == PDH_CSTATUS_NEW_DATA;

      if (usable) {
         readings.push_back(GpuEngineReading{narrow(items[index].szName), items[index].FmtValue.doubleValue});
      }
   }

   return readings;
}

class Sampler {
public:
   Sampler() : cpu_name_(processor_name()), adapter_(main_adapter())
   {
      processors_ = std::max<DWORD>(1, GetActiveProcessorCount(ALL_PROCESSOR_GROUPS));
   }

   ~Sampler()
   {
      close_query();

      if (game_ != nullptr) {
         CloseHandle(game_);
      }
   }

   Sampler(const Sampler &) = delete;
   Sampler &operator=(const Sampler &) = delete;

   void sample(std::uint32_t game_process)
   {
      SystemSnapshot next;
      next.sampled = true;
      next.cpu_name = cpu_name_;
      next.gpu_name = adapter_.name;
      next.gpu_memory_total = adapter_.memory;

      FILETIME now_time{};
      GetSystemTimeAsFileTime(&now_time);
      std::uint64_t now = ticks(now_time);

      follow_game(game_process);
      sample_processor(next, now);
      sample_memory(next);
      sample_graphics(next, game_process);

      AcquireSRWLockExclusive(&shared().lock);
      shared().snapshot = next;
      ReleaseSRWLockExclusive(&shared().lock);
   }

private:
   void follow_game(std::uint32_t game_process)
   {
      if (game_process == game_process_) {
         return;
      }

      if (game_ != nullptr) {
         CloseHandle(game_);
         game_ = nullptr;
      }

      game_process_ = game_process;
      game_clock_.reset();

      if (game_process != 0) {
         game_ = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, game_process);
      }
   }

   void sample_processor(SystemSnapshot &next, std::uint64_t now)
   {
      FILETIME idle{};
      FILETIME kernel{};
      FILETIME user{};

      if (GetSystemTimes(&idle, &kernel, &user)) {
         // The kernel time includes the idle time.
         std::uint64_t total = ticks(kernel) + ticks(user);
         std::uint64_t idle_ticks = ticks(idle);
         bool has_previous = system_valid_ && total > previous_total_;

         if (has_previous) {
            double elapsed = static_cast<double>(total - previous_total_);
            double idle_share = static_cast<double>(idle_ticks - previous_idle_) / elapsed;
            next.cpu_percent = std::clamp(100.0 * (1.0 - idle_share), 0.0, 100.0);
         }

         previous_total_ = total;
         previous_idle_ = idle_ticks;
         system_valid_ = true;
      }

      next.overlay_cpu_percent = overlay_clock_.percent(GetCurrentProcess(), now, processors_);
      next.game_cpu_percent = game_clock_.percent(game_, now, processors_);
   }

   void sample_memory(SystemSnapshot &next)
   {
      MEMORYSTATUSEX status{};
      status.dwLength = sizeof(status);

      if (GlobalMemoryStatusEx(&status)) {
         next.memory_total = static_cast<double>(status.ullTotalPhys);
         next.memory_used = static_cast<double>(status.ullTotalPhys - status.ullAvailPhys);
      }

      next.overlay_memory = working_set(GetCurrentProcess());
      next.game_memory = working_set(game_);
   }

   void sample_graphics(SystemSnapshot &next, std::uint32_t game_process)
   {
      bool rebuild = query_ == nullptr || samples_on_query_ >= kSamplesPerQuery;

      if (rebuild) {
         close_query();
         open_query();
      }

      if (query_ == nullptr || PdhCollectQueryData(query_) != ERROR_SUCCESS) {
         return;
      }

      samples_on_query_++;

      // A rate needs two collections, so a fresh query keeps the last
      // values for one sample rather than blanking them.
      if (samples_on_query_ < 2) {
         next.gpu_percent = last_gpu_.total;
         next.game_gpu_percent = last_gpu_.game;
         next.overlay_gpu_percent = last_gpu_.overlay;
         next.gpu_memory_used = last_gpu_memory_;
         return;
      }

      std::vector<GpuEngineReading> engines = counter_readings(engines_);

      if (!engines.empty()) {
         GpuLoad load = gpu_load(engines, game_process, GetCurrentProcessId(), adapter_.counter_name);
         next.gpu_percent = load.total;
         next.game_gpu_percent = game_process != 0 ? load.game : -1.0;
         next.overlay_gpu_percent = load.overlay;
         last_gpu_ = {next.gpu_percent, next.game_gpu_percent, next.overlay_gpu_percent};
      }

      std::vector<GpuEngineReading> memory = counter_readings(adapter_memory_);

      if (!memory.empty()) {
         next.gpu_memory_used = adapter_total(memory, adapter_.counter_name);
         last_gpu_memory_ = next.gpu_memory_used;
      }
   }

   void open_query()
   {
      samples_on_query_ = 0;

      if (PdhOpenQueryW(nullptr, 0, &query_) != ERROR_SUCCESS) {
         query_ = nullptr;
         return;
      }

      if (PdhAddEnglishCounterW(query_, L"\\GPU Engine(*)\\Utilization Percentage", 0, &engines_) != ERROR_SUCCESS) {
         engines_ = nullptr;
      }

      if (PdhAddEnglishCounterW(query_, L"\\GPU Adapter Memory(*)\\Dedicated Usage", 0, &adapter_memory_) != ERROR_SUCCESS) {
         adapter_memory_ = nullptr;
      }
   }

   void close_query()
   {
      if (query_ != nullptr) {
         PdhCloseQuery(query_);
      }

      query_ = nullptr;
      engines_ = nullptr;
      adapter_memory_ = nullptr;
   }

   struct GpuValues {
      double total = -1.0;
      double game = -1.0;
      double overlay = -1.0;
   };

   std::string cpu_name_;
   Adapter adapter_;
   DWORD processors_ = 1;
   HANDLE game_ = nullptr;
   std::uint32_t game_process_ = 0;
   ProcessClock game_clock_;
   ProcessClock overlay_clock_;
   std::uint64_t previous_total_ = 0;
   std::uint64_t previous_idle_ = 0;
   bool system_valid_ = false;
   PDH_HQUERY query_ = nullptr;
   PDH_HCOUNTER engines_ = nullptr;
   PDH_HCOUNTER adapter_memory_ = nullptr;
   int samples_on_query_ = 0;
   GpuValues last_gpu_;
   double last_gpu_memory_ = -1.0;
};

// The thread holds a reference to this module and drops it as it exits, so
// PrismShade unloading the add-on cannot unmap the code the thread is running.
DWORD WINAPI sampling_thread(LPVOID parameter)
{
   HMODULE module = static_cast<HMODULE>(parameter);

   {
      Sampler sampler;
      Shared &state = shared();

      for (;;) {
         while (!state.stop.load(std::memory_order_acquire)) {
            if (GetTickCount64() < state.wanted_until.load()) {
               sampler.sample(state.game_process.load());
            }

            for (int step = 0; step < kStepsPerSample && !state.stop.load(std::memory_order_acquire); step++) {
               Sleep(kStepMilliseconds);
            }
         }

         bool should_exit = false;
         AcquireSRWLockExclusive(&state.lock);
         if (state.stop.load(std::memory_order_acquire)) {
            state.started.store(false, std::memory_order_release);
            should_exit = true;
         }
         ReleaseSRWLockExclusive(&state.lock);
         if (should_exit) {
            break;
         }
      }
   }

   FreeLibraryAndExitThread(module, 0);
}

}

void request_system_stats(std::uint32_t game_process)
{
   Shared &state = shared();
   state.game_process.store(game_process);
   state.wanted_until.store(GetTickCount64() + kRequestMilliseconds);

   AcquireSRWLockExclusive(&state.lock);
   state.stop.store(false, std::memory_order_release);
   const bool already_started = state.started.exchange(true, std::memory_order_acq_rel);
   ReleaseSRWLockExclusive(&state.lock);

   if (already_started) {
      return;
   }

   HMODULE module = nullptr;
   bool referenced = GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS, reinterpret_cast<LPCWSTR>(&kModuleAnchor), &module) != FALSE;
   HANDLE thread = referenced ? CreateThread(nullptr, 0, sampling_thread, module, 0, nullptr) : nullptr;

   if (thread == nullptr) {
      if (referenced) {
         FreeLibrary(module);
      }

      AcquireSRWLockExclusive(&state.lock);
      state.started.store(false, std::memory_order_release);
      ReleaseSRWLockExclusive(&state.lock);
      return;
   }

   CloseHandle(thread);
}

SystemSnapshot system_stats()
{
   AcquireSRWLockShared(&shared().lock);
   SystemSnapshot snapshot = shared().snapshot;
   ReleaseSRWLockShared(&shared().lock);

   return snapshot;
}

void stop_system_stats()
{
   Shared &state = shared();
   AcquireSRWLockExclusive(&state.lock);
   state.stop.store(true, std::memory_order_release);
   ReleaseSRWLockExclusive(&state.lock);
}

}
