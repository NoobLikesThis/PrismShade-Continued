#pragma once

#include <filesystem>

#include "MSMenuImGui.h"

// The PrismShade menu inside the ReShade that loaded the add-on: the macOS
// simple view as the add-on's own window (sidebar with Home, Settings and
// About; the preset picker, one switch for every effect, the effects the
// preset uses with their settings, and a searchable list to add more), drawn
// through ReShade's ImGui and driving ReShade through its add-on API.
// ReShade's own window is the advanced view.
namespace prismshade::menu {

// Reads the preferences beside the add-on. `addon_directory` is where the
// .addon file lives, which is also where PrismShade.ini is kept.
void initialize(const std::filesystem::path &addon_directory);

// Writes preferences that changed since they were last written.
void shutdown();

// The reshade_overlay event: once per frame, whether or not ReShade's own
// window is open. Draws the simple window while it is open and runs the
// delayed preset and preference saves.
void initialize_runtime(reshade::api::effect_runtime *runtime);
void destroy_runtime(reshade::api::effect_runtime *runtime);

void draw_overlay(reshade::api::effect_runtime *runtime);

// The "Simple view" tab ReShade docks into its own window: the way back from
// the advanced view.
void draw_switch_tab(reshade::api::effect_runtime *runtime);

// The reshade_open_overlay event. While the simple view is the chosen view,
// the overlay key opens and closes the simple window instead of ReShade's;
// returning true keeps ReShade's window as it is. A request from an overlay
// key changed in the Keybinds card since ReShade started is refused too.
bool on_open_overlay(reshade::api::effect_runtime *runtime, bool open, reshade::api::input_source source);

// The reshade_set_effects_state event. Returns true, which keeps the effects
// as they are, for ReShade's old effects key after the Keybinds card changed
// it, and while the card waits for new keys.
bool on_set_effects_state(reshade::api::effect_runtime *runtime, bool enabled);

// Whether the PrismShade page/launcher is on screen right now.
bool ui_open();

}
