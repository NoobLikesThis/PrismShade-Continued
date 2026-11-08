#include "MSExternalReader.h"

#include <tlhelp32.h>

#include <cstdio>
#include <string>

namespace prismshade::windows {
namespace {

// A depth frame is a few megabytes; anything at or above this is a bug in the
// caller, not a real read, and is refused before it reaches the target.
constexpr std::size_t kMaxRead = 16u * 1024u * 1024u;
constexpr std::uint64_t kMinAddress = 0x10000;
constexpr std::size_t kMaxModules = 4096;

}

ExternalReader::~ExternalReader()
{
   detach();
}

void ExternalReader::detach()
{
   if (process_ != nullptr) CloseHandle(process_);
   process_ = nullptr;
   pid_ = 0;
}

bool ExternalReader::attach(std::uint32_t pid, std::wstring *stage)
{
   detach();
   if (pid == 0) {
      if (stage != nullptr) *stage = L"invalid-pid";
      return false;
   }

   const DWORD candidates[] = {
      PROCESS_VM_READ | PROCESS_QUERY_LIMITED_INFORMATION | SYNCHRONIZE,
      PROCESS_VM_READ | PROCESS_QUERY_INFORMATION | SYNCHRONIZE,
   };
   for (DWORD rights : candidates) {
      HANDLE process = OpenProcess(rights, FALSE, pid);
      if (process == nullptr) continue;
      process_ = process;
      pid_ = pid;
      if (stage != nullptr) *stage = rights == candidates[0] ? L"attached-limited" : L"attached-query";
      return true;
   }

   if (stage != nullptr) {
      wchar_t text[64]{};
      _snwprintf_s(text, _TRUNCATE, L"open-failed %lu", GetLastError());
      *stage = text;
   }
   return false;
}

bool ExternalReader::alive() const
{
   if (process_ == nullptr) return false;
   if (WaitForSingleObject(process_, 0) == WAIT_TIMEOUT) return true;
   // A wait can fail instead of signalling when the granted rights change; the
   // exit code answers the same question without needing SYNCHRONIZE to work.
   DWORD code = 0;
   return GetExitCodeProcess(process_, &code) != FALSE && code == STILL_ACTIVE;
}

bool ExternalReader::image(std::wstring *path) const
{
   if (process_ == nullptr || path == nullptr) return false;
   wchar_t buffer[1024]{};
   DWORD length = static_cast<DWORD>(sizeof(buffer) / sizeof(buffer[0]));
   if (QueryFullProcessImageNameW(process_, 0, buffer, &length) == FALSE) return false;
   path->assign(buffer, length);
   return true;
}

bool ExternalReader::validate_pe(std::uint64_t base) const
{
   std::uint16_t dos = 0;
   if (!read(base, &dos, sizeof(dos)) || dos != 0x5A4D) return false;

   std::int32_t headerOffset = 0;
   if (!read(base + 0x3C, &headerOffset, sizeof(headerOffset))) return false;
   if (headerOffset <= 0 || headerOffset > 0x1000) return false;

   std::uint32_t signature = 0;
   if (!read(base + static_cast<std::uint64_t>(headerOffset), &signature, sizeof(signature))) return false;
   return signature == 0x00004550u;
}

bool ExternalReader::module(const std::wstring &name, Module *out) const
{
   if (process_ == nullptr || out == nullptr || name.empty()) return false;

   HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPMODULE | TH32CS_SNAPMODULE32, pid_);
   if (snapshot == INVALID_HANDLE_VALUE) return false;

   MODULEENTRY32W entry{};
   entry.dwSize = sizeof(entry);
   bool found = false;
   if (Module32FirstW(snapshot, &entry) != FALSE) {
      std::size_t seen = 0;
      do {
         if (++seen > kMaxModules) break;
         if (_wcsicmp(entry.szModule, name.c_str()) != 0) continue;
         const auto base = reinterpret_cast<std::uintptr_t>(entry.modBaseAddr);
         if (validate_pe(static_cast<std::uint64_t>(base))) {
            out->base = base;
            out->size = entry.modBaseSize;
            found = true;
         }
         break;
      } while (Module32NextW(snapshot, &entry) != FALSE);
   }

   CloseHandle(snapshot);
   return found;
}

bool ExternalReader::read(std::uint64_t address, void *out, std::size_t size) const
{
   if (process_ == nullptr || out == nullptr || size == 0 || size > kMaxRead) return false;
   if (address < kMinAddress || address > UINT64_MAX - size) return false;

   SIZE_T copied = 0;
   const BOOL ok = ReadProcessMemory(process_, reinterpret_cast<LPCVOID>(address), out, size, &copied);
   return ok != FALSE && copied == size;
}

}
