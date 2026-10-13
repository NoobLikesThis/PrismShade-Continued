#pragma once

#include "MSMenuImGui.h"
#include "MSMenuPrefs.h"

// The colors of the simple view: ReShade's default style with PrismShade's
// accent on every highlight, as the macOS overlay's theme builds it, pushed
// over whatever style ReShade's own pages use for the span of the window.
namespace prismshade::menu {

// Color roles used outside the ImGui style itself: status lights, warnings
// and errors. The style carries everything else.
struct Palette {
   ImVec4 text;
   ImVec4 text_disabled;
   ImVec4 accent;
   ImVec4 success;
   ImVec4 warning;
   ImVec4 danger;
};

// The accent the preferences choose: theirs while enabled, ReShade's blue
// otherwise.
ImVec4 accent_color(const Prefs &prefs);

// Fills `colors` (ImGuiCol_COUNT entries) with ReShade's default style, the
// accent replacing the hue of every highlight while keeping its opacity.
void theme_colors(const Prefs &prefs, ImVec4 *colors);

// The palette of the scope alive now; ReShade's defaults when there is none.
const Palette &palette();

// Pushes the theme's colors and the layout values the window is built from,
// scaled for the chosen size, for the span it lives in.
class ThemeScope {
public:
   explicit ThemeScope(const Prefs &prefs);
   ~ThemeScope();

   ThemeScope(const ThemeScope &) = delete;
   ThemeScope &operator=(const ThemeScope &) = delete;

private:
   Palette palette_;
   const Palette *previous_ = nullptr;
   int pushed_colors_ = 0;
   int pushed_vars_ = 0;
};

}
