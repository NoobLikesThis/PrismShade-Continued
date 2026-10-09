#include "../bridge/MSDepthCapture.h"

static HMODULE runtimeModule = nullptr;

extern "C" __declspec(dllexport) DWORD WINAPI prism_runtime_start(void *)
{
   HMODULE pinned = nullptr;
   if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN,
      reinterpret_cast<LPCWSTR>(runtimeModule), &pinned)) return GetLastError();
   try {
      return prismshade::windows::capture_start();
   } catch (...) {
      return ERROR_UNHANDLED_EXCEPTION;
   }
}

extern "C" __declspec(dllexport) DWORD WINAPI prism_runtime_stop(void *)
{
   try {
      return prismshade::windows::capture_stop();
   } catch (...) {
      return ERROR_UNHANDLED_EXCEPTION;
   }
}

BOOL WINAPI DllMain(HINSTANCE module, DWORD reason, LPVOID)
{
   if (reason == DLL_PROCESS_ATTACH) runtimeModule = module;
   return TRUE;
}
