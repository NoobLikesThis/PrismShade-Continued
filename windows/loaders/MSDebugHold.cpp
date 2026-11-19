// Holds a debug object on the client for the length of a soak.
//
// DebugActiveProcess puts us on the target's debug port.  A debuggee blocks the
// moment an event is pending, so this loop must keep draining and continuing or the
// client freezes at its next debug event - including the CREATE_PROCESS and
// CREATE_THREAD events our own delivery provokes.  Kill-on-exit is turned off first:
// a holder that is killed by a timeout must not take the client with it.

#include "MSDebugHold.h"

#include <windows.h>

#include <cstdio>

namespace prismshade::windows {
namespace {

DWORD pump_debug_events(DWORD milliseconds, bool *exited)
{
   const ULONGLONG started = GetTickCount64();
   DWORD continued = 0;
   while (GetTickCount64() - started < milliseconds) {
      DEBUG_EVENT event{};
      // A short wait keeps the loop responsive: the target cannot make progress
      // while an event sits unanswered.
      if (WaitForDebugEvent(&event, 100) == FALSE) continue;
      DWORD status = DBG_CONTINUE;
      if (event.dwDebugEventCode == EXCEPTION_DEBUG_EVENT) {
         // Never swallow the target's own first-chance exceptions: the guard raises
         // them deliberately and expects to handle them itself.
         status = DBG_EXCEPTION_NOT_HANDLED;
      } else if (event.dwDebugEventCode == EXIT_PROCESS_DEBUG_EVENT) {
         if (exited != nullptr) *exited = true;
         ContinueDebugEvent(event.dwProcessId, event.dwThreadId, DBG_CONTINUE);
         return continued;
      }
      ContinueDebugEvent(event.dwProcessId, event.dwThreadId, status);
      ++continued;
   }
   return continued;
}

} // namespace

bool debug_hold(std::uint32_t pid, unsigned long milliseconds)
{
   if (pid == 0) return false;
   if (DebugActiveProcess(pid) == FALSE) {
      std::fprintf(stderr, "HOLD attach-failed pid=%u error=%lu\n", pid, GetLastError());
      return false;
   }
   // Releasing the debug object must never terminate the client.
   DebugSetProcessKillOnExit(FALSE);
   std::fprintf(stderr, "HOLD attached pid=%u hold=%lums\n", pid, milliseconds);

   bool exited = false;
   const DWORD continued = pump_debug_events(milliseconds, &exited);
   std::fprintf(stderr, "HOLD released pid=%u events=%lu target-exited=%u\n",
      pid, continued, exited ? 1U : 0U);
   if (!exited && DebugActiveProcessStop(pid) == FALSE) {
      std::fprintf(stderr, "HOLD detach-failed error=%lu\n", GetLastError());
      return false;
   }
   return !exited;
}

} // namespace prismshade::windows
