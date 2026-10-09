#include "MSWindowsPipe.h"

#include <algorithm>

namespace prismshade::windows {

static bool finish(HANDLE pipe, OVERLAPPED &operation, HANDLE stop, DWORD timeout, DWORD &completed)
{
   const HANDLE events[] = {operation.hEvent, stop};
   const DWORD result = WaitForMultipleObjects(stop ? 2U : 1U, events, FALSE, timeout);
   if (result == WAIT_OBJECT_0) return GetOverlappedResult(pipe, &operation, &completed, FALSE) != FALSE;

   CancelIoEx(pipe, &operation);
   // The OVERLAPPED storage and event must survive until cancellation completes.
   GetOverlappedResult(pipe, &operation, &completed, TRUE);
   return false;
}

bool pipe_connect(HANDLE pipe, HANDLE stop, DWORD timeoutMilliseconds)
{
   Handle event(CreateEventW(nullptr, TRUE, FALSE, nullptr));
   if (!event) return false;
   OVERLAPPED operation{};
   operation.hEvent = event.get();
   if (ConnectNamedPipe(pipe, &operation)) return true;
   const DWORD error = GetLastError();
   if (error == ERROR_PIPE_CONNECTED) return true;
   DWORD completed = 0;
   return error == ERROR_IO_PENDING && finish(pipe, operation, stop, timeoutMilliseconds, completed);
}

bool pipe_transfer(HANDLE pipe, void *bytes, DWORD size, bool write, HANDLE stop, DWORD timeoutMilliseconds)
{
   Handle event(CreateEventW(nullptr, TRUE, FALSE, nullptr));
   if (!event) return false;
   auto *cursor = static_cast<unsigned char *>(bytes);
   const ULONGLONG deadline = GetTickCount64() + timeoutMilliseconds;
   DWORD remaining = size;
   while (remaining != 0) {
      if (stop && WaitForSingleObject(stop, 0) == WAIT_OBJECT_0) return false;
      const ULONGLONG now = GetTickCount64();
      if (now >= deadline) return false;
      OVERLAPPED operation{};
      operation.hEvent = event.get();
      ResetEvent(event.get());
      DWORD completed = 0;
      const DWORD chunk = std::min(remaining, 65536UL);
      const BOOL immediate = write ? WriteFile(pipe, cursor, chunk, &completed, &operation)
         : ReadFile(pipe, cursor, chunk, &completed, &operation);
      if (!immediate) {
         const bool pending = GetLastError() == ERROR_IO_PENDING;
         if (!pending || !finish(pipe, operation, stop, static_cast<DWORD>(deadline - now), completed)) return false;
      }
      if (completed == 0 || completed > remaining) return false;
      cursor += completed;
      remaining -= completed;
   }
   return true;
}

}
