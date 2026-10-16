#pragma once

#include <cstddef>
#include <string>
#include <vector>

#include "MSMenuImGui.h"
#include "MSMenuModel.h"
#include "MSMenuPrefs.h"

// The window's shell in Fluent's 2017 form: a light acrylic navigation pane
// with an accent bar on the chosen page, a white content area with a large
// light title, square corners, thin dividers, and a pivot of text tabs when
// the window is too narrow for the pane. Everything is drawn with ImGui's
// draw list and plain widgets through ReShade's function table; the only
// glyphs are the Fork Awesome ones ReShade's font carries. The pages are
// composed in MSMenu.cpp.
namespace prismshade::menu {

// The colors of the shell, worked out from the preferences.
struct ShellSurface {
   // The pane's acrylic and the content's white, both at the window opacity.
   ImVec4 pane;
   ImVec4 content;
   ImVec4 text;
   ImVec4 text_secondary;
   ImVec4 divider;
   ImVec4 hover;
   ImVec4 pressed;
   ImVec4 field;
   ImVec4 button;
   ImVec4 accent;
   bool compact = false;
   float rounding = 1.0f;
   float grain_strength = 0.45f;
   bool animations_enabled = true;
};

void shell_set_grain_texture(ImTextureID texture);
void shell_grain(ImVec2 origin, ImVec2 size);

ShellSurface shell_surface(const Prefs &prefs);

// The surface of the scope alive now; defaults when there is none.
ShellSurface shell_current_surface();

// Pushes the shell's colors over ReShade's style for the span it lives in.
// Create it before the window begins, since the window's own background is
// read there.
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

// The pane shows from this window width; below it the pages are a pivot of
// text tabs across the top.
bool shell_wide(float window_width);
float shell_pane_width();
float shell_title_bar_height();

// A soft shadow under the window, on the background draw list.
void shell_window_shadow(ImVec2 origin, ImVec2 size);

struct ShellBarAction {
   bool close = false;
   bool dragging = false;
};

// The title bar across the top: the name at the left, the close button at
// the right. Dragging the rest of it moves the window.
ShellBarAction shell_title_bar(const char *title);

// The navigation pane: begin it, add its items, its foot, and end it. An item
// returns true when pressed; the chosen one carries the accent bar.
void shell_pane_begin();
bool shell_nav_item(const char *label, bool selected);
void shell_pane_end();

// The pivot across the top of a narrow window. Returns the tab pressed this
// frame, or -1.
int shell_pivot(const char *const *labels, int count, int selected);

// The status light with its short text, and a caption under it.
void shell_status(const EngineStatus &status, const std::string &caption);

// A text button in the accent, as Fluent's hyperlink buttons. Returns true
// when pressed.
bool shell_link_button(const char *label);

// The page's title, large and light.
void shell_page_title(const char *title);

// A subtitle above a group of rows, and a one-pixel divider.
void shell_section(const char *title);
void shell_divider();

// A pill toggle on its own. Returns true when it flips.
ImVec2 shell_toggle_size();
bool shell_toggle(const char *id, bool *value, bool enabled = true);

// One effect as a list row: the expander, its name, its file in the
// secondary color when the row is wide enough, and the toggle at the right.
// Returns true while its settings are open. The name button is left as the
// last item, so drag and drop and context menus attach to the row and not to
// its toggle. A row that is not `listed` draws in the secondary color.
float shell_list_row_height();
bool shell_list_row(const char *label, const char *source, bool *enabled, bool listed);

// Indents the settings under an open row; call the end once they are drawn.
void shell_settings_begin();
void shell_settings_end();

// A label with an optional hint line below it and a toggle at the right
// edge. Returns true when it flips. A disabled row draws dimmed and never
// flips.
float shell_toggle_row_height(bool has_hint);
bool shell_toggle_row(const char *id, const char *label, const char *hint, bool *value, bool enabled = true);

// A Fluent check box with its label. Returns true when it flips.
bool shell_check(const char *id, const char *label, bool *value);

// A label at the left and a slider at the right. Returns true while the
// value changes.
bool shell_slider_row(const char *id, const char *label, float *value, float minimum, float maximum, const char *format,
                      const char *tooltip);

// What the look section changed: `apply` when the style must be rebuilt,
// `save` when the change is final and belongs in the preferences file.
struct ShellLookChange {
   bool apply = false;
   bool save = false;
};

// The Appearance section: the accent tiles and any color, opacity, size and
// the two behavior toggles.
ShellLookChange shell_look_section(Prefs *prefs);

// A shortcut row: the action on the left and, at the right, a box showing
// its chord. Returns true when the box is clicked. While `capturing`, the
// box is outlined in the accent and asks for a key. `note` is drawn under the
// row in the warning color when not empty.
bool shell_key_row(const char *id, const char *label, const std::string &chord, bool capturing, bool unset,
                   const std::string &note);

// A choice row: the label on the left and radio buttons across the right.
// Returns true when `value` changed. `hint` is the row's tooltip.
bool shell_choice_row(const char *id, const char *label, const char *const *options, int count, int *value, const char *hint);

// A dropdown row: the label on the left and a combo box at the right.
// Returns true when `value` changed.
bool shell_combo_row(const char *id, const char *label, const char *const *items, int count, int *value);

// The PrismShade button drawn over the game: the name and the line below it
// on a small plate. The size is what `shell_launcher` draws at the current
// font.
ImVec2 shell_launcher_size();
void shell_launcher(ImDrawList *draw, ImVec2 origin, bool hovered, bool pressed);

// A frame-rate reading: its title, the value large with its unit, a line of
// detail, and the recent history as a small graph scaled to `scale`.
void shell_stat(const char *id, const char *title, const std::string &value, const char *unit, const std::string &detail,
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
