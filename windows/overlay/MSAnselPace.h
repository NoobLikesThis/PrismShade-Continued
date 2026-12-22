#pragma once

namespace prismshade::windows {

// Ansel's page runs its own loop inside NvCamera64.dll and caps at 60 Hz with
// Sleep. The module also serves the in-game NVIDIA overlay, so its timing is
// only touched while the Ansel page is genuinely on screen - the page is a
// visible window of this process that is not the overlay itself. Sleep is the
// only slot re-pointed; synchronization waits are left alone. Returns true on
// the call that patches or restores the module.
bool pace_ansel(unsigned int refreshHz, void *selfWindow);

// True while NvCamera64 is loaded in this process and the Ansel page (a visible
// window of this process other than the overlay) is on screen.
bool ansel_page_visible(void *selfWindow);

} // namespace prismshade::windows
