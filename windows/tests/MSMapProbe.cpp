// Throw-away bring-up probe: maps PrismShadeRuntime.dll into a live target with
// the known-good external mapper from C:\Users\Kai\MappingDLL-main so the two
// loader paths can be compared on the same binary and the same target.
//
// usage: ps_map_probe.exe <dll-path> <exe-name|pid>
#include <windows.h>

#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "mmap.h"

static void probe_log(const char* fmt, ...)
{
   va_list ap;
   va_start(ap, fmt);
   std::vfprintf(stdout, fmt, ap);
   va_end(ap);
}

int wmain(int argc, wchar_t** argv)
{
   if (argc < 3) {
      std::fputs("usage: ps_map_probe.exe <dll-path> <exe-name|pid>\n", stderr);
      return 2;
   }

   std::vector<uint8_t> image;
   std::wstring error;
   if (!mmap::ReadFileBytes(argv[1], image, &error)) {
      std::fwprintf(stderr, L"read failed: %s\n", error.c_str());
      return 3;
   }
   std::printf("image bytes=%zu\n", image.size());

   DWORD pid = 0;
   const wchar_t* target = argv[2];
   wchar_t* end = nullptr;
   const unsigned long parsed = std::wcstoul(target, &end, 10);
   if (end && *end == L'\0' && parsed != 0) {
      pid = parsed;
   } else {
      pid = mmap::FindProcessId(target);
   }
   if (!pid) {
      std::fputs("target not found\n", stderr);
      return 4;
   }
   std::printf("target pid=%lu\n", pid);

   HANDLE process = OpenProcess(PROCESS_ALL_ACCESS, FALSE, pid);
   if (!process) {
      std::printf("open failed=%lu\n", GetLastError());
      return 5;
   }

   mmap::Options options;
   options.runTlsCallbacks = true;
   options.callEntryPoint = true;
   options.registerExceptionTable = true;
   options.initSecurityCookie = true;
   options.log = probe_log;

   const mmap::Result result = mmap::MapRemote(process, image.data(), image.size(), options);
   std::printf("result status=%s base=0x%llx size=0x%llx entry=0x%llx\n",
      mmap::StatusName(result.status),
      static_cast<unsigned long long>(result.imageBase),
      static_cast<unsigned long long>(result.sizeOfImage),
      static_cast<unsigned long long>(result.entryPoint));

   DWORD exitCode = 0;
   Sleep(4000);
   const bool alive = GetExitCodeProcess(process, &exitCode) && exitCode == STILL_ACTIVE;
   std::printf("target alive=%d exit=0x%08lx\n", alive ? 1 : 0, static_cast<unsigned long>(exitCode));
   CloseHandle(process);
   return result.ok() ? 0 : 1;
}
