#pragma once

#include <cstdint>

namespace prismshade::windows {

// Holds a debug object on a live process for a bounded time, pumping the debug
// events so the target keeps running, and releases it at the end.
//
// Why: a run of the same delivery (manual map, table swap armed) ends the client
// with 0xC0000005 inside a second, writes no dump, and logs a session end rather
// than a crash - which is the client's own guard terminating the session.  The one
// time the same delivery survived 45 s was when a debugger was being attached at the
// moment of delivery; nothing in our bytes changed.  This makes that condition
// repeatable without a debugger: a debug object on the process, held open, with
// kill-on-exit off so releasing it cannot end the target.
bool debug_hold(std::uint32_t pid, unsigned long milliseconds);

} // namespace prismshade::windows
