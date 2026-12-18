#pragma once

#include <cstdio>

// What a spoofed build does to the process it lives in.
//
// None of this makes a binary impossible to reverse - nothing does. It removes the
// cheap routes: an attached debugger, a live inspection of the loader's thread, a
// dump that keeps the PE headers, and the debug directory that names the PDB. The
// cost of looking goes up; the build stays honest about that.
//
// Every entry point is a no-op unless the target is compiled with PRISMSHADE_SPOOF,
// so the ordinary development build behaves exactly as it did.
namespace prismshade::windows::spoof {

// Called first thing in a process that ships spoofed. `where` is only used for the
// crash log line, so a field report says which image refused to run.
//
// `eraseHeaders` is off for the overlay: PrismShade is loaded into that same process
// and reads the host module's headers, and a rewritten header is E_INVALIDARG by
// the time D3D11 comes up. The controller hosts nothing else and keeps it.
void apply(const char *where, bool eraseHeaders);

// True when this build carries the spoofing code, so a caller can say so.
bool enabled();

// Somewhere to record a refusal. The host opens its process log first and hands it
// over, so a build that refuses leaves a line saying which check fired instead of
// dying silently in a windowed process.
void attach_log(std::FILE *log);

// The raw reasons apply() would refuse for, as a bitmask: 1 debugger, 2 patched,
// 4 hooked, 8 sandbox. Used by the self test to say what this machine looks like,
// and by nothing that ships.
unsigned diagnose();

} // namespace prismshade::windows::spoof
