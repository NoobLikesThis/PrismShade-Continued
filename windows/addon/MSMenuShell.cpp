#include "MSMenuShell.h"

#include <algorithm>
#include <cfloat>
#include <cmath>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <string>

#include "MSMenuIcons.h"
#include "MSMenuTheme.h"

namespace prismshade::menu {

namespace {

// The familiar sidebar and labeled rows, with Material sizing and switches.
constexpr float kWideFromFonts = 34.0f;
constexpr float kPaneFonts = 12.5f;
constexpr float kTitleBarFonts = 2.15f;
constexpr float kNavItemFonts = 3.0f;
constexpr float kRowFonts = 2.67f;
constexpr float kCompactRowFonts = 2.15f;
constexpr float kPivotFonts = 2.9f;
constexpr float kToggleWidthFonts = 3.25f;
constexpr float kToggleHeightFonts = 2.0f;
constexpr float kCheckFonts = 1.33f;
constexpr float kTitleScale = 1.75f;
constexpr float kSubtitleScale = 1.33f;
constexpr float kCaptionScale = 0.8f;
constexpr float kAccentBarFonts = 0.2f;
constexpr float kToggleAnimationRate = 18.0f;
constexpr float kSliderShare = 0.5f;
constexpr float kBoxShare = 0.42f;
constexpr float kBoxMinimumFonts = 7.0f;
// The row shows its file name beside the effect name from this width.
constexpr float kRowSourceFromFonts = 20.0f;
constexpr int kShadowSteps = 6;

const ShellSurface *g_active_surface = nullptr;
ImTextureID g_grain_texture = 0;

ImVec4 black(float alpha)
{
   return ImVec4(0.0f, 0.0f, 0.0f, alpha);
}

ImVec4 with_alpha(const ImVec4 &color, float alpha)
{
   return ImVec4(color.x, color.y, color.z, alpha);
}

ImVec4 mixed(const ImVec4 &from, const ImVec4 &to, float amount)
{
   return ImVec4(from.x + (to.x - from.x) * amount, from.y + (to.y - from.y) * amount,
                 from.z + (to.z - from.z) * amount, from.w + (to.w - from.w) * amount);
}

ImVec4 darker(const ImVec4 &color, float amount)
{
   float keep = 1.0f - amount;

   return ImVec4(color.x * keep, color.y * keep, color.z * keep, color.w);
}

bool compact_rows()
{
   return g_active_surface != nullptr && g_active_surface->compact;
}

// Text at `scale` times the font, at `position`.
void sized_text(ImDrawList *draw, ImVec2 position, float scale, ImU32 color, const char *text)
{
   float font = ImGui::GetFontSize();

   draw->AddText(ImGui::GetFont(), font * scale, position, color, text);
}

float sized_width(const char *text, float scale)
{
   return ImGui::CalcTextSize(text).x * scale;
}

ImVec4 light_color(EngineLight light)
{
   const Palette &colors = palette();

   if (light == EngineLight::on) {
      return colors.success;
   }

   if (light == EngineLight::loading) {
      return colors.warning;
   }

   return colors.text_disabled;
}

// The knob position of a toggle, eased toward its value, kept in the item's
// state storage.
float toggle_progress(bool value)
{
   ImGuiStorage *storage = ImGui::GetStateStorage();
   ImGuiID item = ImGui::GetItemID();
   float target = value ? 1.0f : 0.0f;
   if (g_active_surface != nullptr && !g_active_surface->animations_enabled) {
      storage->SetFloat(item, target);
      return target;
   }
   float shown = storage->GetFloat(item, target);

   shown += (target - shown) * std::min(1.0f, ImGui::GetIO().DeltaTime * kToggleAnimationRate);
   shown = std::fabs(target - shown) < 0.01f ? target : shown;
   storage->SetFloat(item, shown);

   return shown;
}

// Material's 52 by 32 dp switch: tonal track, outlined when off.
void draw_toggle(ImDrawList *draw, ImVec2 origin, float shown, bool hovered, float dim)
{
   const float dp = ImGui::GetFontSize() / 16.0f;
   const ShellSurface surface = shell_current_surface();
   const float width = 52.0f * dp, height = 32.0f * dp;
   const ImVec2 end(origin.x + width, origin.y + height);
   ImVec4 fill = mixed(surface.field, surface.accent, shown);
   draw->AddRectFilled(origin, end, ImGui::GetColorU32(with_alpha(fill, dim)), height * 0.5f);
   draw->AddRect(origin, end, ImGui::GetColorU32(with_alpha(surface.text_secondary, (1.0f - shown) * dim)), height * 0.5f, 0, 2.0f * dp);
   const float radius = (8.0f + 4.0f * shown) * dp;
   const ImVec2 knob(origin.x + (16.0f + 20.0f * shown) * dp, origin.y + height * 0.5f);
   if (hovered) draw->AddCircleFilled(knob, 20.0f * dp, ImGui::GetColorU32(with_alpha(surface.accent, 0.08f)));
   const ImVec4 on = surface.on_accent;
   draw->AddCircleFilled(knob, radius, ImGui::GetColorU32(with_alpha(mixed(surface.text_secondary, on, shown), dim)));
}

float transition(bool active, ImGuiID channel)
{
   ImGuiStorage *storage = ImGui::GetStateStorage();
   ImGuiID id = ImGui::GetItemID() ^ channel;
   float target = active ? 1.0f : 0.0f;
   float shown = storage->GetFloat(id, target);
   float step = std::min(1.0f, ImGui::GetIO().DeltaTime * 16.0f);
   shown = g_active_surface != nullptr && !g_active_surface->animations_enabled ? target : shown + (target - shown) * step;
   storage->SetFloat(id, shown);
   return shown;
}

struct Swatch {
   const char *name;
   float red;
   float green;
   float blue;
};

// Windows' accent palette.
constexpr Swatch kSwatches[] = {
   {"Blue", 0.0f, 120.0f / 255.0f, 215.0f / 255.0f},
   {"Teal", 0.0f, 153.0f / 255.0f, 188.0f / 255.0f},
   {"Green", 16.0f / 255.0f, 137.0f / 255.0f, 62.0f / 255.0f},
   {"Gold", 1.0f, 185.0f / 255.0f, 0.0f},
   {"Orange", 247.0f / 255.0f, 99.0f / 255.0f, 12.0f / 255.0f},
   {"Red", 231.0f / 255.0f, 72.0f / 255.0f, 86.0f / 255.0f},
   {"Purple", 136.0f / 255.0f, 23.0f / 255.0f, 152.0f / 255.0f},
   {"Mint", 0.0f, 183.0f / 255.0f, 195.0f / 255.0f},
};

bool near_color(const float *color, const Swatch &swatch)
{
   return std::fabs(color[0] - swatch.red) < 0.01f && std::fabs(color[1] - swatch.green) < 0.01f
      && std::fabs(color[2] - swatch.blue) < 0.01f;
}

// The label at the left of a row, vertically centred in `frame`, clipped
// before `right`.
void row_label(ImDrawList *draw, ImVec2 origin, float right, float frame, const char *label)
{
   ImGuiStyle &style = ImGui::GetStyle();

   draw->PushClipRect(origin, ImVec2(right - style.ItemSpacing.x, origin.y + frame), true);
   draw->AddText(ImVec2(origin.x, origin.y + (frame - ImGui::GetFontSize()) * 0.5f), ImGui::GetColorU32(ImGuiCol_Text), label);
   draw->PopClipRect();
}

// A box at the right of a row, as wide as a shortcut box.
float box_width(float row_width)
{
   return std::min(row_width, std::max(row_width * kBoxShare, ImGui::GetFontSize() * kBoxMinimumFonts));
}

}

void shell_set_grain_texture(ImTextureID texture)
{
   g_grain_texture = texture;
}

void shell_grain(ImVec2 origin, ImVec2 size)
{
   ShellSurface surface = shell_current_surface();
   if (g_grain_texture == 0 || surface.grain_strength <= 0.0f) return;
   float radius = ImGui::GetFontSize() * surface.rounding * 0.85f;
   int columns = std::max(1, static_cast<int>(std::ceil(size.x / 64.0f)));
   int rows = std::max(1, static_cast<int>(std::ceil(size.y / 64.0f)));
   float tile_width = size.x / static_cast<float>(columns);
   float tile_height = size.y / static_cast<float>(rows);
   ImU32 tint = ImGui::GetColorU32(ImVec4(1.0f, 1.0f, 1.0f, surface.grain_strength * 0.055f));
   ImDrawList *draw = ImGui::GetWindowDrawList();
   for (int row = 0; row < rows; row++) {
      for (int column = 0; column < columns; column++) {
         ImVec2 start(origin.x + static_cast<float>(column) * tile_width, origin.y + static_cast<float>(row) * tile_height);
         ImVec2 end(start.x + tile_width, start.y + tile_height);
         bool lower_left = column == 0 && row == rows - 1 && radius > 0.0f;
         if (lower_left) {
            draw->AddImageRounded(g_grain_texture, start, end, ImVec2(0.0f, 0.0f), ImVec2(1.0f, 1.0f),
               tint, radius, ImDrawFlags_RoundCornersBottomLeft);
         } else {
            draw->AddImage(g_grain_texture, start, end, ImVec2(0.0f, 0.0f), ImVec2(1.0f, 1.0f), tint);
         }
      }
   }
}

ShellSurface shell_surface(const Prefs &prefs)
{
   const auto &role = material_scheme(prefs);
   const float opacity = prefs.window_opacity;
   ShellSurface surface;
   const bool dark = prefs.tone != Tone::light;
   const ImVec4 blue = ImVec4(0.025f, 0.055f, 0.12f, 1.0f);
   const ImVec4 pane = dark ? mixed(material_color(role.surface), blue, 0.5f) : material_color(role.surface);
   surface.pane = with_alpha(pane, opacity * 0.9f);
   const ImVec4 content = dark ? mixed(material_color(role.surface_container_low), blue, 0.25f) : material_color(role.surface_container_low);
   surface.content = with_alpha(content, opacity * 0.97f);
   surface.text = material_color(role.on_surface);
   surface.text_secondary = material_color(role.on_surface_variant);
   surface.divider = material_color(role.outline_variant);
   surface.hover = with_alpha(material_color(role.on_surface), kMSStateHover);
   surface.pressed = with_alpha(material_color(role.on_surface), kMSStatePressed);
   surface.field = material_color(role.surface_container_highest);
   surface.button = material_color(role.secondary_container);
   surface.accent = material_color(role.primary);
   surface.on_accent = material_color(role.on_primary);
   surface.compact = prefs.compact_rows;
   surface.rounding = prefs.rounding;
   surface.grain_strength = prefs.grain_strength;
   surface.animations_enabled = prefs.animations_enabled;

   return surface;
}

ShellSurface shell_current_surface()
{
   if (g_active_surface != nullptr) {
      return *g_active_surface;
   }

   return shell_surface(Prefs());
}

ShellStyleScope::ShellStyleScope(const Prefs &prefs) : surface_(shell_surface(prefs))
{
   previous_ = g_active_surface;
   g_active_surface = &surface_;

   ImGui::PushStyleColor(ImGuiCol_WindowBg, surface_.content);
   ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4(0.0f, 0.0f, 0.0f, 0.0f));
   pushed_ = 2;
}

ShellStyleScope::~ShellStyleScope()
{
   ImGui::PopStyleColor(pushed_);
   g_active_surface = previous_;
}

bool shell_wide(float window_width)
{
   return window_width >= ImGui::GetFontSize() * kWideFromFonts;
}

float shell_pane_width()
{
   return ImGui::GetFontSize() * kPaneFonts;
}

float shell_title_bar_height()
{
   return ImGui::GetFontSize() * kTitleBarFonts;
}

void shell_window_shadow(ImVec2 origin, ImVec2 size)
{
   ImDrawList *draw = ImGui::GetBackgroundDrawList();
   float font = ImGui::GetFontSize();
   float reach = font * 0.9f;

   for (int step = 1; step <= kShadowSteps; step++) {
      float spread = reach * static_cast<float>(step) / kShadowSteps;
      float alpha = 0.06f * (1.0f - static_cast<float>(step - 1) / kShadowSteps);

      draw->AddRectFilled(ImVec2(origin.x - spread, origin.y - spread * 0.5f + font * 0.3f),
                          ImVec2(origin.x + size.x + spread, origin.y + size.y + spread), ImGui::GetColorU32(black(alpha)),
                          ImGui::GetStyle().WindowRounding + spread);
   }
}

ShellBarAction shell_title_bar(const char *title)
{
   float font = ImGui::GetFontSize();
   float width = ImGui::GetContentRegionAvail().x;
   float height = shell_title_bar_height();
   ImVec2 origin = ImGui::GetCursorScreenPos();
   ImDrawList *draw = ImGui::GetWindowDrawList();
   ShellSurface surface = shell_current_surface();
   ShellBarAction action;

   // The strip first, letting the close button drawn over it win the hover.
   ImGui::SetNextItemAllowOverlap();
   ImGui::InvisibleButton("##move_menu", ImVec2(width, height));
   action.dragging = ImGui::IsItemActive() && ImGui::IsMouseDragging(ImGuiMouseButton_Left, 0.0f);

   float caption = font * kCaptionScale;
   sized_text(draw, ImVec2(origin.x + font * 0.8f, origin.y + (height - caption) * 0.5f), kCaptionScale,
              ImGui::GetColorU32(surface.text), title);

   // The close button: a 46 by 32 caption button that turns red.
   float close_width = font * 3.05f;
   ImVec2 close_origin = ImVec2(origin.x + width - close_width, origin.y);

   ImGui::SetCursorScreenPos(close_origin);
   action.close = ImGui::InvisibleButton("##close_menu", ImVec2(close_width, height), ImGuiButtonFlags_EnableNav);
   bool close_hovered = ImGui::IsItemHovered();
   bool close_held = ImGui::IsItemActive();

   if (close_hovered) {
      ImVec4 red = close_held ? surface.pressed : surface.hover;

      draw->AddRectFilled(close_origin, ImVec2(close_origin.x + close_width, close_origin.y + height), ImGui::GetColorU32(red),
                          ImGui::GetStyle().WindowRounding, ImDrawFlags_RoundCornersTopRight);
   }

   const ImU32 ink = ImGui::GetColorU32(surface.text);
   const ImVec2 centre(close_origin.x + close_width * 0.5f, close_origin.y + height * 0.5f);
   const float reach = font * 0.25f;
   draw->AddLine(ImVec2(centre.x - reach, centre.y - reach), ImVec2(centre.x + reach, centre.y + reach), ink, 1.5f);
   draw->AddLine(ImVec2(centre.x + reach, centre.y - reach), ImVec2(centre.x - reach, centre.y + reach), ink, 1.5f);

   ImGui::SetCursorScreenPos(ImVec2(origin.x, origin.y + height));

   return action;
}

void shell_pane_begin()
{
   float font = ImGui::GetFontSize();
   float width = shell_pane_width();
   ImVec2 origin = ImGui::GetCursorScreenPos();
   float height = ImGui::GetContentRegionAvail().y;
   ShellSurface surface = shell_current_surface();
   ImDrawList *draw = ImGui::GetWindowDrawList();

   // The pane starts below the caption and follows the window's lower corner.
   ImVec2 window = ImGui::GetWindowPos();

   draw->AddRectFilled(ImVec2(window.x, origin.y), ImVec2(origin.x + width, origin.y + height), ImGui::GetColorU32(surface.pane),
      font * surface.rounding * 0.85f, ImDrawFlags_RoundCornersBottomLeft);
   shell_grain(origin, ImVec2(width, height));

   ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(font * 0.45f, font * 0.4f));
   ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(0.0f, 0.0f));
   ImGui::BeginChild("##pane", ImVec2(width, 0.0f), ImGuiChildFlags_AlwaysUseWindowPadding,
                     ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);
   ImGui::PopStyleVar(2);
}

bool shell_nav_item(const char *label, bool selected)
{
   const float font = ImGui::GetFontSize(), dp = font / 16.0f;
   const float width = ImGui::GetContentRegionAvail().x, height = font * kNavItemFonts;
   const ImVec2 origin = ImGui::GetCursorScreenPos();
   ImGui::PushID(label);
   const bool pressed = ImGui::InvisibleButton("##nav", ImVec2(width, height), ImGuiButtonFlags_EnableNav);
   const bool hovered = ImGui::IsItemHovered(), held = ImGui::IsItemActive();
   const float selection = transition(selected, 0x7731u);
   ImGui::PopID();
   const ShellSurface surface = shell_current_surface();
   ImDrawList *draw = ImGui::GetWindowDrawList();
   const ImVec2 pill(origin.x + 4.0f * dp, origin.y + 5.0f * dp);
   const ImVec2 end(origin.x + width - 4.0f * dp, origin.y + height - 5.0f * dp);
   if (selection > 0.001f) draw->AddRectFilled(pill, end, ImGui::GetColorU32(with_alpha(surface.button, selection)), 16.0f * dp);
   if (hovered || held) draw->AddRectFilled(pill, end, ImGui::GetColorU32(held ? surface.pressed : surface.hover), 16.0f * dp);
   if (selection > 0.001f) draw->AddRectFilled(ImVec2(pill.x, pill.y + 9 * dp), ImVec2(pill.x + 3 * dp, end.y - 9 * dp), ImGui::GetColorU32(with_alpha(surface.accent, selection)), 1.5f * dp);
   const ImVec2 centre(pill.x + 22.0f * dp, origin.y + height * 0.5f);
   const ImU32 ink = ImGui::GetColorU32(selected ? surface.text : surface.text_secondary);
   const float line = 1.7f * dp;
   if (std::strcmp(label, "Effects") == 0) {
      for (int i = -1; i <= 1; ++i) {
         const float y = centre.y + static_cast<float>(i) * 6.0f * dp;
         draw->AddLine(ImVec2(centre.x - 10 * dp, y), ImVec2(centre.x + 10 * dp, y), ink, line);
         const float x = centre.x + (i == 0 ? 4 : -4) * dp;
         draw->AddCircleFilled(ImVec2(x, y), 3 * dp, ink);
      }
   } else if (std::strcmp(label, "Performance") == 0) {
      for (int i = 0; i < 3; ++i) {
         const float x = centre.x + static_cast<float>(i - 1) * 7 * dp;
         const float h = static_cast<float>(i == 1 ? 19 : i == 0 ? 10 : 14) * dp;
         draw->AddRectFilled(ImVec2(x - 2 * dp, centre.y + 10 * dp - h), ImVec2(x + 2 * dp, centre.y + 10 * dp), ink, dp);
      }
   } else if (std::strcmp(label, "Settings") == 0) {
      draw->AddCircle(centre, 8 * dp, ink, 24, line);
      draw->AddCircle(centre, 3 * dp, ink, 16, line);
      for (int i = 0; i < 8; ++i) {
         const float angle = static_cast<float>(i) * 0.78539816f;
         const float x = std::cos(angle), y = std::sin(angle);
         draw->AddLine(ImVec2(centre.x + x * 8 * dp, centre.y + y * 8 * dp), ImVec2(centre.x + x * 11 * dp, centre.y + y * 11 * dp), ink, 3 * dp);
      }
   } else {
      draw->AddCircle(centre, 10 * dp, ink, 24, line);
      draw->AddCircleFilled(ImVec2(centre.x, centre.y - 5 * dp), dp, ink);
      draw->AddLine(ImVec2(centre.x, centre.y - dp), ImVec2(centre.x, centre.y + 6 * dp), ink, line);
   }
   draw->PushClipRect(ImVec2(pill.x + 44 * dp, pill.y), end, true);
   draw->AddText(ImVec2(pill.x + 44 * dp, origin.y + (height - font) * 0.5f), ink, label);
   draw->PopClipRect();
   return pressed;
}

void shell_pane_end()
{
   ImGui::EndChild();
}

int shell_pivot(const char *const *labels, int count, int selected)
{
   const float font = ImGui::GetFontSize(), height = font * kPivotFonts;
   const float width = ImGui::GetContentRegionAvail().x / static_cast<float>(std::max(1, count));
   const ImVec2 origin = ImGui::GetCursorScreenPos();
   const ShellSurface surface = shell_current_surface();
   ImDrawList *draw = ImGui::GetWindowDrawList();
   int pressed = -1;
   for (int index = 0; index < count; ++index) {
      const float x = origin.x + width * static_cast<float>(index);
      ImGui::SetCursorScreenPos(ImVec2(x, origin.y));
      ImGui::PushID(index);
      if (ImGui::InvisibleButton("##page", ImVec2(width, height), ImGuiButtonFlags_EnableNav)) pressed = index;
      const bool hovered = ImGui::IsItemHovered();
      ImGui::PopID();
      const bool active = selected == index;
      if (active || hovered) draw->AddRectFilled(ImVec2(x + 2, origin.y + 4), ImVec2(x + width - 2, origin.y + height - 4),
         ImGui::GetColorU32(active ? surface.button : surface.hover), height * 0.5f);
      const float scale = std::min(0.85f, (width - 10) / std::max(1.0f, ImGui::CalcTextSize(labels[index]).x));
      const float text_width = ImGui::CalcTextSize(labels[index]).x * scale;
      sized_text(draw, ImVec2(x + (width - text_width) * 0.5f, origin.y + (height - font * scale) * 0.5f), scale,
         ImGui::GetColorU32(active ? surface.text : surface.text_secondary), labels[index]);
   }
   ImGui::SetCursorScreenPos(ImVec2(origin.x, origin.y + height));
   return pressed;
}

void shell_status(const EngineStatus &status, const std::string &caption)
{
   float font = ImGui::GetFontSize();
   float width = ImGui::GetContentRegionAvail().x;
   bool has_caption = !caption.empty();
   float height = font * (has_caption ? 2.4f : 1.5f);
   ImVec2 origin = ImGui::GetCursorScreenPos();
   ImDrawList *draw = ImGui::GetWindowDrawList();
   ShellSurface surface = shell_current_surface();

   ImGui::InvisibleButton("##status", ImVec2(std::max(width, font), height));

   if (ImGui::IsItemHovered() && !status.tooltip.empty()) {
      ImGui::SetTooltip("%s", status.tooltip.c_str());
   }

   ImVec4 light = light_color(status.light);
   float text_x = origin.x + font * 1.2f;

   draw->AddCircleFilled(ImVec2(origin.x + font * 0.45f, origin.y + font * 0.5f + font * 0.25f), font * 0.22f, ImGui::GetColorU32(light));
   draw->AddText(ImVec2(text_x, origin.y + font * 0.25f), ImGui::GetColorU32(surface.text), status.detail.c_str());

   if (has_caption) {
      sized_text(draw, ImVec2(text_x, origin.y + font * 1.4f), kCaptionScale, ImGui::GetColorU32(surface.text_secondary),
                 caption.c_str());
   }
}

bool shell_link_button(const char *label)
{
   float font = ImGui::GetFontSize();
   ImVec2 size = ImGui::CalcTextSize(label);
   ImVec2 origin = ImGui::GetCursorScreenPos();
   ImDrawList *draw = ImGui::GetWindowDrawList();
   ShellSurface surface = shell_current_surface();

   ImGui::PushID(label);
   bool pressed = ImGui::InvisibleButton("##link", ImVec2(size.x + font * 0.4f, font * 1.6f), ImGuiButtonFlags_EnableNav);
   bool hovered = ImGui::IsItemHovered();
   ImGui::PopID();

   ImVec4 ink = hovered ? darker(surface.accent, 0.25f) : surface.accent;

   draw->AddText(ImVec2(origin.x + font * 0.2f, origin.y + font * 0.3f), ImGui::GetColorU32(ink), label);

   return pressed;
}

void shell_page_title(const char *title)
{
   float font = ImGui::GetFontSize();
   ImVec2 origin = ImGui::GetCursorScreenPos();
   ImDrawList *draw = ImGui::GetWindowDrawList();

   sized_text(draw, origin, kTitleScale, ImGui::GetColorU32(shell_current_surface().text), title);
   ImGui::Dummy(ImVec2(sized_width(title, kTitleScale), font * kTitleScale + font * 0.6f));
}

void shell_section(const char *title)
{
   float font = ImGui::GetFontSize();
   ImVec2 origin = ImGui::GetCursorScreenPos();
   ImDrawList *draw = ImGui::GetWindowDrawList();

   sized_text(draw, origin, kSubtitleScale, ImGui::GetColorU32(shell_current_surface().text), title);
   ImGui::Dummy(ImVec2(sized_width(title, kSubtitleScale), font * kSubtitleScale + font * 0.3f));
}

void shell_divider()
{
   float width = ImGui::GetContentRegionAvail().x;
   ImVec2 origin = ImGui::GetCursorScreenPos();
   ImDrawList *draw = ImGui::GetWindowDrawList();
   float y = origin.y + ImGui::GetStyle().ItemSpacing.y * 0.5f;

   draw->AddLine(ImVec2(origin.x, y), ImVec2(origin.x + width, y), ImGui::GetColorU32(shell_current_surface().divider));
   ImGui::Dummy(ImVec2(width, ImGui::GetStyle().ItemSpacing.y));
}

ImVec2 shell_toggle_size()
{
   float font = ImGui::GetFontSize();

   return ImVec2(font * kToggleWidthFonts, font * kToggleHeightFonts);
}

bool shell_toggle(const char *id, bool *value, bool enabled)
{
   ImVec2 size = shell_toggle_size();
   ImVec2 origin = ImGui::GetCursorScreenPos();
   bool pressed = ImGui::InvisibleButton(id, size, ImGuiButtonFlags_EnableNav) && enabled;

   if (pressed) {
      *value = !*value;
   }

   float shown = toggle_progress(*value);

   draw_toggle(ImGui::GetWindowDrawList(), origin, shown, enabled && ImGui::IsItemHovered(), enabled ? 1.0f : 0.4f);

   return pressed;
}

float shell_list_row_height()
{
   return ImGui::GetFontSize() * (compact_rows() ? kCompactRowFonts : kRowFonts);
}

bool shell_list_row(const char *label, const char *source, bool *enabled, bool listed)
{
   float font = ImGui::GetFontSize();
   float width = ImGui::GetContentRegionAvail().x;
   float height = shell_list_row_height();
   ImVec2 toggle = shell_toggle_size();
   float toggle_zone = toggle.x + font * 1.2f;
   ImVec2 origin = ImGui::GetCursorScreenPos();
   ImDrawList *draw = ImGui::GetWindowDrawList();
   ShellSurface surface = shell_current_surface();
   float dim = listed ? 1.0f : 0.6f;
   bool fully_visible = origin.y >= draw->GetClipRectMin().y && origin.y + height <= draw->GetClipRectMax().y;

   // Keep row layout and expanded settings while suppressing isolated slivers
   // of a header at either scroll boundary.
   ImGui::BeginDisabled(!fully_visible);
   ImGui::PushStyleVar(ImGuiStyleVar_Alpha, fully_visible ? ImGui::GetStyle().Alpha : 0.0f);

   // The toggle first, so it is not the last item.
   ImGui::SetCursorScreenPos(ImVec2(origin.x + width - toggle_zone, origin.y));
   bool flipped = ImGui::InvisibleButton("##on", ImVec2(toggle_zone, height), ImGuiButtonFlags_EnableNav);

   if (flipped) {
      *enabled = !*enabled;
   }

   bool toggle_hovered = ImGui::IsItemHovered();
   float shown = toggle_progress(*enabled);
   ImGui::SetItemTooltip(*enabled ? "Turn off" : "Turn on");

   // The expander: ImGui's own arrow, as a flat button.
   ImGuiID expanded = ImGui::GetID("##expanded");
   bool open = ImGui::GetStateStorage()->GetBool(expanded);
   float arrow = ImGui::GetFrameHeight();

   ImGui::SetCursorScreenPos(ImVec2(origin.x + font * 0.3f, origin.y + (height - arrow) * 0.5f));
   ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.0f, 0.0f, 0.0f, 0.0f));
   ImGui::PushStyleColor(ImGuiCol_ButtonHovered, surface.hover);
   ImGui::PushStyleColor(ImGuiCol_ButtonActive, surface.pressed);
   ImGui::PushStyleColor(ImGuiCol_Border, ImVec4(0.0f, 0.0f, 0.0f, 0.0f));
   ImGui::PushStyleColor(ImGuiCol_Text, with_alpha(surface.text, 0.7f * dim));

   if (ImGui::ArrowButton("##expand", open ? ImGuiDir_Down : ImGuiDir_Right)) {
      open = !open;
      ImGui::GetStateStorage()->SetBool(expanded, open);
   }

   ImGui::PopStyleColor(5);

   // The name, last, with the gap below the row as its spacing.
   float name_x = origin.x + font * 0.3f + arrow;

   ImGui::SetCursorScreenPos(ImVec2(name_x, origin.y));

   if (ImGui::InvisibleButton("##settings", ImVec2(width - toggle_zone - (name_x - origin.x), height), ImGuiButtonFlags_EnableNav)) {
      open = !open;
      ImGui::GetStateStorage()->SetBool(expanded, open);
   }

   bool name_hovered = ImGui::IsItemHovered();
   ImVec2 end = ImVec2(origin.x + width, origin.y + height);

   float hover_amount = transition(name_hovered || toggle_hovered, 0x1953u);
   if (hover_amount > 0.001f) {
      draw->AddRectFilled(origin, end, ImGui::GetColorU32(with_alpha(surface.hover, surface.hover.w * hover_amount)),
         font * surface.rounding * 0.45f);
   }

   float middle = origin.y + height * 0.5f;
   ImU32 ink = ImGui::GetColorU32(with_alpha(surface.text, (*enabled ? 0.9f : 0.6f) * dim));
   float text_left = name_x + font * 0.4f;
   float text_right = origin.x + width - toggle_zone;
   bool shows_source = source != nullptr && source[0] != '\0' && width > font * kRowSourceFromFonts;

   draw->PushClipRect(ImVec2(text_left, origin.y), ImVec2(text_right, end.y), true);
   draw->AddText(ImVec2(text_left, middle - font * 0.5f), ink, label);

   if (shows_source) {
      float label_width = ImGui::CalcTextSize(label).x;
      float small = font * kCaptionScale;
      float source_width = sized_width(source, kCaptionScale);
      float source_x = std::max(text_left + label_width + font * 0.8f, text_right - source_width - font * 0.6f);

      draw->PushClipRect(ImVec2(text_left + label_width + font * 0.5f, origin.y), ImVec2(text_right, end.y), true);
      sized_text(draw, ImVec2(source_x, middle - small * 0.5f), kCaptionScale,
                 ImGui::GetColorU32(with_alpha(surface.text_secondary, 0.55f * dim)), source);
      draw->PopClipRect();
   }

   draw->PopClipRect();
   draw_toggle(draw, ImVec2(origin.x + width - font * 0.6f - toggle.x, middle - toggle.y * 0.5f), shown, toggle_hovered, dim);

   ImGui::PopStyleVar();
   ImGui::EndDisabled();

   return open;
}

void shell_settings_begin()
{
   float font = ImGui::GetFontSize();

   ImGui::Dummy(ImVec2(0.0f, font * 0.2f));
   ImGui::Indent(font * 2.6f);
   ImGui::PushItemWidth(std::max(font * 6.0f, ImGui::GetContentRegionAvail().x * 0.5f));
}

void shell_settings_end()
{
   float font = ImGui::GetFontSize();

   ImGui::PopItemWidth();
   ImGui::Unindent(font * 2.6f);
   ImGui::Dummy(ImVec2(0.0f, font * 0.5f));
}

float shell_toggle_row_height(bool has_hint)
{
   float font = ImGui::GetFontSize();

   if (has_hint) {
      return font * (compact_rows() ? 2.6f : 3.0f);
   }

   return font * (compact_rows() ? 2.15f : 2.67f);
}

bool shell_toggle_row(const char *id, const char *label, const char *hint, bool *value, bool enabled)
{
   float font = ImGui::GetFontSize();
   bool has_hint = hint != nullptr && hint[0] != '\0';
   float width = ImGui::GetContentRegionAvail().x;
   float height = shell_toggle_row_height(has_hint);
   ImVec2 toggle = shell_toggle_size();
   ImVec2 origin = ImGui::GetCursorScreenPos();
   bool pressed = ImGui::InvisibleButton(id, ImVec2(width, height)) && enabled;

   if (pressed) {
      *value = !*value;
   }

   float shown = toggle_progress(*value);
   bool hovered = enabled && ImGui::IsItemHovered();
   ImDrawList *draw = ImGui::GetWindowDrawList();
   ShellSurface surface = shell_current_surface();
   float dim = enabled ? 1.0f : 0.4f;
   float track_x = origin.x + width - toggle.x - font * 0.2f;
   float label_y = has_hint ? origin.y + font * 0.35f : origin.y + (height - font) * 0.5f;

   draw->PushClipRect(origin, ImVec2(track_x - font * 0.4f, origin.y + height), true);
   draw->AddText(ImVec2(origin.x, label_y), ImGui::GetColorU32(with_alpha(surface.text, surface.text.w * dim)), label);

   if (has_hint) {
      sized_text(draw, ImVec2(origin.x, label_y + font * 1.25f), kCaptionScale,
                 ImGui::GetColorU32(with_alpha(surface.text_secondary, surface.text_secondary.w * dim)), hint);
   }

   draw->PopClipRect();
   draw_toggle(draw, ImVec2(track_x, origin.y + (height - toggle.y) * 0.5f), shown, hovered, dim);

   return pressed;
}

bool shell_check(const char *id, const char *label, bool *value)
{
   float font = ImGui::GetFontSize();
   float box = font * kCheckFonts;
   float height = std::max(box, ImGui::GetFrameHeight());
   float text_width = ImGui::CalcTextSize(label).x;
   ImVec2 origin = ImGui::GetCursorScreenPos();
   bool pressed = ImGui::InvisibleButton(id, ImVec2(box + font * 0.6f + text_width, height), ImGuiButtonFlags_EnableNav);

   if (pressed) {
      *value = !*value;
   }

   bool hovered = ImGui::IsItemHovered();
   ImDrawList *draw = ImGui::GetWindowDrawList();
   ShellSurface surface = shell_current_surface();
   ImVec2 box_origin = ImVec2(origin.x, origin.y + (height - box) * 0.5f);
   ImVec2 box_end = ImVec2(box_origin.x + box, box_origin.y + box);
   float border = std::max(1.5f, font * 0.13f);

   if (*value) {
      draw->AddRectFilled(box_origin, box_end, ImGui::GetColorU32(hovered ? darker(surface.accent, 0.15f) : surface.accent));
      ImVec2 glyph = ImGui::CalcTextSize(MS_ICON_OK);
      draw->AddText(ImVec2(box_origin.x + (box - glyph.x) * 0.5f, box_origin.y + (box - glyph.y) * 0.5f),
                    IM_COL32(255, 255, 255, 255), MS_ICON_OK);
   } else {
      draw->AddRect(box_origin, box_end, ImGui::GetColorU32(with_alpha(surface.text, hovered ? 0.95f : 0.8f)), 0.0f, 0, border);
   }

   draw->AddText(ImVec2(box_end.x + font * 0.6f, origin.y + (height - font) * 0.5f), ImGui::GetColorU32(surface.text), label);

   return pressed;
}

bool shell_slider_row(const char *id, const char *label, float *value, float minimum, float maximum, const char *format,
                      const char *tooltip)
{
   float width = ImGui::GetContentRegionAvail().x;
   float frame = ImGui::GetFrameHeight();
   float slider_width = std::max(width * kSliderShare, ImGui::GetFontSize() * 6.0f);
   float readout_width = ImGui::GetFontSize() * 3.5f;
   float track_width = std::max(ImGui::GetFontSize() * 2.0f, slider_width - readout_width - ImGui::GetStyle().ItemInnerSpacing.x);
   ImVec2 origin = ImGui::GetCursorScreenPos();
   ImDrawList *draw = ImGui::GetWindowDrawList();

   row_label(draw, origin, origin.x + width - slider_width, frame, label);
   ImGui::SetCursorScreenPos(ImVec2(origin.x + width - slider_width, origin.y));
   ImGui::SetNextItemWidth(track_width);

   // Fluent's slider is a thin track; the box is drawn without its border.
   ImGui::PushStyleColor(ImGuiCol_FrameBg, ImVec4(0.0f, 0.0f, 0.0f, 0.0f));
   ImGui::PushStyleColor(ImGuiCol_FrameBgHovered, ImVec4(0.0f, 0.0f, 0.0f, 0.0f));
   ImGui::PushStyleColor(ImGuiCol_FrameBgActive, ImVec4(0.0f, 0.0f, 0.0f, 0.0f));
   ImGui::PushStyleColor(ImGuiCol_Border, ImVec4(0.0f, 0.0f, 0.0f, 0.0f));
   ImGui::PushStyleColor(ImGuiCol_SliderGrab, ImVec4(0.0f, 0.0f, 0.0f, 0.0f));
   ImGui::PushStyleColor(ImGuiCol_SliderGrabActive, ImVec4(0.0f, 0.0f, 0.0f, 0.0f));

   float track = std::max(2.0f, ImGui::GetFontSize() * 0.15f);
   float middle = origin.y + frame * 0.5f;
   ShellSurface surface = shell_current_surface();

   ImGui::PushID(id);
   bool changed = ImGui::SliderFloat("##value", value, minimum, maximum, "", ImGuiSliderFlags_AlwaysClamp);
   ImGui::PopID();
   ImGui::PopStyleColor(6);

   bool editing_text = ImGui::IsItemActive() && ImGui::GetIO().KeyCtrl;
   if (!editing_text) {
      float left = origin.x + width - slider_width + 6.0f;
      float right = left + track_width - 12.0f;
      float progress = std::clamp((*value - minimum) / (maximum - minimum), 0.0f, 1.0f);
      float marker = left + (right - left) * progress;
      draw->AddRectFilled(ImVec2(left, middle - track * 0.5f), ImVec2(right, middle + track * 0.5f),
                          ImGui::GetColorU32(with_alpha(surface.text, 0.20f)), track * 0.5f);
      draw->AddRectFilled(ImVec2(left, middle - track * 0.5f), ImVec2(marker, middle + track * 0.5f),
                          ImGui::GetColorU32(surface.accent), track * 0.5f);
      draw->AddCircleFilled(ImVec2(marker, middle), ImGui::GetFontSize() * 0.24f, ImGui::GetColorU32(surface.accent));
   }

   char readout[64];
   std::snprintf(readout, sizeof(readout), format, *value);
   ImVec2 text_size = ImGui::CalcTextSize(readout);
   draw->AddText(ImVec2(origin.x + width - text_size.x, origin.y + (frame - text_size.y) * 0.5f),
                 ImGui::GetColorU32(surface.text), readout);

   if (tooltip != nullptr && tooltip[0] != '\0') {
      ImGui::SetItemTooltip("%s", tooltip);
   }

   return changed;
}

ShellLookChange shell_look_section(Prefs *prefs)
{
   float font = ImGui::GetFontSize();
   ImGuiStyle &style = ImGui::GetStyle();
   ShellSurface surface = shell_current_surface();
   ShellLookChange change;

   shell_section("Appearance");
   static const char *const kThemes[] = {"Light", "Charcoal", "Midnight", "Black"};
   static constexpr Tone kThemeValues[] = {Tone::light, Tone::charcoal, Tone::midnight, Tone::black};
   int theme = prefs->tone == Tone::light ? 0 : static_cast<int>(prefs->tone) + 1;
   if (shell_combo_row("##theme", "Theme", kThemes, 4, &theme)) {
      prefs->tone = kThemeValues[theme];
      change.apply = true;
      change.save = true;
   }
   ImGui::Spacing();
   ImGui::TextDisabled("Accent color");

   float tile = font * 2.0f;
   float gap = font * 0.4f;
   float swatches_right = ImGui::GetCursorScreenPos().x + ImGui::GetContentRegionAvail().x;
   ImDrawList *draw = ImGui::GetWindowDrawList();

   for (std::size_t index = 0; index < static_cast<std::size_t>(IM_ARRAYSIZE(kSwatches)); index++) {
      const Swatch &swatch = kSwatches[index];
      bool selected = prefs->accent_enabled && near_color(prefs->accent, swatch);
      ImVec4 color = ImVec4(swatch.red, swatch.green, swatch.blue, 1.0f);
      ImVec2 origin = ImGui::GetCursorScreenPos();

      ImGui::PushID(static_cast<int>(index));

      if (ImGui::InvisibleButton("##swatch", ImVec2(tile, tile))) {
         prefs->accent_enabled = true;
         prefs->accent[0] = swatch.red;
         prefs->accent[1] = swatch.green;
         prefs->accent[2] = swatch.blue;
         change.apply = true;
         change.save = true;
      }

      bool hovered = ImGui::IsItemHovered();
      ImGui::SetItemTooltip("%s", swatch.name);
      ImGui::PopID();

      ImVec2 end = ImVec2(origin.x + tile, origin.y + tile);

      draw->AddRectFilled(origin, end, ImGui::GetColorU32(hovered ? darker(color, 0.1f) : color));

      if (selected) {
         float border = std::max(2.0f, font * 0.15f);

         draw->AddRect(origin, end, ImGui::GetColorU32(surface.text), 0.0f, 0, border);
         draw->AddRect(ImVec2(origin.x + border, origin.y + border), ImVec2(end.x - border, end.y - border),
                       IM_COL32(255, 255, 255, 255), 0.0f, 0, border);
      }

      bool next_fits = ImGui::GetItemRectMax().x + gap + tile <= swatches_right;
      if (next_fits) ImGui::SameLine(0.0f, gap);
   }

   // Any other color: ImGui's picker button, a tile like the others.
   float picker_padding = std::max(0.0f, (tile - font) * 0.5f);
   bool custom = prefs->accent_enabled
      && std::none_of(std::begin(kSwatches), std::end(kSwatches), [&](const Swatch &swatch) { return near_color(prefs->accent, swatch); });

   ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(style.FramePadding.x, picker_padding));

   if (ImGui::ColorEdit3("##custom_accent", prefs->accent, ImGuiColorEditFlags_NoInputs | ImGuiColorEditFlags_NoLabel)) {
      prefs->accent_enabled = true;
      change.apply = true;
   }

   ImGui::PopStyleVar();
   change.save |= ImGui::IsItemDeactivatedAfterEdit();
   ImGui::SetItemTooltip("Custom color");

   if (custom) {
      ImVec2 minimum = ImGui::GetItemRectMin();
      ImVec2 maximum = ImGui::GetItemRectMax();
      float border = std::max(2.0f, font * 0.15f);

      draw->AddRect(minimum, maximum, ImGui::GetColorU32(surface.text), 0.0f, 0, border);
   }

   ImGui::Dummy(ImVec2(0.0f, font * 0.3f));

   // One switch for the look people ask for by name, with the slider still there for
   // anyone who wants a different amount. Transparent is 0.72: enough game showing
   // through to read the scene, enough panel left to read the text.
   bool transparent = prefs->window_opacity < 0.95f;
   if (shell_toggle_row("##transparent", "Transparent menu",
          "Lets the game show through the whole window. The Opacity slider below is the amount.", &transparent)) {
      prefs->window_opacity = transparent ? 0.72f : 1.0f;
      change.apply = true;
      change.save = true;
   }

   bool opacity_changed = shell_slider_row("##opacity", "Opacity", &prefs->window_opacity, kMinOpacity, kMaxOpacity, "%.2f",
                                           "Lets the game show through the window");
   change.apply |= opacity_changed;
   change.save |= ImGui::IsItemDeactivatedAfterEdit();

   if (shell_slider_row("##scale", "Text size", &prefs->scale, kMinScale, kMaxScale, "%.2fx", "Scales the text and controls")) {
      change.apply = true;
   }

   change.save |= ImGui::IsItemDeactivatedAfterEdit();

   change.apply |= shell_slider_row("##rounding", "Roundness", &prefs->rounding, kMinRounding, kMaxRounding,
      "%.2f", "Rounds the window and controls; zero keeps square corners");
   change.apply |= shell_slider_row("##grain", "Acrylic grain", &prefs->grain_strength, 0.0f, 1.0f,
      "%.2f", "Fine texture on the acrylic navigation pane; zero turns it off");
   if (shell_toggle_row("##animations", "Animations", "", &prefs->animations_enabled)) change.save = true;

   if (shell_toggle_row("##compact_rows", "Compact rows", "", &prefs->compact_rows)) {
      change.apply = true;
      change.save = true;
   }

   ImGui::SetItemTooltip("Shorter rows, so more fits without scrolling");

   if (shell_toggle_row("##drag_as_slider", "Sliders for ranged values", "", &prefs->drag_as_slider)) {
      change.save = true;
   }

   ImGui::SetItemTooltip("Ranged number boxes become sliders with step buttons");

   return change;
}

bool shell_key_row(const char *id, const char *label, const std::string &chord, bool capturing, bool unset,
                   const std::string &note)
{
   ImGuiStyle &style = ImGui::GetStyle();
   float font = ImGui::GetFontSize();
   float width = ImGui::GetContentRegionAvail().x;
   float frame = ImGui::GetFrameHeight();
   float field_width = box_width(width);
   ImVec2 origin = ImGui::GetCursorScreenPos();
   ImVec2 field = ImVec2(origin.x + width - field_width, origin.y);
   ImDrawList *draw = ImGui::GetWindowDrawList();
   ShellSurface surface = shell_current_surface();

   row_label(draw, origin, field.x, frame, label);

   ImGui::SetCursorScreenPos(field);
   bool pressed = ImGui::InvisibleButton(id, ImVec2(field_width, frame));
   bool hovered = ImGui::IsItemHovered();
   ImVec2 field_end = ImVec2(field.x + field_width, field.y + frame);

   // Fluent's text box: white, a grey border, the accent while it listens.
   draw->AddRectFilled(field, field_end, ImGui::GetColorU32(surface.field));
   ImVec4 border = capturing ? surface.accent : with_alpha(surface.text, hovered ? 0.6f : 0.35f);
   draw->AddRect(field, field_end, ImGui::GetColorU32(border), 0.0f, 0, capturing ? std::max(2.0f, font * 0.13f) : 1.0f);

   const char *text = capturing ? "Press a key..." : chord.c_str();
   ImU32 text_color = ImGui::GetColorU32(unset && !capturing ? surface.text_secondary : surface.text);
   ImVec2 text_position = ImVec2(field.x + style.FramePadding.x, field.y + (frame - font) * 0.5f);

   draw->PushClipRect(field, field_end, true);
   draw->AddText(text_position, text_color, text);
   draw->PopClipRect();

   if (ImGui::IsItemHovered(ImGuiHoveredFlags_ForTooltip) && ImGui::BeginTooltip()) {
      ImGui::TextUnformatted(capturing ? "Press the new keys. Esc cancels, Backspace clears." : "Click, then press the new keys.");
      ImGui::EndTooltip();
   }

   if (!note.empty()) {
      ImGui::PushStyleColor(ImGuiCol_Text, palette().warning);
      ImGui::PushFont(nullptr, font * kCaptionScale);
      ImGui::PushTextWrapPos();
      ImGui::TextUnformatted(note.c_str());
      ImGui::PopTextWrapPos();
      ImGui::PopFont();
      ImGui::PopStyleColor();
   }

   return pressed;
}

bool shell_choice_row(const char *id, const char *label, const char *const *options, int count, int *value, const char *hint)
{
   float font = ImGui::GetFontSize();
   float width = ImGui::GetContentRegionAvail().x;
   float frame = ImGui::GetFrameHeight();
   ImVec2 origin = ImGui::GetCursorScreenPos();
   ImDrawList *draw = ImGui::GetWindowDrawList();
   ShellSurface surface = shell_current_surface();
   bool changed = false;

   // Radio buttons, right-aligned, measured first so the label clips before
   // them.
   float radio = font * kCheckFonts;
   float needed = 0.0f;

   for (int index = 0; index < count; index++) {
      needed += radio + font * 0.5f + ImGui::CalcTextSize(options[index]).x + font * 1.2f;
   }

   float x = origin.x + width - needed;

   row_label(draw, origin, x, frame, label);
   ImGui::PushID(id);

   for (int index = 0; index < count; index++) {
      float text_width = ImGui::CalcTextSize(options[index]).x;
      float item_width = radio + font * 0.5f + text_width;
      bool selected = *value == index;

      ImGui::SetCursorScreenPos(ImVec2(x, origin.y));
      ImGui::PushID(index);

      if (ImGui::InvisibleButton("##radio", ImVec2(item_width, frame), ImGuiButtonFlags_EnableNav) && !selected) {
         *value = index;
         changed = true;
      }

      bool hovered = ImGui::IsItemHovered();

      if (hint != nullptr && hint[0] != '\0') {
         ImGui::SetItemTooltip("%s", hint);
      }

      ImGui::PopID();

      ImVec2 center = ImVec2(x + radio * 0.5f, origin.y + frame * 0.5f);

      if (*value == index) {
         draw->AddCircle(center, radio * 0.5f, ImGui::GetColorU32(surface.accent), 0, std::max(1.5f, font * 0.13f));
         draw->AddCircleFilled(center, radio * 0.25f, ImGui::GetColorU32(surface.text));
      } else {
         draw->AddCircle(center, radio * 0.5f, ImGui::GetColorU32(with_alpha(surface.text, hovered ? 0.9f : 0.7f)), 0,
                         std::max(1.5f, font * 0.13f));
      }

      draw->AddText(ImVec2(x + radio + font * 0.5f, origin.y + (frame - font) * 0.5f), ImGui::GetColorU32(surface.text), options[index]);
      x += item_width + font * 1.2f;
   }

   ImGui::PopID();
   ImGui::SetCursorScreenPos(ImVec2(origin.x, origin.y + frame));
   ImGui::Dummy(ImVec2(width, 0.0f));

   return changed;
}

bool shell_combo_row(const char *id, const char *label, const char *const *items, int count, int *value)
{
   float width = ImGui::GetContentRegionAvail().x;
   float frame = ImGui::GetFrameHeight();
   float field_width = box_width(width);
   ImVec2 origin = ImGui::GetCursorScreenPos();
   ImDrawList *draw = ImGui::GetWindowDrawList();
   bool changed = false;
   int current = std::clamp(*value, 0, std::max(0, count - 1));

   row_label(draw, origin, origin.x + width - field_width, frame, label);

   ImGui::SetCursorScreenPos(ImVec2(origin.x + width - field_width, origin.y));
   ImGui::SetNextItemWidth(field_width);

   if (ImGui::BeginCombo(id, items[current])) {
      for (int index = 0; index < count; index++) {
         bool selected = index == current;

         if (ImGui::Selectable(items[index], selected)) {
            changed = index != *value;
            *value = index;
         }

         if (selected) {
            ImGui::SetItemDefaultFocus();
         }
      }

      ImGui::EndCombo();
   }

   return changed;
}

ImVec2 shell_launcher_size()
{
   float font = ImGui::GetFontSize();
   float padding = font * 0.7f;
   float title = ImGui::CalcTextSize("PrismShade").x;
   float subtitle = sized_width("In-game overlay", kCaptionScale);
   float mark = font * 1.55f;

   return ImVec2(padding * 2.0f + std::max(title, subtitle) + mark + padding * 0.6f,
      padding * 2.0f + font + font * kCaptionScale + font * 0.15f);
}

void shell_launcher(ImDrawList *draw, ImVec2 origin, bool hovered, bool pressed)
{
   float font = ImGui::GetFontSize();
   float padding = font * 0.7f;
   ImVec2 size = shell_launcher_size();
   ImVec2 end = ImVec2(origin.x + size.x, origin.y + size.y);
   ShellSurface surface = shell_current_surface();
   ImVec4 plate = ImVec4(0.97f, 0.97f, 0.98f, 0.92f);

   if (pressed) {
      plate = ImVec4(0.88f, 0.88f, 0.9f, 0.95f);
   } else if (hovered) {
      plate = ImVec4(1.0f, 1.0f, 1.0f, 0.97f);
   }

   // A soft shadow keeps the plate readable over a bright scene.
   draw->AddRectFilled(ImVec2(origin.x + 1.0f, origin.y + 2.0f), ImVec2(end.x + 1.0f, end.y + 3.0f),
                       ImGui::GetColorU32(black(0.25f)), font * 0.9f);
   draw->AddRectFilled(origin, end, ImGui::GetColorU32(plate), font * 0.9f);
   draw->AddRect(origin, end, ImGui::GetColorU32(hovered ? surface.accent : black(0.2f)), font * 0.9f);
   draw->AddRectFilled(ImVec2(origin.x, origin.y + padding * 0.6f), ImVec2(origin.x + std::max(2.0f, font * kAccentBarFonts), end.y - padding * 0.6f),
                       ImGui::GetColorU32(surface.accent));
   // The mark: a rounded plate with an inset square and a lit dot, drawn rather
   // than loaded so the header carries the shape without shipping an atlas.
   const float mark = font * 1.55f;
   const ImVec2 mark_at(origin.x + padding * 0.75f, origin.y + (size.y - mark) * 0.5f);
   const ImVec2 mark_to(mark_at.x + mark, mark_at.y + mark);
   const ImU32 accent = ImGui::GetColorU32(surface.accent);
   draw->AddRectFilled(mark_at, mark_to, accent, mark * 0.30f);
   const float inset = mark * 0.24f;
   const ImVec2 inner(mark_at.x + inset, mark_at.y + inset);
   const ImVec2 inner_to(mark_to.x - inset, mark_to.y - inset);
   draw->AddRectFilled(inner, inner_to, ImGui::GetColorU32(ImVec4(0.16f, 0.07f, 0.08f, 1.0f)), mark * 0.22f);
   draw->AddCircleFilled(ImVec2(mark_at.x + mark * 0.5f, mark_at.y + mark * 0.5f), mark * 0.11f, accent);
   const float text_x = mark_to.x + padding * 0.45f;
   draw->AddText(ImVec2(text_x, origin.y + padding), ImGui::GetColorU32(surface.text), "PrismShade");
   sized_text(draw, ImVec2(text_x, origin.y + padding + font + font * 0.15f), kCaptionScale,
              ImGui::GetColorU32(surface.text_secondary), "In-game overlay");
}

void shell_stat(const char *id, const char *title, const std::string &value, const char *unit, const std::string &detail,
                const std::vector<float> &history, float scale, float width)
{
   float font = ImGui::GetFontSize();
   float big = font * kTitleScale;
   float caption = font * kCaptionScale;
   float graph_height = font * 1.8f;
   float height = caption + font * 0.2f + big + caption + font * 0.4f + graph_height;
   ImVec2 origin = ImGui::GetCursorScreenPos();
   ImVec2 end = ImVec2(origin.x + width, origin.y + height);
   ImDrawList *draw = ImGui::GetWindowDrawList();
   ShellSurface surface = shell_current_surface();
   ImVec4 accent = surface.accent;

   ImGui::PushID(id);
   ImGui::Dummy(ImVec2(width, height));
   ImGui::PopID();

   float x = origin.x;
   float y = origin.y;

   sized_text(draw, ImVec2(x, y), kCaptionScale, ImGui::GetColorU32(surface.text_secondary), title);
   y += caption + font * 0.2f;

   sized_text(draw, ImVec2(x, y), kTitleScale, ImGui::GetColorU32(surface.text), value.c_str());
   float value_width = sized_width(value.c_str(), kTitleScale);
   draw->AddText(ImVec2(x + value_width + font * 0.3f, y + big - font * 1.1f), ImGui::GetColorU32(surface.text_secondary), unit);
   y += big;

   sized_text(draw, ImVec2(x, y), kCaptionScale, ImGui::GetColorU32(surface.text_secondary), detail.c_str());
   y += caption + font * 0.4f;

   // The graph: a filled band under the line, on a baseline.
   float graph_bottom = y + graph_height;

   draw->AddLine(ImVec2(x, graph_bottom), ImVec2(end.x, graph_bottom), ImGui::GetColorU32(surface.divider));

   std::size_t count = history.size();
   float top_value = std::max(scale, 1.0f);

   if (count >= 2) {
      float step = (end.x - x) / static_cast<float>(RateMeter::kHistoryLength - 1);
      float start = end.x - step * static_cast<float>(count - 1);
      ImU32 fill = ImGui::GetColorU32(with_alpha(accent, 0.15f));
      ImU32 line = ImGui::GetColorU32(accent);
      ImVec2 previous;

      for (std::size_t index = 0; index < count; index++) {
         float share = std::clamp(history[index] / top_value, 0.0f, 1.0f);
         ImVec2 point = ImVec2(start + step * static_cast<float>(index), graph_bottom - share * graph_height);

         if (index > 0) {
            draw->AddQuadFilled(ImVec2(previous.x, graph_bottom), previous, point, ImVec2(point.x, graph_bottom), fill);
            draw->AddLine(previous, point, line, std::max(1.2f, font * 0.09f));
         }

         previous = point;
      }
   } else {
      sized_text(draw, ImVec2(x, y + (graph_height - caption) * 0.5f), kCaptionScale, ImGui::GetColorU32(surface.text_secondary),
                 "Collecting...");
   }
}

void shell_meter_row(const char *label, const std::string &note, const std::string &value, float fraction,
                     const std::string &detail)
{
   ImGuiStyle &style = ImGui::GetStyle();
   float font = ImGui::GetFontSize();
   float width = ImGui::GetContentRegionAvail().x;
   float bar_height = std::max(2.0f, font * 0.25f);
   float detail_size = font * kCaptionScale;
   float height = font + style.ItemInnerSpacing.y + bar_height + style.ItemInnerSpacing.y + detail_size;
   ImVec2 origin = ImGui::GetCursorScreenPos();
   ImDrawList *draw = ImGui::GetWindowDrawList();
   ShellSurface surface = shell_current_surface();

   ImGui::Dummy(ImVec2(width, height));

   float value_width = ImGui::CalcTextSize(value.c_str()).x;
   float label_width = ImGui::CalcTextSize(label).x;
   float value_x = origin.x + width - value_width;

   draw->AddText(origin, ImGui::GetColorU32(surface.text), label);

   if (!note.empty()) {
      draw->PushClipRect(origin, ImVec2(value_x - style.ItemSpacing.x * 2.0f, origin.y + font), true);
      draw->AddText(ImVec2(origin.x + label_width + font * 0.5f, origin.y), ImGui::GetColorU32(surface.text_secondary), note.c_str());
      draw->PopClipRect();
   }

   draw->AddText(ImVec2(value_x, origin.y), ImGui::GetColorU32(surface.text), value.c_str());

   float bar_top = origin.y + font + style.ItemInnerSpacing.y;

   draw->AddRectFilled(ImVec2(origin.x, bar_top), ImVec2(origin.x + width, bar_top + bar_height), ImGui::GetColorU32(black(0.12f)));

   if (fraction >= 0.0f) {
      float filled = std::max(bar_height, width * std::clamp(fraction, 0.0f, 1.0f));
      ImVec4 fill = fraction > 0.9f ? palette().warning : surface.accent;

      draw->AddRectFilled(ImVec2(origin.x, bar_top), ImVec2(origin.x + filled, bar_top + bar_height), ImGui::GetColorU32(fill));
   }

   draw->PushClipRect(origin, ImVec2(origin.x + width, origin.y + height), true);
   sized_text(draw, ImVec2(origin.x, bar_top + bar_height + style.ItemInnerSpacing.y), kCaptionScale,
              ImGui::GetColorU32(surface.text_secondary), detail.c_str());
   draw->PopClipRect();
}

ImVec2 shell_fps_badge_size()
{
   float font = ImGui::GetFontSize();
   float padding = font * 0.5f;
   float labels = std::max(ImGui::CalcTextSize("Roblox").x, ImGui::CalcTextSize("Overlay").x);
   float values = ImGui::CalcTextSize("000 FPS").x;

   return ImVec2(padding * 2.0f + labels + font * 0.9f + values, padding * 2.0f + font * 2.0f + font * 0.15f);
}

void shell_fps_badge(ImDrawList *draw, ImVec2 origin, const std::string &game, const std::string &overlay)
{
   float font = ImGui::GetFontSize();
   float padding = font * 0.5f;
   ImVec2 size = shell_fps_badge_size();
   ImVec2 end = ImVec2(origin.x + size.x, origin.y + size.y);
   ShellSurface surface = shell_current_surface();
   float rounding = font * 0.4f;

   // The badge is the only thing drawn over the game rather than inside the
   // menu, so it inverts the theme: the theme's text colour becomes the card,
   // the theme's content colour becomes the text on it. It used to be a fixed
   // near-white card, which left light text on a light card in every theme whose
   // text is near-white - the whole badge was unreadable.
   const ImVec4 card = ImVec4(surface.text.x, surface.text.y, surface.text.z, 0.92f);
   const ImVec4 on_card = surface.content;
   const ImVec4 label = ImVec4(surface.content.x, surface.content.y, surface.content.z, 0.72f);

   draw->AddRectFilled(origin, end, ImGui::GetColorU32(card), rounding);
   draw->AddRect(origin, end, ImGui::GetColorU32(ImVec4(surface.text.x, surface.text.y, surface.text.z, 0.35f)),
      rounding);

   const char *labels[2] = {"Roblox", "Overlay"};
   const std::string *values[2] = {&game, &overlay};

   for (int row = 0; row < 2; row++) {
      float y = origin.y + padding + static_cast<float>(row) * (font + font * 0.15f);
      std::string text = *values[row] + " FPS";
      float text_width = ImGui::CalcTextSize(text.c_str()).x;

      draw->AddText(ImVec2(origin.x + padding, y), ImGui::GetColorU32(label), labels[row]);
      draw->AddText(ImVec2(end.x - padding - text_width, y), ImGui::GetColorU32(on_card), text.c_str());
   }
}

ShellPathRow shell_path_row(const char *id, const char *button_label, float button_width, char *path, std::size_t path_size,
                            bool read_only, const char *box_tooltip)
{
   ImGuiStyle &style = ImGui::GetStyle();
   float frame = ImGui::GetFrameHeight();
   ShellPathRow row;

   ImGui::PushID(id);

   // Stacked rows read as a list, so the folder glyphs line up on the left.
   ImGui::PushStyleVar(ImGuiStyleVar_ButtonTextAlign, ImVec2(0.0f, 0.5f));
   row.open = material_button(button_label, ImVec2(button_width, 0.0f));
   ImGui::PopStyleVar();
   ImGui::SetItemTooltip("Open this folder in Explorer.");
   ImGui::SameLine(0.0f, style.ItemInnerSpacing.x);

   ImGuiInputTextFlags flags = ImGuiInputTextFlags_AutoSelectAll;
   flags |= read_only ? ImGuiInputTextFlags_ReadOnly : ImGuiInputTextFlags_EnterReturnsTrue;

   ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x - frame - style.ItemInnerSpacing.x);
   row.submitted = ImGui::InputText("##path", path, path_size, flags) && !read_only;
   row.editing = ImGui::IsItemActive();
   ImGui::SetItemTooltip("%s", box_tooltip);
   ImGui::SameLine(0.0f, style.ItemInnerSpacing.x);

   row.copy = material_button(MS_ICON_COPY "##copy", ImVec2(frame, frame));
   ImGui::SetItemTooltip("Copy the path.");

   ImGui::PopID();

   return row;
}

}
