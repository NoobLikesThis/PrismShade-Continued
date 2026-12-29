#include "MSWindowsPipe.h"

#include <algorithm>
#include <memory>

namespace prismshade::windows {
namespace {

// A pending I/O keeps writing into its OVERLAPPED and signalling its event even
// after CancelIoEx.  The storage is heap-owned so a cancellation the driver
// never completes can be abandoned (leaked) instead of freed under the kernel.
struct Operation {
   OVERLAPPED overlapped{};
   HANDLE event = nullptr;
   ~Operation() { if (event) CloseHandle(event); }
};

// A cancellation that has not completed by now is a wedged driver; the pipe is
// dead either way and waiting forever would hang the caller's shutdown.
constexpr DWORD kCancelWaitMilliseconds = 1000;

enum class Completion { Done, Failed, Abandoned };

Completion finish(HANDLE pipe, Operation &operation, HANDLE stop, DWORD timeout, DWORD &completed)
{
   const HANDLE events[] = {operation.event, stop};
   const DWORD result = WaitForMultipleObjects(stop ? 2U : 1U, events, FALSE, timeout);
   if (result == WAIT_OBJECT_0)
      return GetOverlappedResult(pipe, &operation.overlapped, &completed, FALSE) ? Completion::Done
                                                                                : Completion::Failed;

   CancelIoEx(pipe, &operation.overlapped);
   // GetOverlappedResult(..., TRUE) here waits with no bound: a driver that
   // never completes the cancelled read blocks shutdown forever.  Poll instead,
   // and let the caller leak the operation when it never lands.
   const ULONGLONG deadline = GetTickCount64() + kCancelWaitMilliseconds;
   while (GetTickCount64() < deadline) {
      if (GetOverlappedResult(pipe, &operation.overlapped, &completed, FALSE)) return Completion::Failed;
      if (GetLastError() != ERROR_IO_INCOMPLETE) return Completion::Failed;
      Sleep(1);
   }
   return Completion::Abandoned;
}

} // namespace

bool pipe_connect(HANDLE pipe, HANDLE stop, DWORD timeoutMilliseconds)
{
   // Heap-owned so an abandoned cancellation is leaked instead of freed while
   // the driver still owns its OVERLAPPED; same rule as pipe_transfer below.
   auto operation = std::make_unique<Operation>();
   operation->event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
   if (!operation->event) return false;
   operation->overlapped.hEvent = operation->event;
   if (ConnectNamedPipe(pipe, &operation->overlapped)) return true;
   const DWORD error = GetLastError();
   if (error == ERROR_PIPE_CONNECTED) return true;
   if (error != ERROR_IO_PENDING) return false;
   DWORD completed = 0;
   const Completion completion = finish(pipe, *operation, stop, timeoutMilliseconds, completed);
   if (completion == Completion::Abandoned) operation.release();
   return completion == Completion::Done;
}

bool pipe_transfer(HANDLE pipe, void *bytes, DWORD size, bool write, HANDLE stop, DWORD timeoutMilliseconds)
{
   auto operation = std::make_unique<Operation>();
   operation->event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
   if (!operation->event) return false;
   auto *cursor = static_cast<unsigned char *>(bytes);
   const ULONGLONG deadline = GetTickCount64() + timeoutMilliseconds;
   DWORD remaining = size;
   while (remaining != 0) {
      if (stop && WaitForSingleObject(stop, 0) == WAIT_OBJECT_0) return false;
      const ULONGLONG now = GetTickCount64();
      if (now >= deadline) return false;
      std::memset(&operation->overlapped, 0, sizeof(operation->overlapped));
      operation->overlapped.hEvent = operation->event;
      ResetEvent(operation->event);
      DWORD completed = 0;
      const DWORD chunk = std::min(remaining, 65536UL);
      const BOOL immediate = write ? WriteFile(pipe, cursor, chunk, &completed, &operation->overlapped)
         : ReadFile(pipe, cursor, chunk, &completed, &operation->overlapped);
      if (!immediate) {
         const bool pending = GetLastError() == ERROR_IO_PENDING;
         if (!pending) return false;
         const Completion completion =
            finish(pipe, *operation, stop, static_cast<DWORD>(deadline - now), completed);
         if (completion == Completion::Abandoned) operation.release();
         if (completion != Completion::Done) return false;
      }
      if (completed == 0 || completed > remaining) return false;
      cursor += completed;
      remaining -= completed;
   }
   return true;
}

}
