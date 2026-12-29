#pragma once

#include <windows.h>

#include <filesystem>
#include <string>

namespace prismshade::windows {

// Loads `dllPath` into the target as an ordinary, loader-registered module
// instead of mapping it privately.
//
// Sequence (from the rlbxldr reference project): mute ntdll's DLL-notification
// list so no registered callback (the client's load monitor) sees the load;
// neutralise the client's NtCreateSection hook by writing a raw syscall stub
// over the hook's destination; write the path and start LoadLibraryA on one of
// the target's own thread-pool workers; wait for the module to appear; restore
// the list and the hook bytes.
//
// `stage` receives a short tag naming the step that failed, so a caller can log
// it without a debugger.
bool loader_inject(DWORD pid, const std::filesystem::path &dllPath, std::wstring *stage);

} // namespace prismshade::windows
