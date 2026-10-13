#pragma once

#include <filesystem>
#include <string>
#include <string_view>

// The interface preferences of the PrismShade menu, kept in PrismShade.ini
// beside the add-on. They key on stable names, never positions, so a file
// written by one build reads in the next.
namespace prismshade::menu {

// The surfaces of the simple view's shell: neutral charcoal, a blue-tinted
// dark, or near black.
enum class Tone {
   charcoal = 0,
   midnight = 1,
   black = 2,
};

constexpr int kToneCount = 3;

struct Prefs {
   // The accent every highlight takes while `accent_enabled`; off, the menu
   // keeps ReShade's default blue, which is also the value kept here.
   float accent[3] = {100.0f / 255.0f, 150.0f / 255.0f, 240.0f / 255.0f};
   bool accent_enabled = false;
   Tone tone = Tone::charcoal;
   float window_opacity = 1.0f;
   float scale = 1.0f;
   bool drag_as_slider = true;
   // The simple view is the sidebar window; false opens ReShade's own window
   // on the overlay key instead.
   bool simple_view = true;
   // The simple window's width in pixels; zero takes the default for the
   // screen.
   float width = 0.0f;
};

constexpr float kMinScale = 0.75f;
constexpr float kMaxScale = 2.0f;
constexpr float kMinOpacity = 0.25f;
constexpr float kMaxOpacity = 1.0f;
constexpr float kMaxWidth = 8192.0f;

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

// Field-by-field, so a struct with padding never compares as changed.
bool same_prefs(const Prefs &left, const Prefs &right);

}
