#pragma once

#include "MSImGui.h"
#include "MSMenuPrefs.h"
#include "MSMaterialColor.h"

// Shared Material 3 color roles and controls for the PrismShade window.
namespace prismshade::menu {

const MSMaterialScheme &material_scheme(const Prefs &prefs);
ImVec4 material_color(std::uint32_t argb);
bool material_button(const char *label, const ImVec2 &size = ImVec2(0, 0));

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

// The accent the preferences choose: theirs while enabled, Windows' blue
// otherwise.
ImVec4 accent_color(const Prefs &prefs);

// Fills `colors` (ImGuiCol_COUNT entries) with Fluent's controls for the selected tone, the
// accent on marks, grabs, selections and links.
void theme_colors(const Prefs &prefs, ImVec4 *colors);

// The palette of the scope alive now; Fluent's defaults when there is none.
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
