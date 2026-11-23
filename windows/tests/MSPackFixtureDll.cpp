#include <windows.h>

extern "C" __declspec(dllexport) int PackFixtureValue() { return 42; }

BOOL WINAPI DllMain(HINSTANCE, DWORD reason, LPVOID)
{
   if (reason == DLL_PROCESS_ATTACH) {
      // Touch the code section so the decryptor must have run before this.
      volatile int value = PackFixtureValue();
      (void)value;
   }
   return TRUE;
}
