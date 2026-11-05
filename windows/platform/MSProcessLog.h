#pragma once

#include "MSWin32.h"

#include <filesystem>
#include <share.h>

#ifndef PRISMSHADE_BUILD_ID
#define PRISMSHADE_BUILD_ID "development"
#endif

namespace prismshade::windows {

inline std::filesystem::path fallback_logs()
{
   wchar_t local[32768]{};
   const DWORD length = GetEnvironmentVariableW(L"LOCALAPPDATA", local, 32768);
   return length != 0 && length < 32768 ? std::filesystem::path(local) / L"PrismShade/Logs" : std::filesystem::path{};
}

inline std::filesystem::path module_directory(LPCWSTR address)
{
   HMODULE module = nullptr;
   const DWORD flags = GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT;
   if (!GetModuleHandleExW(flags, address, &module)) return {};
   wchar_t path[32768]{};
   const DWORD length = GetModuleFileNameW(module, path, 32768);
   return length != 0 && length < 32768 ? std::filesystem::path(path).parent_path() : std::filesystem::path{};
}

class ProcessLog {
public:
   ProcessLog(const std::filesystem::path &kit, const wchar_t *role,
      const std::filesystem::path &fallback = fallback_logs()) {
      SYSTEMTIME time{};
      GetSystemTime(&time);
      wchar_t stamp[96]{};
      swprintf_s(stamp, L"%04u%02u%02u-%02u%02u%02u-%03u-%lu.log", static_cast<unsigned int>(time.wYear),
         static_cast<unsigned int>(time.wMonth), static_cast<unsigned int>(time.wDay), static_cast<unsigned int>(time.wHour),
         static_cast<unsigned int>(time.wMinute), static_cast<unsigned int>(time.wSecond),
         static_cast<unsigned int>(time.wMilliseconds), GetCurrentProcessId());
      for (const auto &candidate : {kit.empty() ? std::filesystem::path{} : kit / L"logs", fallback}) {
         if (candidate.empty()) continue;
         std::error_code error;
         std::filesystem::create_directories(candidate, error);
         if (error) continue;
         const auto file = candidate / (std::wstring(role) + L"-" + stamp);
         // _wfsopen on every toolchain: the log is read live by the tester while
         // this process appends to it, and _wfopen_s cannot open a file for sharing.
         file_ = _wfsopen(file.c_str(), L"a", _SH_DENYNO);
         if (file_) { path_ = file; setvbuf(file_, nullptr, _IONBF, 0); break; }
      }
      if (file_) std::fprintf(file_, "BUILD %s process=%lu\n", PRISMSHADE_BUILD_ID, GetCurrentProcessId());
   }
   ~ProcessLog() { if (file_) std::fclose(file_); }
   ProcessLog(const ProcessLog &) = delete;
   ProcessLog &operator=(const ProcessLog &) = delete;
   FILE *file() const { return file_; }
   const std::filesystem::path &path() const { return path_; }
   std::filesystem::path directory() const { return path_.parent_path(); }

private:
   FILE *file_ = nullptr;
   std::filesystem::path path_;
};

}
