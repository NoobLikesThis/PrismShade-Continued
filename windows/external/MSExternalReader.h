#pragma once

// Out-of-process reader for a live client.
//
// Measured on this machine: anything we put *inside* RobloxPlayerBeta.exe dies
// (manual map in 3-8 s, LoadLibrary delivery in 8-24 s, control DLL included).
// The only path that has survived every sample is the one that never enters the
// process, so this type is the whole access surface for that path: a handle
// opened with the narrowest rights that work, a module base confirmed by its PE
// headers, and a bounded read primitive.
//
// Rights deliberately stop at VM_READ | QUERY_*: PROCESS_ALL_ACCESS is the
// loudest request a process can make and buys nothing here.

#include <cstddef>
#include <cstdint>
#include <string>

// windows.h defines min/max as macros, which breaks std::min/std::max in any
// translation unit that includes this header first.
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

namespace prismshade::windows {

class ExternalReader {
public:
   struct Module {
      std::uintptr_t base = 0;
      std::uintptr_t size = 0;
   };

   ExternalReader() = default;
   ~ExternalReader();

   ExternalReader(const ExternalReader &) = delete;
   ExternalReader &operator=(const ExternalReader &) = delete;

   // Opens the target.  `stage` receives a short reason on failure and the
   // rights actually granted on success.
   bool attach(std::uint32_t pid, std::wstring *stage = nullptr);

   // False once the target has exited; the handle is still valid to close.
   bool alive() const;

   // Full image path, used to learn which module name to look for.
   bool image(std::wstring *path) const;

   // Module base/size, accepted only when the image really starts with MZ and
   // a PE signature.  A stale or reused address is refused instead of trusted.
   bool module(const std::wstring &name, Module *out) const;

   // Bounded read.  Returns false on a short read: "got partial data" is not
   // "read succeeded", and callers must not act on a partially filled buffer.
   bool read(std::uint64_t address, void *out, std::size_t size) const;

   std::uint32_t pid() const { return pid_; }

   void detach();

private:
   bool validate_pe(std::uint64_t base) const;

   HANDLE process_ = nullptr;
   std::uint32_t pid_ = 0;
};

// `probe <pid> [samples]` -- attaches, resolves the main module, times N reads
// and reports whether the target is still alive afterwards.
int probe_command(int count, wchar_t **arguments);

}
