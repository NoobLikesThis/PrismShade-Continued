#include <windows.h>
#include <cstdio>
int main(int argc, char **argv)
{
   if (argc < 2) return 2;
   wchar_t path[MAX_PATH]{};
   MultiByteToWideChar(CP_UTF8, 0, argv[1], -1, path, MAX_PATH);
   HMODULE dll = LoadLibraryW(path);
   if (!dll) { std::printf("load failed %lu\n", GetLastError()); return 1; }
   auto value = reinterpret_cast<int (*)()>(GetProcAddress(dll, "PackFixtureValue"));
   std::printf("value=%d\n", value ? value() : -1);
   return value && value() == 42 ? 0 : 3;
}
