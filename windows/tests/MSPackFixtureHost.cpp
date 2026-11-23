#include <windows.h>
#include <cstdio>

static LONG CALLBACK on_exception(EXCEPTION_POINTERS *info)
{
   const auto *record = info->ExceptionRecord;
   std::printf("exception code=0x%08lx address=%p\n",
      static_cast<unsigned long>(record->ExceptionCode), record->ExceptionAddress);
   return EXCEPTION_CONTINUE_SEARCH;
}

int main(int argc, char **argv)
{
   if (argc < 2) return 2;
   setvbuf(stdout, nullptr, _IONBF, 0);
   AddVectoredExceptionHandler(1, on_exception);
   wchar_t path[MAX_PATH]{};
   MultiByteToWideChar(CP_UTF8, 0, argv[1], -1, path, MAX_PATH);
   HMODULE dll = LoadLibraryW(path);
   if (!dll) { std::printf("load failed %lu\n", GetLastError()); return 1; }
   auto value = reinterpret_cast<int (*)()>(GetProcAddress(dll, "PackFixtureValue"));
   std::printf("value=%d\n", value ? value() : -1);
   return value && value() == 42 ? 0 : 3;
}
