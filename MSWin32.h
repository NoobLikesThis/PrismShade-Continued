#pragma once

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <cstring>
#include <cstdio>
#include <string>
#include <utility>

namespace prismshade::windows {

class Handle {
public:
   explicit Handle(HANDLE value = nullptr) : value_(value) {}
   ~Handle() { reset(); }
   Handle(const Handle &) = delete;
   Handle &operator=(const Handle &) = delete;
   Handle(Handle &&other) noexcept : value_(std::exchange(other.value_, nullptr)) {}
   Handle &operator=(Handle &&other) noexcept {
      if (this != &other) reset(std::exchange(other.value_, nullptr));
      return *this;
   }
   HANDLE get() const { return value_; }
   explicit operator bool() const { return value_ != nullptr && value_ != INVALID_HANDLE_VALUE; }
   void reset(HANDLE value = nullptr) {
      if (*this) CloseHandle(value_);
      value_ = value;
   }

private:
   HANDLE value_ = nullptr;
};

// SRWLOCK-backed mutex safe with zero-initialization — no constructor needed.
// Drop-in for std::mutex: satisfies BasicLockable and Lockable concepts.
struct SrwMutex {
   SRWLOCK srw = SRWLOCK_INIT;
   void lock()     noexcept { AcquireSRWLockExclusive(&srw); }
   void unlock()   noexcept { ReleaseSRWLockExclusive(&srw); }
   bool try_lock() noexcept { return TryAcquireSRWLockExclusive(&srw) != 0; }
};

template<class Function>
Function function_address(HMODULE module, const char *name)
{
   const FARPROC address = GetProcAddress(module, name);
   Function result = nullptr;
   static_assert(sizeof(result) == sizeof(address));
   std::memcpy(&result, &address, sizeof(result));
   return result;
}

inline std::wstring depth_pipe(DWORD process)
{
   return L"\\\\.\\pipe\\PrismShadeDepth-" + std::to_wstring(process);
}

inline std::wstring color_pipe(DWORD process)
{
   return L"\\\\.\\pipe\\PrismShadeColor-" + std::to_wstring(process);
}

inline FILE *open_file(const wchar_t *path, const wchar_t *mode)
{
#ifdef _MSC_VER
   FILE *file = nullptr;
   return _wfopen_s(&file, path, mode) == 0 ? file : nullptr;
#else
   return _wfopen(path, mode);
#endif
}

}
