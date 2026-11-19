#pragma once

#include <windows.h>

#include <cstdint>

namespace prismshade::windows {

// Runs `stub` on a thread the target already owns by posting a completion to its
// own I/O completion port with a fake work item planted at `remotePage` (a writable
// page inside the target, at least 0x130 bytes).  Returns true once the completion
// was posted; the caller watches its control block for evidence that the stub ran.
// `argument` becomes the context the worker passes to `stub`; 0 keeps the old
// behaviour (the fake work item's own address).
bool dispatch_via_thread_pool(HANDLE process, DWORD pid, void *stub,
   std::uint64_t remotePage, std::uint64_t argument = 0);

// Stage the last dispatch attempt reached, for loader logs.
const char *dispatch_stage();

// Raw dump of NtQueryInformationWorkerFactory for every factory handle the target
// owns: prints each accepting info class and the offset that actually holds a
// completion-port handle.  Used to settle the pairing offsets per build.
void probe_worker_factories(DWORD pid);

} // namespace prismshade::windows
