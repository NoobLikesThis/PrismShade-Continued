#pragma once

#include <filesystem>

#include "MSMenuImGui.h"

// The PrismShade window inside ReShade's overlay: the macOS simple view
// (preset picker, one switch for every effect, the effects the preset uses
// with their settings, and a searchable list to add more) drawn through
// ReShade's ImGui and driving the ReShade that loaded the add-on.
namespace prismshade::menu {

// Reads the preferences beside the add-on. `addon_directory` is where the
// .addon file lives, which is also where PrismShade.ini is kept.
void initialize(const std::filesystem::path &addon_directory);

// Writes preferences that changed since they were last written.
void shutdown();

// The overlay callback ReShade invokes inside the window it opened for the
// add-on, once per frame while its overlay is open.
void draw(reshade::api::effect_runtime *runtime);

}
