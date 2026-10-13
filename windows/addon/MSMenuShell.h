#pragma once

#include "MSMenuImGui.h"
#include "MSMenuModel.h"
#include "MSMenuPrefs.h"

// The simple view's sidebar shell, as the macOS overlay draws it: the rail,
// status chip, header, cards and switches, drawn with ImGui's draw list and
// plain widgets through ReShade's function table. They read the ImGui style
// and the theme palette, so the accent and font size apply. The layout and
// the pages are composed in MSMenu.cpp.
namespace prismshade::menu {

enum class ShellIcon {
   home,
   settings,
   about,
};

// The rail shrinks to icons when the window is narrower than this.
float shell_compact_below();
float shell_rail_width(float window_width);

// Surface colors behind the shell. The sidebar and cards sit a step darker
// and lighter than the window, which the tone choice colors.
struct ShellSurface {
   ImVec4 window;
   ImVec4 sidebar;
   ImVec4 card;
   ImVec4 frame;
   ImVec4 popup;
   ImVec4 border;
};

ShellSurface shell_surface(const Prefs &prefs);

// The surface of the scope alive now; one worked out from the ImGui style
// when there is none.
ShellSurface shell_current_surface();

// Pushes the shell's window, frame, popup and border colors for the span it
// lives in. Create it before the window begins, since the window's own
// background is read there.
class ShellStyleScope {
public:
   explicit ShellStyleScope(const Prefs &prefs);
   ~ShellStyleScope();

   ShellStyleScope(const ShellStyleScope &) = delete;
   ShellStyleScope &operator=(const ShellStyleScope &) = delete;

private:
   ShellSurface surface_;
   const ShellSurface *previous_ = nullptr;
   int pushed_ = 0;
};

// Logo mark, name and a line below it.
void shell_brand(bool compact);

// A full-width row in the rail. Returns true when pressed. It sets no
// tooltip; the rail adds one when it shows icons only.
bool shell_nav_button(const char *id, const char *label, ShellIcon icon, bool selected, bool compact);

// Status light and text at the foot of the rail.
void shell_status_chip(const EngineStatus &status, bool compact);

// A page's title with the accent bar beside it, and one line of what it
// does below.
void shell_header(const char *title, const char *subtitle);

// A bordered, rounded panel. A height of 0 fits the panel to its content.
// Always call shell_card_end, whatever this returns.
bool shell_card_begin(const char *id, ImVec2 size);
void shell_card_end();

// The height of one switch row, with or without its hint line.
float shell_switch_row_height(bool has_hint);

// A label with a hint line below it and a pill switch at the right edge.
// Returns true when it flips. A disabled row draws dimmed and never flips.
bool shell_switch_row(const char *id, const char *label, const char *hint, bool *value, bool enabled = true);

// What the look card changed: `apply` when the style must be rebuilt, `save`
// when the change is final and belongs in the preferences file.
struct ShellLookChange {
   bool apply = false;
   bool save = false;
};

// The accent swatches, the tone choice and the window opacity.
ShellLookChange shell_look_card(Prefs *prefs);

}
