#pragma once

#include "../platform/MSWin32.h"

namespace prismshade::windows {

struct FixtureShutdownResult {
   DWORD pid = 0;
   const wchar_t *windowClass = nullptr;
   HWND window = nullptr;
   DWORD error = ERROR_SUCCESS;
   bool requested = false;
};

inline BOOL CALLBACK close_fixture_window(HWND window, LPARAM data)
{
   auto &result = *reinterpret_cast<FixtureShutdownResult *>(data);
   DWORD pid = 0;
   GetWindowThreadProcessId(window, &pid);
   if (pid != result.pid || result.window) return TRUE;

   wchar_t windowClass[256]{};
   const bool expectedClass = GetClassNameW(window, windowClass, 256) != 0
      && wcscmp(windowClass, result.windowClass) == 0;
   if (!expectedClass) return TRUE;

   result.window = window;
   result.requested = PostMessageW(window, WM_CLOSE, 0, 0) != FALSE;
   if (!result.requested) result.error = GetLastError();
   return TRUE;
}

inline FixtureShutdownResult request_fixture_shutdown(HANDLE child, const wchar_t *windowClass)
{
   FixtureShutdownResult result{};
   result.windowClass = windowClass;
   result.pid = GetProcessId(child);
   if (result.pid == 0) {
      result.error = GetLastError();
      return result;
   }

   const DWORD waited = WaitForSingleObject(child, 0);
   if (waited != WAIT_TIMEOUT) {
      result.error = waited == WAIT_FAILED ? GetLastError() : ERROR_PROCESS_ABORTED;
      return result;
   }

   SetLastError(ERROR_SUCCESS);
   if (!EnumWindows(close_fixture_window, reinterpret_cast<LPARAM>(&result))) {
      result.error = GetLastError();
      if (result.error == ERROR_SUCCESS) result.error = ERROR_GEN_FAILURE;
      result.requested = false;
      return result;
   }
   if (!result.window) result.error = ERROR_NOT_FOUND;
   return result;
}

}
