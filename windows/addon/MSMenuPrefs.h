#pragma once

#include <filesystem>
#include <string>
#include <string_view>

// The interface preferences of the PrismShade menu, kept in PrismShade.ini
// beside the add-on. They key on stable names, never positions, so a file
// written by one build reads in the next.
namespace prismshade::menu {

struct Prefs {
   // The accent ReShade's default style uses, as the macOS overlay ships it.
   float accent[3] = {100.0f / 255.0f, 150.0f / 255.0f, 240.0f / 255.0f};
   float scale = 1.0f;
   bool drag_as_slider = true;
};

constexpr float kMinScale = 0.75f;
constexpr float kMaxScale = 2.0f;

// The file's text for these preferences.
std::string serialize_prefs(const Prefs &prefs);

// Reads preferences from a file's text. Unknown keys are ignored, missing
// keys keep their defaults, and out-of-range values are clamped, so an edited
// or older file never produces an unusable menu.
Prefs parse_prefs(std::string_view text);

// False when the file is missing or unreadable; `prefs` then keeps defaults.
bool load_prefs(const std::filesystem::path &path, Prefs &prefs);

// False when the file could not be written.
bool save_prefs(const std::filesystem::path &path, const Prefs &prefs);

}
