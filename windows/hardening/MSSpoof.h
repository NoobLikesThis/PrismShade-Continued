#pragma once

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
void apply(const char *where);

// True when this build carries the spoofing code, so a caller can say so.
bool enabled();

} // namespace prismshade::windows::spoof
