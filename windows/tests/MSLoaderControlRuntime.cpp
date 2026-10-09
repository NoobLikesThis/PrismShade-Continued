#include "../platform/MSWin32.h"

#include <cstdlib>

static DWORD signal_entry()
{
   const std::wstring name = L"Local\\PrismShadeLoaderEntry-" + std::to_wstring(GetCurrentProcessId());
   prismshade::windows::Handle event(OpenEventW(EVENT_MODIFY_STATE, FALSE, name.c_str()));
   if (!event || !SetEvent(event.get())) return GetLastError();
   return ERROR_SUCCESS;
}

extern "C" __declspec(dllexport) DWORD WINAPI prism_runtime_start(void *)
{
   const DWORD signaled = signal_entry();
   if (signaled != ERROR_SUCCESS) return signaled;
   wchar_t result[32]{};
   const DWORD length = GetEnvironmentVariableW(L"PRISMSHADE_LOADER_CONTROL_RETURN", result, 32);
   if (length == 0) return ERROR_SUCCESS;
   if (length >= 32) return ERROR_INVALID_DATA;
   wchar_t *end = nullptr;
   const auto value = wcstoul(result, &end, 10);
   return *end == L'\0' ? value : ERROR_INVALID_DATA;
}

extern "C" __declspec(dllexport) DWORD WINAPI prism_runtime_stop(void *)
{
   return signal_entry();
}

BOOL WINAPI DllMain(HINSTANCE, DWORD reason, LPVOID)
{
#ifdef PRISMSHADE_LOADER_REJECT
   if (reason == DLL_PROCESS_ATTACH) {
      wchar_t target[32]{};
      if (GetEnvironmentVariableW(L"PRISMSHADE_LOADER_CONTROL_TARGET", target, 32) != 0)
         return wcstoul(target, nullptr, 10) != GetCurrentProcessId();
   }
#else
   (void)reason;
#endif
   return TRUE;
}
