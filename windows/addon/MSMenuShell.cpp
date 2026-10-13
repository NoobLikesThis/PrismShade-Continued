#include "MSMenuShell.h"

#include <algorithm>
#include <cfloat>
#include <cmath>
#include <cstddef>
#include <string>

#include "MSMenuTheme.h"

namespace prismshade::menu {

namespace {

constexpr float kRailFonts = 9.8f;
constexpr float kCompactRailFonts = 3.6f;
constexpr float kCompactBelowFonts = 30.0f;
constexpr float kNavHeightFonts = 2.3f;
constexpr float kCornerFonts = 0.5f;
constexpr float kPi = 3.14159265f;
constexpr float kMarkTurnRadians = 13.0f * kPi / 180.0f;
constexpr float kSwitchAnimationRate = 16.0f;

constexpr int kCornerSegments = 6;
constexpr int kOutlinePoints = 4 * (kCornerSegments + 1);

const ShellSurface *g_active_surface = nullptr;

ImVec4 tone_window(Tone tone)
{
   if (tone == Tone::midnight) {
      return ImVec4(0.055f, 0.071f, 0.122f, 1.0f);
   }

   if (tone == Tone::black) {
      return ImVec4(0.024f, 0.026f, 0.031f, 1.0f);
   }

   return ImVec4(0.082f, 0.086f, 0.098f, 1.0f);
}

// Negative amounts scale the color toward black, positive ones mix it toward
// white.
ImVec4 shifted(const ImVec4 &color, float amount)
{
   if (amount < 0.0f) {
      float keep = 1.0f + amount;

      return ImVec4(color.x * keep, color.y * keep, color.z * keep, color.w);
   }

   return ImVec4(color.x + (1.0f - color.x) * amount, color.y + (1.0f - color.y) * amount,
                 color.z + (1.0f - color.z) * amount, color.w);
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

bool is_dark(const ImVec4 &color)
{
   return 0.2126f * color.x + 0.7152f * color.y + 0.0722f * color.z < 0.5f;
}

ShellSurface surface_around(const ImVec4 &window)
{
   bool dark = is_dark(window);

   ShellSurface surface;
   surface.window = window;
   surface.sidebar = shifted(window, dark ? -0.30f : -0.06f);
   surface.card = shifted(window, dark ? 0.045f : -0.035f);
   surface.frame = shifted(window, dark ? 0.085f : -0.07f);
   surface.popup = with_alpha(shifted(window, dark ? 0.06f : 0.0f), 0.98f);
   surface.border = dark ? ImVec4(1.0f, 1.0f, 1.0f, 0.075f) : ImVec4(0.0f, 0.0f, 0.0f, 0.11f);

   return surface;
}

float stroke_width(float font)
{
   return std::max(1.4f, font * 0.11f);
}

// A rounded square turned about its center, as a clockwise polygon.
void rounded_square(ImVec2 center, float half, float radius, float turn, ImVec2 *points)
{
   float inner = half - radius;
   float cosine = std::cos(turn);
   float sine = std::sin(turn);

   const ImVec2 corners[4] = {ImVec2(inner, inner), ImVec2(-inner, inner), ImVec2(-inner, -inner),
                              ImVec2(inner, -inner)};
   int index = 0;

   for (int corner = 0; corner < 4; corner++) {
      for (int step = 0; step <= kCornerSegments; step++) {
         float degrees = static_cast<float>(corner) * 90.0f
            + 90.0f * static_cast<float>(step) / static_cast<float>(kCornerSegments);
         float angle = degrees * kPi / 180.0f;
         float x = corners[corner].x + radius * std::cos(angle);
         float y = corners[corner].y + radius * std::sin(angle);

         points[index] = ImVec2(center.x + x * cosine - y * sine, center.y + x * sine + y * cosine);
         index++;
      }
   }
}

// The logo: the blue tile, the glass tile turned on it, and the core.
void draw_mark(ImDrawList *draw, ImVec2 center, float half, const ImVec4 &accent)
{
   ImVec2 points[kOutlinePoints];

   rounded_square(center, half, half * 0.42f, 0.0f, points);
   draw->AddConvexPolyFilled(points, kOutlinePoints, ImGui::GetColorU32(shifted(accent, -0.18f)));

   rounded_square(center, half * 0.58f, half * 0.2f, kMarkTurnRadians, points);
   draw->AddConvexPolyFilled(points, kOutlinePoints, ImGui::GetColorU32(ImVec4(1.0f, 1.0f, 1.0f, 0.16f)));
   draw->AddPolyline(points, kOutlinePoints, ImGui::GetColorU32(ImVec4(1.0f, 1.0f, 1.0f, 0.92f)),
                     ImDrawFlags_Closed, std::max(1.5f, half * 0.1f));

   rounded_square(center, half * 0.17f, half * 0.06f, kMarkTurnRadians, points);
   draw->AddConvexPolyFilled(points, kOutlinePoints, ImGui::GetColorU32(ImVec4(0.86f, 0.91f, 1.0f, 0.95f)));
}

void draw_icon(ImDrawList *draw, ShellIcon icon, ImVec2 center, float half, ImU32 color)
{
   float line = stroke_width(half * 2.0f);

   if (icon == ShellIcon::home) {
      draw->AddTriangle(ImVec2(center.x, center.y - half), ImVec2(center.x - half * 1.1f, center.y - half * 0.05f),
                        ImVec2(center.x + half * 1.1f, center.y - half * 0.05f), color, line);
      draw->AddRect(ImVec2(center.x - half * 0.72f, center.y - half * 0.05f),
                    ImVec2(center.x + half * 0.72f, center.y + half * 0.95f), color, 0.0f, 0, line);
      draw->AddRectFilled(ImVec2(center.x - half * 0.2f, center.y + half * 0.4f),
                          ImVec2(center.x + half * 0.2f, center.y + half * 0.95f), color);
   } else if (icon == ShellIcon::settings) {
      const float knob_at[3] = {-0.35f, 0.4f, -0.1f};

      for (int row = 0; row < 3; row++) {
         float y = center.y + (static_cast<float>(row) - 1.0f) * half * 0.66f;

         draw->AddLine(ImVec2(center.x - half, y), ImVec2(center.x + half, y), color, line);
         draw->AddCircleFilled(ImVec2(center.x + knob_at[row] * half, y), half * 0.26f, color);
      }
   } else {
      draw->AddCircle(center, half, color, 0, line);
      draw->AddCircleFilled(ImVec2(center.x, center.y - half * 0.42f), std::max(1.2f, half * 0.12f), color);
      draw->AddLine(ImVec2(center.x, center.y - half * 0.1f), ImVec2(center.x, center.y + half * 0.52f), color, line);
   }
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

struct Swatch {
   const char *name;
   float red;
   float green;
   float blue;
};

// The first is ReShade's own blue: choosing it clears the accent instead of
// setting one.
constexpr Swatch kSwatches[] = {
   {"Blue", 0.392157f, 0.588235f, 0.941176f}, {"Sky", 0.220f, 0.741f, 0.973f},
   {"Violet", 0.545f, 0.486f, 0.965f},        {"Rose", 0.957f, 0.447f, 0.714f},
   {"Mint", 0.204f, 0.827f, 0.600f},          {"Amber", 0.961f, 0.647f, 0.141f},
};

bool near_color(const float *color, const Swatch &swatch)
{
   return std::fabs(color[0] - swatch.red) < 0.01f && std::fabs(color[1] - swatch.green) < 0.01f
      && std::fabs(color[2] - swatch.blue) < 0.01f;
}

}

float shell_compact_below()
{
   return ImGui::GetFontSize() * kCompactBelowFonts;
}

float shell_rail_width(float window_width)
{
   float font = ImGui::GetFontSize();

   return window_width < shell_compact_below() ? font * kCompactRailFonts : font * kRailFonts;
}

ShellSurface shell_surface(const Prefs &prefs)
{
   return surface_around(with_alpha(tone_window(prefs.tone), prefs.window_opacity));
}

ShellSurface shell_current_surface()
{
   if (g_active_surface != nullptr) {
      return *g_active_surface;
   }

   return surface_around(ImGui::GetStyle().Colors[ImGuiCol_WindowBg]);
}

ShellStyleScope::ShellStyleScope(const Prefs &prefs) : surface_(shell_surface(prefs))
{
   previous_ = g_active_surface;
   g_active_surface = &surface_;

   ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4(0.0f, 0.0f, 0.0f, 0.0f));
   ImGui::PushStyleColor(ImGuiCol_Border, surface_.border);
   ImGui::PushStyleColor(ImGuiCol_WindowBg, surface_.window);
   ImGui::PushStyleColor(ImGuiCol_FrameBg, surface_.frame);
   ImGui::PushStyleColor(ImGuiCol_PopupBg, surface_.popup);
   pushed_ = 5;
}

ShellStyleScope::~ShellStyleScope()
{
   ImGui::PopStyleColor(pushed_);
   g_active_surface = previous_;
}

void shell_brand(bool compact)
{
   float font = ImGui::GetFontSize();
   float width = ImGui::GetContentRegionAvail().x;
   float mark = font * 2.3f;

   ImDrawList *draw = ImGui::GetWindowDrawList();
   ImVec2 origin = ImGui::GetCursorScreenPos();
   ImVec2 center = ImVec2(origin.x + (compact ? width * 0.5f : mark * 0.5f), origin.y + mark * 0.5f);

   draw_mark(draw, center, mark * 0.5f, palette().accent);

   if (!compact) {
      float text_x = origin.x + mark + font * 0.55f;
      float middle = origin.y + mark * 0.5f;

      draw->AddText(ImGui::GetFont(), font, ImVec2(text_x, middle - font * 0.98f), ImGui::GetColorU32(ImGuiCol_Text),
                    "PrismShade");
      draw->AddText(ImGui::GetFont(), font * 0.78f, ImVec2(text_x, middle + font * 0.1f),
                    ImGui::GetColorU32(ImGuiCol_TextDisabled), "In-game overlay");
   }

   ImGui::Dummy(ImVec2(width, mark));
}

bool shell_nav_button(const char *id, const char *label, ShellIcon icon, bool selected, bool compact)
{
   float font = ImGui::GetFontSize();
   float width = ImGui::GetContentRegionAvail().x;
   float height = font * kNavHeightFonts;

   ImVec2 origin = ImGui::GetCursorScreenPos();
   bool pressed = ImGui::InvisibleButton(id, ImVec2(width, height));
   bool hovered = ImGui::IsItemHovered();

   ImDrawList *draw = ImGui::GetWindowDrawList();
   ImVec2 maximum = ImVec2(origin.x + width, origin.y + height);

   if (selected) {
      draw->AddRectFilled(origin, maximum, ImGui::GetColorU32(with_alpha(palette().accent, 0.30f)), font * 0.4f);
   } else if (hovered) {
      draw->AddRectFilled(origin, maximum, ImGui::GetColorU32(ImVec4(1.0f, 1.0f, 1.0f, 0.07f)), font * 0.4f);
   }

   ImVec4 text = ImGui::GetStyleColorVec4(ImGuiCol_Text);
   ImU32 color = ImGui::GetColorU32(selected ? text : with_alpha(text, hovered ? 0.92f : 0.7f));
   ImVec2 center = ImVec2(origin.x + (compact ? width * 0.5f : font * 1.35f), origin.y + height * 0.5f);

   draw_icon(draw, icon, center, font * 0.5f, color);

   if (!compact) {
      draw->AddText(ImVec2(origin.x + font * 2.6f, origin.y + (height - font) * 0.5f), color, label);
   }

   return pressed;
}

void shell_status_chip(const EngineStatus &status, bool compact)
{
   float font = ImGui::GetFontSize();
   float width = ImGui::GetContentRegionAvail().x;
   float height = compact ? font * 2.3f : font * 3.0f;

   ImVec2 origin = ImGui::GetCursorScreenPos();
   ImGui::InvisibleButton("##status", ImVec2(width, height));

   if (ImGui::IsItemHovered()) {
      std::string tip = compact ? status.label + ": " + status.detail : status.tooltip;
      bool tooltip_follows_detail = compact && !status.tooltip.empty();

      if (tooltip_follows_detail) {
         tip += ". " + status.tooltip;
      }

      if (!tip.empty()) {
         ImGui::SetTooltip("%s", tip.c_str());
      }
   }

   ImDrawList *draw = ImGui::GetWindowDrawList();
   ImVec2 maximum = ImVec2(origin.x + width, origin.y + height);

   draw->AddRectFilled(origin, maximum, ImGui::GetColorU32(ImVec4(1.0f, 1.0f, 1.0f, 0.05f)), font * 0.5f);
   draw->AddRect(origin, maximum, ImGui::GetColorU32(ImGuiCol_Border), font * 0.5f);

   ImVec4 light = light_color(status.light);
   ImVec2 dot = ImVec2(origin.x + (compact ? width * 0.5f : font * 1.0f), origin.y + height * 0.5f);

   draw->AddCircleFilled(dot, font * 0.52f, ImGui::GetColorU32(with_alpha(light, 0.22f)));
   draw->AddCircleFilled(dot, font * 0.28f, ImGui::GetColorU32(light));

   if (!compact) {
      float text_x = origin.x + font * 1.9f;

      draw->AddText(ImGui::GetFont(), font, ImVec2(text_x, origin.y + font * 0.5f), ImGui::GetColorU32(ImGuiCol_Text),
                    status.label.c_str());
      draw->AddText(ImGui::GetFont(), font * 0.8f, ImVec2(text_x, origin.y + font * 1.65f),
                    ImGui::GetColorU32(ImGuiCol_TextDisabled), status.detail.c_str());
   }
}

void shell_header(const char *title, const char *subtitle)
{
   float font = ImGui::GetFontSize();
   float title_size = font * 1.5f;
   float text_inset = font * 0.75f;

   ImDrawList *draw = ImGui::GetWindowDrawList();
   ImVec2 origin = ImGui::GetCursorScreenPos();
   float width = ImGui::GetContentRegionAvail().x;

   draw->AddRectFilled(ImVec2(origin.x, origin.y + font * 0.1f), ImVec2(origin.x + font * 0.2f, origin.y + title_size + font * 0.2f),
                       ImGui::GetColorU32(palette().accent), font * 0.1f);
   draw->AddText(ImGui::GetFont(), title_size, ImVec2(origin.x + text_inset, origin.y), ImGui::GetColorU32(ImGuiCol_Text),
                 title);

   ImGui::SetCursorScreenPos(ImVec2(origin.x + text_inset, origin.y + title_size + font * 0.3f));
   ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + width - text_inset);
   ImGui::TextDisabled("%s", subtitle);
   ImGui::PopTextWrapPos();

   ImGui::SetCursorScreenPos(ImVec2(origin.x, ImGui::GetCursorScreenPos().y + font * 0.5f));
}

bool shell_card_begin(const char *id, ImVec2 size)
{
   float font = ImGui::GetFontSize();

   ImGuiChildFlags flags = ImGuiChildFlags_Borders | ImGuiChildFlags_AlwaysUseWindowPadding;

   if (size.y == 0.0f) {
      flags |= ImGuiChildFlags_AutoResizeY;
   }

   ImGui::PushStyleColor(ImGuiCol_ChildBg, shell_current_surface().card);
   ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, font * kCornerFonts);
   ImGui::PushStyleVar(ImGuiStyleVar_ChildBorderSize, 1.0f);
   ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(font * 0.7f, font * 0.55f));

   bool open = ImGui::BeginChild(id, size, flags);

   ImGui::PopStyleVar(3);
   ImGui::PopStyleColor();

   return open;
}

void shell_card_end()
{
   ImGui::EndChild();
}

float shell_switch_row_height(bool has_hint)
{
   return ImGui::GetFontSize() * (has_hint ? 2.9f : 2.2f);
}

bool shell_switch_row(const char *id, const char *label, const char *hint, bool *value, bool enabled)
{
   float font = ImGui::GetFontSize();
   bool has_hint = hint != nullptr && hint[0] != '\0';
   float width = ImGui::GetContentRegionAvail().x;
   float height = shell_switch_row_height(has_hint);

   ImVec2 origin = ImGui::GetCursorScreenPos();
   bool pressed = ImGui::InvisibleButton(id, ImVec2(width, height)) && enabled;

   if (pressed) {
      *value = !*value;
   }

   ImGuiStorage *storage = ImGui::GetStateStorage();
   ImGuiID item = ImGui::GetItemID();
   float target = *value ? 1.0f : 0.0f;
   float shown = storage->GetFloat(item, target);

   shown += (target - shown) * std::min(1.0f, ImGui::GetIO().DeltaTime * kSwitchAnimationRate);
   shown = std::fabs(target - shown) < 0.01f ? target : shown;
   storage->SetFloat(item, shown);

   ImDrawList *draw = ImGui::GetWindowDrawList();
   ShellSurface surface = shell_current_surface();
   float dim = enabled ? 1.0f : 0.5f;

   float track_width = font * 2.5f;
   float track_height = font * 1.35f;
   float track_x = origin.x + width - track_width - font * 0.15f;
   float track_y = origin.y + (height - track_height) * 0.5f;
   float margin = track_height * 0.14f;

   bool highlighted = enabled && ImGui::IsItemHovered();

   if (highlighted) {
      draw->AddRectFilled(origin, ImVec2(origin.x + width, origin.y + height),
                          ImGui::GetColorU32(ImVec4(1.0f, 1.0f, 1.0f, 0.04f)), font * 0.35f);
   }

   float label_y = has_hint ? origin.y + font * 0.42f : origin.y + (height - font) * 0.5f;
   ImVec4 label_color = ImGui::GetStyleColorVec4(ImGuiCol_Text);
   ImVec4 hint_color = ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled);

   draw->AddText(ImVec2(origin.x + font * 0.2f, label_y), ImGui::GetColorU32(with_alpha(label_color, label_color.w * dim)),
                 label);

   if (has_hint) {
      draw->AddText(ImGui::GetFont(), font * 0.8f, ImVec2(origin.x + font * 0.2f, label_y + font * 1.2f),
                    ImGui::GetColorU32(with_alpha(hint_color, hint_color.w * dim)), hint);
   }

   ImVec4 off_color = with_alpha(shifted(surface.frame, is_dark(surface.window) ? 0.12f : -0.12f), 1.0f);
   ImVec4 track_color = mixed(off_color, with_alpha(palette().accent, 1.0f), shown);
   float knob_radius = track_height * 0.5f - margin;
   float knob_travel = track_width - track_height;
   ImVec2 knob = ImVec2(track_x + track_height * 0.5f + knob_travel * shown, track_y + track_height * 0.5f);

   draw->AddRectFilled(ImVec2(track_x, track_y), ImVec2(track_x + track_width, track_y + track_height),
                       ImGui::GetColorU32(with_alpha(track_color, dim)), track_height * 0.5f);
   draw->AddCircleFilled(knob, knob_radius, ImGui::GetColorU32(ImVec4(0.96f, 0.97f, 1.0f, dim)));

   return pressed;
}

ShellLookChange shell_look_card(Prefs *prefs)
{
   float font = ImGui::GetFontSize();
   ImGuiStyle &style = ImGui::GetStyle();
   ShellLookChange change;

   if (!shell_card_begin("##look", ImVec2(-FLT_MIN, 0.0f))) {
      shell_card_end();

      return change;
   }

   ImGui::TextUnformatted("Look");
   ImGui::TextDisabled("Accent");

   float swatch_size = font * 1.7f;

   for (std::size_t index = 0; index < static_cast<std::size_t>(IM_ARRAYSIZE(kSwatches)); index++) {
      const Swatch &swatch = kSwatches[index];
      bool is_default = index == 0;
      bool selected = is_default ? !prefs->accent_enabled : prefs->accent_enabled && near_color(prefs->accent, swatch);
      ImVec4 color = ImVec4(swatch.red, swatch.green, swatch.blue, 1.0f);

      ImGui::PushID(static_cast<int>(index));

      if (ImGui::ColorButton("##swatch", color, ImGuiColorEditFlags_NoTooltip | ImGuiColorEditFlags_NoAlpha,
                             ImVec2(swatch_size, swatch_size))) {
         prefs->accent_enabled = !is_default;

         if (!is_default) {
            prefs->accent[0] = swatch.red;
            prefs->accent[1] = swatch.green;
            prefs->accent[2] = swatch.blue;
         }

         change.apply = true;
         change.save = true;
      }

      if (selected) {
         ImVec2 minimum = ImGui::GetItemRectMin();
         ImVec2 maximum = ImGui::GetItemRectMax();

         ImGui::GetWindowDrawList()->AddRect(ImVec2(minimum.x - 2.0f, minimum.y - 2.0f), ImVec2(maximum.x + 2.0f, maximum.y + 2.0f),
                                             ImGui::GetColorU32(ImGuiCol_Text), 0.0f, 0, 2.0f);
      }

      ImGui::SetItemTooltip("%s", swatch.name);
      ImGui::PopID();
      ImGui::SameLine(0.0f, font * 0.5f);
   }

   // The picker's button is a frame tall; padding makes it as tall as the
   // swatches beside it.
   float picker_padding = std::max(0.0f, (swatch_size - font) * 0.5f);

   ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(style.FramePadding.x, picker_padding));

   if (ImGui::ColorEdit3("##custom_accent", prefs->accent, ImGuiColorEditFlags_NoInputs | ImGuiColorEditFlags_NoLabel)) {
      prefs->accent_enabled = true;
      change.apply = true;
   }

   ImGui::PopStyleVar();

   change.save |= ImGui::IsItemDeactivatedAfterEdit();
   ImGui::SetItemTooltip("Pick any color.");

   ImGui::Spacing();
   ImGui::TextDisabled("Tone");

   int tone = static_cast<int>(prefs->tone);
   bool tone_changed = ImGui::RadioButton("Charcoal", &tone, static_cast<int>(Tone::charcoal));
   ImGui::SameLine(0.0f, font);
   tone_changed |= ImGui::RadioButton("Midnight", &tone, static_cast<int>(Tone::midnight));
   ImGui::SameLine(0.0f, font);
   tone_changed |= ImGui::RadioButton("Black", &tone, static_cast<int>(Tone::black));

   if (tone_changed) {
      prefs->tone = static_cast<Tone>(tone);
      change.apply = true;
      change.save = true;
   }

   ImGui::Spacing();
   ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x * 0.55f - style.ItemInnerSpacing.x);

   bool opacity_changed = ImGui::SliderFloat("Window opacity", &prefs->window_opacity, kMinOpacity, kMaxOpacity, "%.2f",
                                             ImGuiSliderFlags_AlwaysClamp);

   change.apply |= opacity_changed;
   change.save |= ImGui::IsItemDeactivatedAfterEdit();
   ImGui::SetItemTooltip("Lower it to let the game show through behind the panels.");

   shell_card_end();

   return change;
}

}
