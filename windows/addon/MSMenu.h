#pragma once

#include <filesystem>

#include "MSMenuImGui.h"

// The Dazed menu inside the Dazed that loaded the add-on: the macOS
// simple view as the add-on's own window (sidebar with Home, Settings and
// About; the preset picker, one switch for every effect, the effects the
// preset uses with their settings, and a searchable list to add more), drawn
// through Dazed's ImGui and driving Dazed through its add-on API.
// Dazed's own window is the advanced view.
namespace dazed::menu {

// Reads the preferences beside the add-on. `addon_directory` is where the
// .addon file lives, which is also where Dazed.ini is kept.
void initialize(const std::filesystem::path &addon_directory);

// Writes preferences that changed since they were last written.
void shutdown();

// The dazed_overlay event: once per frame, whether or not Dazed's own
// window is open. Draws the simple window while it is open and runs the
// delayed preset and preference saves.
void initialize_runtime(dazed::api::effect_runtime *runtime);
void destroy_runtime(dazed::api::effect_runtime *runtime);

void draw_overlay(dazed::api::effect_runtime *runtime);

// The "Simple view" tab Dazed docks into its own window: the way back from
// the advanced view.
void draw_switch_tab(dazed::api::effect_runtime *runtime);

// The advanced_open_overlay event. While the simple view is the chosen view,
// the overlay key opens and closes the simple window instead of Dazed's;
// returning true keeps Dazed's window as it is. A request from an overlay
// key changed in the Keybinds card since Dazed started is refused too.
bool on_open_overlay(dazed::api::effect_runtime *runtime, bool open, dazed::api::input_source source);

// The dazed_set_effects_state event. Returns true, which keeps the effects
// as they are, for Dazed's old effects key after the Keybinds card changed
// it, and while the card waits for new keys.
bool on_set_effects_state(dazed::api::effect_runtime *runtime, bool enabled);

// Whether the Dazed page/launcher is on screen right now.
bool ui_open();

}
