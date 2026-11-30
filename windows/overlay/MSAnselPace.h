#pragma once

namespace prismshade::windows {

// Ansel's page runs its own loop inside NvCamera64.dll and caps at 60 Hz with
// Sleep/WaitForSingleObject. The module has no anti-cheat and loads into this
// process, so its kernel32 import slots are re-pointed at clamped wrappers: a
// wait is never longer than one display refresh, which lets the page follow the
// game instead of setting its own pace. Verified by the import table alone; the
// module's own code is untouched.
// Returns true the first time it patches this process's NvCamera64 imports.
bool pace_ansel(unsigned int refreshHz);

} // namespace prismshade::windows
