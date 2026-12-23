#pragma once

#include <cstddef>
#include <string>
#include <vector>

#include "MSImGui.h"
#include "MSMenuModel.h"
#include "MSMenuPrefs.h"

// Material 3 rail, tonal surfaces and rounded controls, matching the shared
// PrismShade overlay. All rendering uses the public PrismShade ImGui table.
namespace prismshade::menu {

// The colors of the shell, worked out from the preferences.
struct ShellSurface {
   // The pane's acrylic and the content's top wash, both at the window opacity.
   ImVec4 pane;
   ImVec4 content;
   // The bottom of the window's tonal wash and the alpha of one flare ring.
   ImVec4 wash_bottom;
   ImVec4 glow;
   // Tonal steps above the window: cards, raised cards and hairlines.
   ImVec4 card;
   ImVec4 card_high;
   ImVec4 outline;
   ImVec4 text;
   ImVec4 text_secondary;
   ImVec4 divider;
   ImVec4 hover;
   ImVec4 pressed;
   ImVec4 field;
   ImVec4 button;
   ImVec4 on_button;
   ImVec4 accent;
   ImVec4 on_accent;
   ImVec4 accent_fill;
   ImVec4 on_accent_fill;
   ImVec4 tertiary;
   ImVec4 recess;
   ImVec4 primary_container;
   ImVec4 on_primary_container;
   ImVec4 error;
   bool compact = false;
   bool dark = true;
   float rounding = 1.0f;
   float grain_strength = 0.45f;
   bool animations_enabled = true;
};

void shell_set_grain_texture(ImTextureID texture);
void shell_grain(ImVec2 origin, ImVec2 size);
void shell_set_bold_font(ImFont *font);
ImFont *shell_bold_font();
void shell_set_display_font(ImFont *font);
ImFont *shell_display_font();

// Records a visible card/bar top edge so the in-game snow pass can rest snow
// on it while the menu is open.
void shell_snow_surface(ImGuiID id, ImVec2 min, ImVec2 max, float rounding);

ShellSurface shell_surface(const Prefs &prefs);

// The surface of the scope alive now; defaults when there is none.
ShellSurface shell_current_surface();

// Smooth anti-aliased vertex-shaded gradients for every Material 3 block fill.
void shell_gradient_rect(ImDrawList *draw, ImVec2 pmin, ImVec2 pmax, const ImVec4 &col_start, const ImVec4 &col_end,
                         float rounding, ImDrawFlags flags = 0, bool diagonal = false);
void shell_gradient_fill(ImDrawList *draw, ImVec2 pmin, ImVec2 pmax, const ImVec4 &base,
                         float rounding, ImDrawFlags flags = 0, bool diagonal = true, float strength = 0.28f);
void shell_gradient_accent(ImDrawList *draw, ImVec2 pmin, ImVec2 pmax, const ImVec4 &accent,
                           float rounding, ImDrawFlags flags = 0, float alpha = 1.0f);
void shell_gradient_circle(ImDrawList *draw, ImVec2 centre, float radius, const ImVec4 &base,
                           int segments = 24, float strength = 0.28f);

// Pushes the shell's colors over PrismShade's style for the span it lives in.
// Create it before the window begins, since the window's own background is
// read there. The window background stays clear: the shell paints its own
// rounded tonal wash in shell_backdrop.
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

// The rounded tonal wash behind the whole window: a vertical step from the
// content colour to the surface colour, with one soft accent flare in the
// upper right corner.
void shell_backdrop(ImVec2 origin, ImVec2 size, float rounding);

// A soft shadow under the window, on the background draw list.
void shell_window_shadow(ImVec2 origin, ImVec2 size);

// The PrismShade mark: the accent tile, the glass tile turned on it, and the
// core. `half` is half the tile's side.
void shell_logo_mark(ImDrawList *draw, ImVec2 centre, float half, const ImVec4 &tile, const ImVec4 &ink);

// The brand block at the top of the pane: the mark, the name and a caption.
void shell_brand();

// Ultra-clean top bar used in both narrow vertical blade (380px) and wide Master-Detail (>=680px).
// In narrow mode shows [Logo] [Effects | Perf | Settings] [i] [x].
// In wide mode shows [Logo] PrismShade [Effects | Perf | Settings | About] ... [● 6 active] [x].
struct ShellBarAction {
   bool close = false;
   bool dragging = false;
   int selected_tab = -1;
};

float shell_header_bar_height();
ShellBarAction shell_header_bar(const char *title, const char *const *labels, int count, int selected,
                                const EngineStatus &status, const std::string &status_tooltip,
                                bool compact_blade);

// Ultra-slim 28px pinned bottom status footer (`Engine on · Scene depth` / `Advanced ›`).
struct ShellFooterAction {
   bool open_editor = false;
   bool open_depth_help = false;
};
float shell_footer_bar_height();
ShellFooterAction shell_footer_bar(const EngineStatus &status, const char *depth_label, bool depth_ready,
                                   const char *depth_tooltip);

// Wide-tracked uppercase editorial micro-eyebrow (10px, 0.14em tracking).
void shell_eyebrow(const char *text, const ImVec4 &dot_color, const char *right_status = nullptr,
                   const ImVec4 *right_dot = nullptr);

// The navigation pane: begin it, add its items, its foot, and end it. An item
// returns true when pressed; the chosen one carries a tonal pill.
void shell_pane_begin();
bool shell_nav_item(const char *label, bool selected);
void shell_pane_end();

// The pivot across the top of a narrow window. Returns the tab pressed this
// frame, or -1.
int shell_pivot(const char *const *labels, int count, int selected);

// The status chip with its light and two lines, and the height it takes.
float shell_status_height(bool has_caption);
void shell_status(const EngineStatus &status, const std::string &caption, float width = 0.0f);

// A row with a softly pulsing accent dot and a line of text, for work in
// progress such as the duplicate scan.
void shell_scan_row(const char *text);

// A text button in the accent, as Material's text button. Returns true when
// pressed.
bool shell_link_button(const char *label);

// The page's title, large with an accent bar beside it.
void shell_page_title(const char *title);

// A heading above a group of rows, with a small accent tick, and a one-pixel
// divider.
void shell_section(const char *title);
void shell_divider();

// A tonal card: a rounded surface step with padding, auto-sized to its content
// when `size.y` is zero. Always call shell_card_end whatever Begin returns.
bool shell_card_begin(const char *id, ImVec2 size = ImVec2(0.0f, 0.0f));
void shell_card_end();
float shell_card_padding_y();

// A slim tonal bar: a card with tighter padding for a single toolbar row.
bool shell_bar_begin(const char *id, ImVec2 size = ImVec2(0.0f, 0.0f));
void shell_bar_end();

// A slim inline banner: a tonal strip with a tone-coloured dot (pulsing when
// asked), one line of text clipped before the optional action button, and the
// full explanation in a tooltip. The action button, when present, is the last
// ImGui item, so callers can attach a tooltip to it right after. Returns
// whether the action was pressed.
struct ShellBanner {
   bool action = false;
};
float shell_banner_height();
ShellBanner shell_banner(const char *id, const char *text, const char *action_label, const ImVec4 &tone, bool pulsing,
                         const char *tooltip);

// Two-pane Material 3 Expressive navigation rail & shell helpers.
void shell_brand_clean();
bool shell_close_button_overlay(ImVec2 top_right_origin);
void shell_status_card(const EngineStatus &status, const char *depth_label, bool depth_ready,
                       const char *depth_tooltip, bool *clicked_depth = nullptr);
void shell_splitter_bar();
bool shell_tonal_pill_button(const char *id, const char *label, bool active, float width = 0.0f,
                             bool danger_tone = false);
float shell_tonal_pill_width(const char *label);

// Legacy switch chip width/height kept for callers if needed.
float shell_switch_chip_width(const char *label);
float shell_switch_chip_height();
bool shell_switch_chip(const char *id, const char *label, bool *value, float width = 0.0f);

// A pill toggle on its own. Returns true when it flips.
ImVec2 shell_toggle_size();
bool shell_toggle(const char *id, bool *value, bool enabled = true);

// One effect as a list row: the expander, its name, its file in the
// secondary color when the row is wide enough, an optional quick-remove button
// on hover, and the toggle at the right. Returns true while its settings are
// open. The name button is left as the last item, so drag and drop and context
// menus attach to the row and not to its toggle. A row that is not `listed`
// draws in the secondary color.
// Borderless hairline-separated effect row rendered directly on the obsidian glass surface.
// In Master-Detail wide mode, `master_detail` makes clicking the row select it for the
// right-hand Inspector instead of expanding inline; `selected` highlights the inspected row.
float shell_list_row_height();
bool shell_list_row(const char *label, const char *source, bool *enabled, bool listed,
                    bool *removed = nullptr, bool force_collapse = false,
                    bool depth_warning = false, float explicit_width = 0.0f,
                    bool master_detail = false, bool selected = false, bool *clicked_select = nullptr);

// Compact segmented filter pills (e.g. Active / Preset / All). Returns the
// chosen index.
float shell_filter_pills_width(const char *const *labels, int count);
int shell_filter_pills(const char *id, const char *const *labels, int count, int selected);

// Indents the settings under an open row; call the end once they are drawn.
void shell_settings_begin();
void shell_settings_end();

// A label with an optional hint line below it and a toggle at the right
// edge. Returns true when it flips. A disabled row draws dimmed and never
// flips.
float shell_toggle_row_height(bool has_hint);
bool shell_toggle_row(const char *id, const char *label, const char *hint, bool *value, bool enabled = true);

// A Material check box with its label. Returns true when it flips.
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

// A round tonal button with a vector chevron, for stepping a value or preset.
bool shell_arrow_button(const char *id, ImGuiDir direction, const ImVec2 &size);

// The PrismShade button drawn over the game: the mark, the name and the line
// below it on a tonal plate. The size is what `shell_launcher` draws at the
// current font.
ImVec2 shell_launcher_size();
void shell_launcher(ImDrawList *draw, ImVec2 origin, bool hovered, bool pressed);

// A frame-rate reading: its title, the value large with its unit, a line of
// detail, and the recent history as a small graph scaled to `scale`, on a
// tonal card.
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
