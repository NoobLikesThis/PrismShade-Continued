#pragma once

#include <filesystem>

#include "MSMenuImGui.h"

// The PrismShade menu inside the PrismShade that loaded the add-on: the macOS
// simple view as the add-on's own window (sidebar with Home, Settings and
// About; the preset picker, one switch for every effect, the effects the
// preset uses with their settings, and a searchable list to add more), drawn
// through PrismShade's ImGui and driving PrismShade through its add-on API.
// PrismShade's own window is the advanced view.
namespace prismshade::menu {

// Reads the preferences beside the add-on. `addon_directory` is where the
// .addon file lives, which is also where PrismShade.ini is kept.
void initialize(const std::filesystem::path &addon_directory);

// Writes preferences that changed since they were last written.
void shutdown();

// The prism_overlay event: once per frame, whether or not PrismShade's own
// window is open. Draws the simple window while it is open and runs the
// delayed preset and preference saves.
void initialize_runtime(prism::api::effect_runtime *runtime);
void destroy_runtime(prism::api::effect_runtime *runtime);

void draw_overlay(prism::api::effect_runtime *runtime);

// The "Simple view" tab PrismShade docks into its own window: the way back from
// the advanced view.
void draw_switch_tab(prism::api::effect_runtime *runtime);

// The advanced_open_overlay event. While the simple view is the chosen view,
// the overlay key opens and closes the simple window instead of PrismShade's;
// returning true keeps PrismShade's window as it is. A request from an overlay
// key changed in the Keybinds card since PrismShade started is refused too.
bool on_open_overlay(prism::api::effect_runtime *runtime, bool open, prism::api::input_source source);

// The prism_set_effects_state event. Returns true, which keeps the effects
// as they are, for PrismShade's old effects key after the Keybinds card changed
// it, and while the card waits for new keys.
bool on_set_effects_state(prism::api::effect_runtime *runtime, bool enabled);

// Whether the PrismShade page/launcher is on screen right now.
bool ui_open();

}
