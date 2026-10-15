#pragma once

#include <cstddef>
#include <string>
#include <vector>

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
   performance,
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
   // The roundness preference every corner the shell draws follows.
   float rounding = 1.0f;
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

// Logo mark, name and a line below it. Returns true when clicked.
bool shell_brand(bool compact);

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

// The Customization / Look card: the accent swatches, the tone choice, the
// window's opacity, corner roundness and size, and how ranged values draw.
ShellLookChange shell_look_card(Prefs *prefs);

// A shortcut row in the Keybinds card: the action on the left and, at the
// right, a field showing its chord. Returns true when the field is clicked.
// While `capturing`, the field is outlined in the accent and asks for a key.
// `note` is drawn under the row in the warning color when not empty.
bool shell_key_row(const char *id, const char *label, const std::string &chord, bool capturing, bool unset,
                   const std::string &note);

// A choice row in the Keybinds card: the label on the left and, at the
// right, a segmented control as wide as a shortcut field. Returns true when
// `value` changed. `hint` is drawn under the row, small and dim.
bool shell_choice_row(const char *id, const char *label, const char *const *options, int count, int *value, const char *hint);

// The PrismShade button drawn over the game: the logo, the name and the line
// below it on a small plate, as the sidebar's top shows them. The size is
// what `shell_launcher` draws at the current font.
ImVec2 shell_launcher_size();
void shell_launcher(ImDrawList *draw, ImVec2 origin, bool hovered, bool pressed);

// A dropdown row: the label on the left and a combo as wide as a shortcut
// field at the right. Returns true when `value` changed.
bool shell_combo_row(const char *id, const char *label, const char *const *items, int count, int *value);

// A frame-rate tile: its title, the value large with its unit, a line of
// detail, and the recent history as a small graph scaled to `scale`.
void shell_stat_tile(const char *id, const char *title, const std::string &value, const char *unit, const std::string &detail,
                     const std::vector<float> &history, float scale, float width);

// A load row: the label with a dim note after it, the value at the right, a
// bar filled to `fraction` (none when negative) and a line of detail.
void shell_meter_row(const char *label, const std::string &note, const std::string &value, float fraction,
                     const std::string &detail);

// The average frame rates over the game: two rows on a small plate, as wide
// as `shell_fps_badge_size` says at the current font.
ImVec2 shell_fps_badge_size();
void shell_fps_badge(ImDrawList *draw, ImVec2 origin, const std::string &game, const std::string &overlay);

// What a folder row reported this frame.
struct ShellPathRow {
   bool open = false;
   bool copy = false;
   bool submitted = false;
   bool editing = false;
};

// A folder row: a button that opens the folder, a box with its path, and a
// button that copies the path. A read-only box can still be selected and
// copied from; an editable one reports `submitted` on Enter.
ShellPathRow shell_path_row(const char *id, const char *button_label, float button_width, char *path, std::size_t path_size,
                            bool read_only, const char *box_tooltip);

}
