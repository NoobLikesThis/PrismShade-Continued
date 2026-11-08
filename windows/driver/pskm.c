// User-mode client for the kernel memory provider.
//
// `pskm --self-test` proves the four primitives round-trip against this process:
// allocate, write a pattern, read it back, re-protect, free.  It needs the
// driver loaded and an elevated console (loading a driver needs admin).

#include <windows.h>
#include <stdio.h>
#include <stdint.h>
#include "psdrv.h"

static HANDLE open_provider(void)
{
   return CreateFileW(PSD_USER_PATH, GENERIC_READ | GENERIC_WRITE, 0, NULL,
      OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
}

static BOOL psd_alloc(HANDLE provider, DWORD pid, uint64_t size, uint32_t protect, uint64_t *base)
{
   PSD_REQUEST request = { pid, protect, 0, size };
   PSD_RESPONSE response = { 0 };
   DWORD returned = 0;
   if (!DeviceIoControl(provider, IOCTL_PSD_ALLOC, &request, sizeof(request),
          &response, sizeof(response), &returned, NULL)) return FALSE;
   if (response.status != 0) { SetLastError((DWORD)response.status); return FALSE; }
   *base = response.address;
   return TRUE;
}

static BOOL psd_write(HANDLE provider, DWORD pid, uint64_t address, const void *data, DWORD size)
{
   BYTE buffer[sizeof(PSD_REQUEST) + 4096];
   if (size > 4096) { SetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
   PSD_REQUEST *request = (PSD_REQUEST *)buffer;
   request->pid = pid;
   request->protect = 0;
   request->address = address;
   request->size = size;
   memcpy(buffer + sizeof(PSD_REQUEST), data, size);
   DWORD returned = 0;
   return DeviceIoControl(provider, IOCTL_PSD_WRITE, buffer, (DWORD)(sizeof(PSD_REQUEST) + size),
             NULL, 0, &returned, NULL) != FALSE;
}

static BOOL psd_read(HANDLE provider, DWORD pid, uint64_t address, void *out, DWORD size)
{
   BYTE buffer[sizeof(PSD_REQUEST) + 4096];
   if (size > 4096) { SetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
   PSD_REQUEST *request = (PSD_REQUEST *)buffer;
   request->pid = pid;
   request->protect = 0;
   request->address = address;
   request->size = size;
   DWORD returned = 0;
   if (!DeviceIoControl(provider, IOCTL_PSD_READ, buffer, (DWORD)(sizeof(PSD_REQUEST) + size),
          buffer, (DWORD)sizeof(buffer), &returned, NULL)) return FALSE;
   if (returned < sizeof(PSD_REQUEST) + size) { SetLastError(ERROR_INVALID_DATA); return FALSE; }
   memcpy(out, buffer + sizeof(PSD_REQUEST), size);
   return TRUE;
}

static BOOL psd_protect_test(HANDLE provider, DWORD pid, uint64_t address, uint64_t size, uint32_t protect)
{
   PSD_REQUEST request = { pid, protect, address, size };
   DWORD returned = 0;
   return DeviceIoControl(provider, IOCTL_PSD_PROTECT, &request, sizeof(request), NULL, 0, &returned, NULL) != FALSE;
}

static BOOL psd_free(HANDLE provider, DWORD pid, uint64_t address)
{
   PSD_REQUEST request = { pid, 0, address, 0 };
   DWORD returned = 0;
   return DeviceIoControl(provider, IOCTL_PSD_FREE, &request, sizeof(request), NULL, 0, &returned, NULL) != FALSE;
}

int wmain(int argc, wchar_t **argv)
{
   if (argc > 1 && _wcsicmp(argv[1], L"--self-test") != 0) {
      fwprintf(stderr, L"usage: pskm [--self-test]\n");
      return 2;
   }
   HANDLE provider = open_provider();
   if (provider == INVALID_HANDLE_VALUE) {
      fwprintf(stderr, L"provider unavailable: \\\\.\\DxCache (error %lu). Load the driver first.\n", GetLastError());
      return 1;
   }

   PSD_REQUEST ping = { GetCurrentProcessId(), 0, 0, 0 };
   DWORD returned = 0;
   if (!DeviceIoControl(provider, IOCTL_PSD_PING, &ping, sizeof(ping), NULL, 0, &returned, NULL)) {
      fwprintf(stderr, L"ping failed (error %lu)\n", GetLastError());
      CloseHandle(provider);
      return 1;
   }
   printf("provider reachable\n");

   uint64_t base = 0;
   if (!psd_alloc(provider, GetCurrentProcessId(), 0x1000, PAGE_READWRITE, &base)) {
      fwprintf(stderr, L"alloc failed (error %lu)\n", GetLastError());
      CloseHandle(provider);
      return 1;
   }
   printf("alloc base=0x%llx size=0x1000\n", (unsigned long long)base);

   const char pattern[] = "prismshade kernel round trip";
   if (!psd_write(provider, GetCurrentProcessId(), base, pattern, (DWORD)sizeof(pattern))) {
      fwprintf(stderr, L"write failed (error %lu)\n", GetLastError());
      CloseHandle(provider);
      return 1;
   }
   char readback[sizeof(pattern)] = { 0 };
   if (!psd_read(provider, GetCurrentProcessId(), base, readback, (DWORD)sizeof(readback))) {
      fwprintf(stderr, L"read failed (error %lu)\n", GetLastError());
      CloseHandle(provider);
      return 1;
   }
   if (memcmp(pattern, readback, sizeof(pattern)) != 0) {
      fwprintf(stderr, L"readback mismatch\n");
      CloseHandle(provider);
      return 1;
   }
   printf("write/read round trip: %s\n", readback);

   if (!psd_protect_test(provider, GetCurrentProcessId(), base, 0x1000, PAGE_READONLY)) {
      fwprintf(stderr, L"protect failed (error %lu)\n", GetLastError());
      CloseHandle(provider);
      return 1;
   }
   printf("protect PAGE_READONLY ok\n");

   if (!psd_free(provider, GetCurrentProcessId(), base)) {
      fwprintf(stderr, L"free failed (error %lu)\n", GetLastError());
      CloseHandle(provider);
      return 1;
   }
   printf("free ok\n");
   CloseHandle(provider);
   printf("kernel provider self-test passed\n");
   return 0;
}
