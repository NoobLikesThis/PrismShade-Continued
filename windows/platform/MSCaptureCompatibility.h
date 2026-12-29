#pragma once

#include <cstdint>

#ifdef _WIN32
#include "MSWin32.h"
#endif

namespace prismshade::windows {

inline bool supports_capture_hooks(std::uint16_t nativeMachine)
{
   return nativeMachine == 0x8664;
}

#ifdef _WIN32
inline bool capture_native_machine(USHORT &nativeMachine)
{
   using Architecture = BOOL (WINAPI *)(HANDLE, USHORT *, USHORT *);
   const auto query = function_address<Architecture>(GetModuleHandleW(L"kernel32.dll"), "IsWow64Process2");
   if (!query) {
      SetLastError(ERROR_PROC_NOT_FOUND);
      return false;
   }
   USHORT processMachine = 0;
   return query(GetCurrentProcess(), &processMachine, &nativeMachine) != FALSE;
}
#endif

}
