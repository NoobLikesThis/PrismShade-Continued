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

// rpcndr.h (pulled in by windows.h through the compat header) defines `small`
// as a type macro; the shell uses it as an ordinary local name.
#ifdef small
#undef small
#endif

namespace prismshade::menu {

namespace {

// The familiar sidebar and labeled rows, with Material sizing and switches.
constexpr float kWideFromFonts = 34.0f;
constexpr float kPaneFonts = 12.5f;
constexpr float kTitleBarFonts = 2.15f;
constexpr float kNavItemFonts = 2.9f;
constexpr float kRowFonts = 2.67f;
constexpr float kCompactRowFonts = 2.15f;
constexpr float kPivotFonts = 2.9f;
constexpr float kToggleWidthFonts = 3.25f;
constexpr float kToggleHeightFonts = 2.0f;
constexpr float kCheckFonts = 1.15f;
constexpr float kTitleScale = 1.75f;
constexpr float kSectionScale = 1.08f;
constexpr float kCaptionScale = 0.8f;
constexpr float kToggleAnimationRate = 18.0f;
constexpr float kSliderShare = 0.5f;
constexpr float kBoxShare = 0.42f;
constexpr float kBoxMinimumFonts = 7.0f;
// The row shows its file name beside the effect name from this width.
constexpr float kRowSourceFromFonts = 20.0f;
constexpr int kShadowSteps = 6;

constexpr float kPi = 3.14159265f;
constexpr float kLogoCornerTurn = 13.0f * kPi / 180.0f;
constexpr int kLogoCornerSegments = 5;
constexpr int kLogoPoints = 4 * (kLogoCornerSegments + 1);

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

float luminance(const ImVec4 &color)
{
   return 0.2126f * color.x + 0.7152f * color.y + 0.0722f * color.z;
}

float corner_rounding(float radius, const ShellSurface &surface, float limit)
{
   return std::clamp(radius * surface.rounding, 0.0f, limit);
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

// A rounded square turned about its centre, as a clockwise polygon.
void rounded_square(ImVec2 centre, float half, float radius, float turn, ImVec2 *points)
{
   float inner = half - radius;
   float cosine = std::cos(turn);
   float sine = std::sin(turn);
   const ImVec2 corners[4] = {ImVec2(inner, inner), ImVec2(-inner, inner), ImVec2(-inner, -inner), ImVec2(inner, -inner)};
   int index = 0;

   for (int corner = 0; corner < 4; corner++) {
      for (int step = 0; step <= kLogoCornerSegments; step++) {
         float degrees = static_cast<float>(corner) * 90.0f
            + 90.0f * static_cast<float>(step) / static_cast<float>(kLogoCornerSegments);
         float angle = degrees * kPi / 180.0f;
         float x = corners[corner].x + radius * std::cos(angle);
         float y = corners[corner].y + radius * std::sin(angle);

         points[index] = ImVec2(centre.x + x * cosine - y * sine, centre.y + x * sine + y * cosine);
         index++;
      }
   }
}

// The PrismShade mark: the primary tile, the glass tile turned on it, and the core.
void draw_logo(ImDrawList *draw, ImVec2 centre, float half, const ImVec4 &tile, const ImVec4 &ink)
{
   ImVec2 points[kLogoPoints];

   rounded_square(centre, half, half * 0.42f, 0.0f, points);
   draw->AddConvexPolyFilled(points, kLogoPoints, ImGui::GetColorU32(tile));

   rounded_square(centre, half * 0.58f, half * 0.2f, kLogoCornerTurn, points);
   draw->AddConvexPolyFilled(points, kLogoPoints, ImGui::GetColorU32(with_alpha(ink, 0.10f)));
   draw->AddPolyline(points, kLogoPoints, ImGui::GetColorU32(with_alpha(ink, 0.92f)), ImDrawFlags_Closed,
                     std::max(1.4f, half * 0.1f));

   rounded_square(centre, half * 0.17f, half * 0.06f, kLogoCornerTurn, points);
   draw->AddConvexPolyFilled(points, kLogoPoints, ImGui::GetColorU32(ink));
}

// Vector navigation icons, drawn from the accent and text colours rather than
// a second icon font, so every theme and font size renders the same marks.
void draw_nav_icon(ImDrawList *draw, const char *label, ImVec2 centre, float half, ImU32 ink, float stroke)
{
   if (std::strcmp(label, "Effects") == 0) {
      // Material auto_awesome dual-sparkle icon (matching MS_ICON_EFFECTS).
      const ImVec2 main(centre.x - half * 0.14f, centre.y + half * 0.08f);
      const ImVec2 small(centre.x + half * 0.56f, centre.y - half * 0.52f);
      const float main_reach = half * 0.88f, main_waist = half * 0.23f;
      const float small_reach = half * 0.42f, small_waist = half * 0.12f;
      const ImVec2 mv[4] = {ImVec2(main.x, main.y - main_reach), ImVec2(main.x + main_waist, main.y),
                            ImVec2(main.x, main.y + main_reach), ImVec2(main.x - main_waist, main.y)};
      const ImVec2 mh[4] = {ImVec2(main.x - main_reach, main.y), ImVec2(main.x, main.y - main_waist),
                            ImVec2(main.x + main_reach, main.y), ImVec2(main.x, main.y + main_waist)};
      const ImVec2 sv[4] = {ImVec2(small.x, small.y - small_reach), ImVec2(small.x + small_waist, small.y),
                            ImVec2(small.x, small.y + small_reach), ImVec2(small.x - small_waist, small.y)};
      const ImVec2 sh[4] = {ImVec2(small.x - small_reach, small.y), ImVec2(small.x, small.y - small_waist),
                            ImVec2(small.x + small_reach, small.y), ImVec2(small.x, small.y + small_waist)};
      draw->AddConvexPolyFilled(mv, 4, ink);
      draw->AddConvexPolyFilled(mh, 4, ink);
      draw->AddConvexPolyFilled(sv, 4, ink);
      draw->AddConvexPolyFilled(sh, 4, ink);
   } else if (std::strcmp(label, "Statistics") == 0 || std::strcmp(label, "Performance") == 0) {
      const float heights[3] = {0.95f, 1.55f, 1.2f};

      for (int bar = 0; bar < 3; bar++) {
         float x = centre.x + (static_cast<float>(bar) - 1.0f) * half * 0.62f;

         draw->AddRectFilled(ImVec2(x - half * 0.2f, centre.y + half * 0.85f - heights[bar] * half * 0.55f),
                             ImVec2(x + half * 0.2f, centre.y + half * 0.85f), ink, half * 0.16f);
      }
   } else if (std::strcmp(label, "DLSS 5") == 0 || std::strcmp(label, "AI Upscaling") == 0) {
      const ImVec2 main(centre.x - half * 0.1f, centre.y + half * 0.1f);
      const ImVec2 small(centre.x + half * 0.55f, centre.y - half * 0.5f);
      const float main_reach = half * 0.92f, main_waist = half * 0.22f;
      const float small_reach = half * 0.4f, small_waist = half * 0.1f;
      const ImVec2 vertical[4] = {ImVec2(main.x, main.y - main_reach), ImVec2(main.x + main_waist, main.y),
                                  ImVec2(main.x, main.y + main_reach), ImVec2(main.x - main_waist, main.y)};
      const ImVec2 horizontal[4] = {ImVec2(main.x - main_reach, main.y), ImVec2(main.x, main.y - main_waist),
                                    ImVec2(main.x + main_reach, main.y), ImVec2(main.x, main.y + main_waist)};
      const ImVec2 small_vertical[4] = {ImVec2(small.x, small.y - small_reach), ImVec2(small.x + small_waist, small.y),
                                        ImVec2(small.x, small.y + small_reach), ImVec2(small.x - small_waist, small.y)};
      const ImVec2 small_horizontal[4] = {ImVec2(small.x - small_reach, small.y), ImVec2(small.x, small.y - small_waist),
                                          ImVec2(small.x + small_reach, small.y), ImVec2(small.x, small.y + small_waist)};

      draw->AddConvexPolyFilled(vertical, 4, ink);
      draw->AddConvexPolyFilled(horizontal, 4, ink);
      draw->AddConvexPolyFilled(small_vertical, 4, ink);
      draw->AddConvexPolyFilled(small_horizontal, 4, ink);
   } else if (std::strcmp(label, "Settings") == 0) {
      draw->AddCircle(centre, half * 0.62f, ink, 24, stroke);
      draw->AddCircle(centre, half * 0.24f, ink, 16, stroke);

      for (int tooth = 0; tooth < 8; tooth++) {
         float angle = static_cast<float>(tooth) * 0.78539816f;
         float x = std::cos(angle), y = std::sin(angle);

         draw->AddLine(ImVec2(centre.x + x * half * 0.62f, centre.y + y * half * 0.62f),
                       ImVec2(centre.x + x * half * 0.94f, centre.y + y * half * 0.94f), ink, stroke * 1.5f);
      }
   } else if (std::strcmp(label, "About") == 0) {
      draw->AddCircle(centre, half * 0.92f, ink, 28, stroke);
      draw->AddCircleFilled(ImVec2(centre.x, centre.y - half * 0.4f), std::max(1.2f, half * 0.14f), ink);
      draw->AddLine(ImVec2(centre.x, centre.y - half * 0.06f), ImVec2(centre.x, centre.y + half * 0.5f), ink, stroke);
   } else {
      draw->AddCircle(centre, half * 0.9f, ink, 24, stroke);
      draw->AddCircleFilled(ImVec2(centre.x, centre.y - half * 0.36f), std::max(1.2f, half * 0.14f), ink);
      draw->AddLine(ImVec2(centre.x, centre.y - half * 0.02f), ImVec2(centre.x, centre.y + half * 0.48f), ink, stroke);
   }
}

void draw_check(ImDrawList *draw, ImVec2 centre, float size, ImU32 color, float thickness)
{
   const ImVec2 points[3] = {ImVec2(centre.x - size * 0.42f, centre.y + size * 0.02f),
                             ImVec2(centre.x - size * 0.1f, centre.y + size * 0.34f),
                             ImVec2(centre.x + size * 0.46f, centre.y - size * 0.34f)};

   draw->AddPolyline(points, 3, color, ImDrawFlags_None, thickness);
}

void draw_chevron(ImDrawList *draw, ImVec2 centre, float reach, bool forward, ImU32 color, float thickness)
{
   float half_width = reach * 0.42f;
   float half_height = reach * 0.78f;
   float direction = forward ? 1.0f : -1.0f;

   draw->AddLine(ImVec2(centre.x - half_width * direction, centre.y - half_height),
                 ImVec2(centre.x + half_width * direction, centre.y), color, thickness);
   draw->AddLine(ImVec2(centre.x + half_width * direction, centre.y),
                 ImVec2(centre.x - half_width * direction, centre.y + half_height), color, thickness);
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
   const float radius = corner_rounding(height * 0.5f, surface, height * 0.5f);
   ImVec4 fill = mixed(surface.field, surface.accent, shown);
   draw->AddRectFilled(origin, end, ImGui::GetColorU32(with_alpha(fill, dim)), radius);
   if (shown < 0.995f) {
      draw->AddRect(ImVec2(origin.x + dp, origin.y + dp), ImVec2(end.x - dp, end.y - dp),
                    ImGui::GetColorU32(with_alpha(surface.outline, (1.0f - shown) * dim)), std::max(0.0f, radius - dp), 0,
                    2.0f * dp);
   }
   const float knob_radius = (8.0f + 4.0f * shown) * dp;
   const ImVec2 knob(origin.x + (16.0f + 20.0f * shown) * dp, origin.y + height * 0.5f);
   if (hovered) {
      draw->AddCircleFilled(knob, 19.0f * dp, ImGui::GetColorU32(with_alpha(shown > 0.5f ? surface.accent : surface.text, 0.10f * dim)));
   }
   const ImVec4 knob_color = mixed(surface.outline, surface.on_accent, shown);
   draw->AddCircleFilled(knob, knob_radius, ImGui::GetColorU32(with_alpha(knob_color, dim)));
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

// The shared PrismShade blue first, then Windows' accent palette.
constexpr Swatch kSwatches[] = {
   {"Prism blue", 100.0f / 255.0f, 150.0f / 255.0f, 240.0f / 255.0f},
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
   float radius = std::clamp(ImGui::GetStyle().WindowRounding, 0.0f, std::min(size.x, size.y) * 0.5f);
   int columns = std::max(1, static_cast<int>(std::ceil(size.x / 64.0f)));
   int rows = std::max(1, static_cast<int>(std::ceil(size.y / 64.0f)));
   float tile_width = size.x / static_cast<float>(columns);
   float tile_height = size.y / static_cast<float>(rows);
   // Tinted from the text role so the grain reads on both dark and light tones.
   ImU32 tint = ImGui::GetColorU32(with_alpha(surface.text, surface.grain_strength * 0.05f));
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
   const ImVec4 primary = material_color(role.primary);
   const ImVec4 surface_base = material_color(role.surface);
   const ImVec4 surface_low = material_color(role.surface_container_low);
   const ImVec4 surface_plain = material_color(role.surface_container);

   surface.dark = dark;
   // The window steps from the sidebar tone with a touch of the seed down to
   // the base surface, so cards sit a step above the wash in either theme.
   const ImVec4 top = dark ? mixed(surface_low, primary, 0.07f) : mixed(surface_base, primary, 0.03f);
   const ImVec4 bottom = dark ? mixed(surface_base, primary, 0.02f) : surface_low;
   surface.content = with_alpha(top, opacity * 0.97f);
   surface.wash_bottom = with_alpha(bottom, opacity * 0.95f);
   surface.glow = with_alpha(primary, dark ? 0.017f : 0.012f);
   surface.pane = with_alpha(mixed(surface_low, primary, dark ? 0.02f : 0.0f), opacity * 0.94f);
   surface.card = with_alpha(surface_plain, opacity * 0.92f);
   surface.card_high = with_alpha(material_color(role.surface_container_high), opacity * 0.94f);
   surface.outline = material_color(role.outline_variant);
   surface.text = material_color(role.on_surface);
   surface.text_secondary = material_color(role.on_surface_variant);
   surface.divider = surface.outline;
   surface.hover = with_alpha(surface.text, kMSStateHover);
   surface.pressed = with_alpha(surface.text, kMSStatePressed);
   surface.field = material_color(role.surface_container_highest);
   surface.button = material_color(role.secondary_container);
   surface.on_button = material_color(role.on_secondary_container);
   surface.accent = primary;
   surface.on_accent = material_color(role.on_primary);
   surface.primary_container = material_color(role.primary_container);
   surface.on_primary_container = material_color(role.on_primary_container);
   surface.error = material_color(role.error);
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

   // The shell paints its own rounded backdrop; keeping the window background
   // clear means the chosen opacity blends once instead of stacking.
   ImGui::PushStyleColor(ImGuiCol_WindowBg, ImVec4(0.0f, 0.0f, 0.0f, 0.0f));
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

void shell_backdrop(ImVec2 origin, ImVec2 size, float rounding)
{
   if (size.x <= 0.0f || size.y <= 0.0f) return;

   ImDrawList *draw = ImGui::GetWindowDrawList();
   ShellSurface surface = shell_current_surface();
   const ImVec2 end(origin.x + size.x, origin.y + size.y);
   const ImU32 top = ImGui::GetColorU32(surface.content);
   const ImU32 bottom = ImGui::GetColorU32(surface.wash_bottom);
   const float radius = std::clamp(rounding, 0.0f, std::min(size.x, size.y) * 0.5f);

   if (radius <= 0.5f || size.y <= radius * 2.0f) {
      draw->AddRectFilled(origin, end, top, radius);
   } else {
      // Rounded caps keep the window's corners clean while one quad carries
      // the smooth middle of the gradient.
      draw->AddRectFilled(origin, ImVec2(end.x, origin.y + radius), top, radius, ImDrawFlags_RoundCornersTop);
      draw->AddRectFilled(ImVec2(origin.x, end.y - radius), end, bottom, radius, ImDrawFlags_RoundCornersBottom);
      draw->AddRectFilledMultiColor(ImVec2(origin.x, origin.y + radius), ImVec2(end.x, end.y - radius), top, top, bottom, bottom);
   }

   if (surface.glow.w <= 0.0f) return;

   // A soft accent flare in the upper right corner, inside the rounded bounds.
   draw->PushClipRect(origin, end, true);
   const float flare = std::min(size.x * 0.30f, size.y * 0.32f);
   const ImVec2 centre(end.x - size.x * 0.27f, origin.y + size.y * 0.20f);
   for (int ring = 0; ring < 7; ring++) {
      const float share = 1.0f - 0.12f * static_cast<float>(ring);
      draw->AddCircleFilled(centre, flare * share, ImGui::GetColorU32(surface.glow), 48);
   }
   draw->PopClipRect();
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

void shell_logo_mark(ImDrawList *draw, ImVec2 centre, float half, const ImVec4 &tile, const ImVec4 &ink)
{
   draw_logo(draw, centre, half, tile, ink);
}

void shell_brand()
{
   float font = ImGui::GetFontSize();
   float width = ImGui::GetContentRegionAvail().x;
   float mark = font * 2.1f;
   ImVec2 origin = ImGui::GetCursorScreenPos();
   ImDrawList *draw = ImGui::GetWindowDrawList();
   ShellSurface surface = shell_current_surface();

   draw_logo(draw, ImVec2(origin.x + mark * 0.5f, origin.y + mark * 0.5f), mark * 0.5f, surface.accent, surface.on_accent);

   const float title_size = font * 1.18f;
   const float caption = font * kCaptionScale;
   const float total = title_size + font * 0.08f + caption;
   const float text_x = origin.x + mark + font * 0.65f;
   const float top = origin.y + (mark - total) * 0.5f;

   draw->PushClipRect(origin, ImVec2(origin.x + width, origin.y + mark), true);
   draw->AddText(ImGui::GetFont(), title_size, ImVec2(text_x, top), ImGui::GetColorU32(surface.text), "PrismShade");
   const float cap_y = top + title_size + font * 0.08f;
   const float flake_r = caption * 0.36f;
   const ImVec2 flake_c(text_x + flake_r + 1.0f, cap_y + caption * 0.52f);
   const ImU32 flake_col = ImGui::GetColorU32(surface.accent);
   for (int arm = 0; arm < 3; ++arm) {
      const float a = static_cast<float>(arm) * (kPi / 3.0f);
      const float dx = std::cos(a) * flake_r;
      const float dy = std::sin(a) * flake_r;
      draw->AddLine(ImVec2(flake_c.x - dx, flake_c.y - dy), ImVec2(flake_c.x + dx, flake_c.y + dy), flake_col, 1.2f);
   }
   sized_text(draw, ImVec2(text_x + flake_r * 2.6f + 2.0f, cap_y), kCaptionScale, ImGui::GetColorU32(surface.text_secondary),
              "Holiday Edition");
   draw->PopClipRect();

   ImGui::Dummy(ImVec2(width, mark));
}

ShellBarAction shell_title_bar(const char *title)
{
   float font = ImGui::GetFontSize();
   float dp = font / 16.0f;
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

   const float mark = font * 0.95f;
   const float caption = font * 0.9f;
   const float title_x = origin.x + font * 0.9f;
   draw_logo(draw, ImVec2(title_x + mark * 0.5f, origin.y + height * 0.5f), mark * 0.5f, surface.accent, surface.on_accent);
   draw->PushClipRect(ImVec2(title_x + mark + font * 0.4f, origin.y),
                      ImVec2(origin.x + width - font * 3.2f, origin.y + height), true);
   draw->AddText(ImGui::GetFont(), caption, ImVec2(title_x + mark + font * 0.45f, origin.y + (height - caption) * 0.5f),
                 ImGui::GetColorU32(with_alpha(surface.text, 0.92f)), title);
   draw->PopClipRect();

   // The close button: a caption pill that takes the hover state layer.
   float close_width = font * 2.75f;
   ImVec2 close_origin(origin.x + width - close_width, origin.y);

   ImGui::SetCursorScreenPos(close_origin);
   action.close = ImGui::InvisibleButton("##close_menu", ImVec2(close_width, height), ImGuiButtonFlags_EnableNav);
   bool close_hovered = ImGui::IsItemHovered();
   bool close_held = ImGui::IsItemActive();
   const ImVec2 pill_min(close_origin.x + font * 0.15f, close_origin.y + 5.0f * dp);
   const ImVec2 pill_max(close_origin.x + close_width - font * 0.15f, close_origin.y + height - 5.0f * dp);
   const float pill_round = corner_rounding((pill_max.y - pill_min.y) * 0.5f, surface, (pill_max.y - pill_min.y) * 0.5f);

   if (close_hovered || close_held) {
      draw->AddRectFilled(pill_min, pill_max, ImGui::GetColorU32(close_held ? surface.pressed : surface.hover), pill_round);
   }

   const ImU32 ink = ImGui::GetColorU32(close_hovered ? surface.text : surface.text_secondary);
   const ImVec2 centre((pill_min.x + pill_max.x) * 0.5f, (pill_min.y + pill_max.y) * 0.5f);
   const float reach = font * 0.24f;
   draw->AddLine(ImVec2(centre.x - reach, centre.y - reach), ImVec2(centre.x + reach, centre.y + reach), ink, 1.6f * dp);
   draw->AddLine(ImVec2(centre.x + reach, centre.y - reach), ImVec2(centre.x - reach, centre.y + reach), ink, 1.6f * dp);

   ImGui::SetCursorScreenPos(ImVec2(origin.x, origin.y + height));

   return action;
}

void shell_pane_begin()
{
   float font = ImGui::GetFontSize();
   float dp = font / 16.0f;
   float width = shell_pane_width();
   ImVec2 origin = ImGui::GetCursorScreenPos();
   float height = ImGui::GetContentRegionAvail().y;
   ShellSurface surface = shell_current_surface();
   ImDrawList *draw = ImGui::GetWindowDrawList();

   // The pane starts below the caption and follows the window's lower corner.
   ImVec2 window = ImGui::GetWindowPos();
   float rounding = std::clamp(ImGui::GetStyle().WindowRounding, 0.0f, std::min(width, height) * 0.5f);

   draw->AddRectFilled(ImVec2(window.x, origin.y), ImVec2(origin.x + width, origin.y + height),
                       ImGui::GetColorU32(surface.pane), rounding, ImDrawFlags_RoundCornersBottomLeft);
   draw->AddLine(ImVec2(origin.x + width - 0.5f, origin.y + 6.0f * dp),
                 ImVec2(origin.x + width - 0.5f, origin.y + height - 6.0f * dp),
                 ImGui::GetColorU32(with_alpha(surface.outline, 0.35f)), 1.0f);
   shell_grain(origin, ImVec2(width, height));

   ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(font * 0.45f, font * 0.55f));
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
   const float inset_y = 3.0f * dp;
   const ImVec2 pill(origin.x + 3.0f * dp, origin.y + inset_y);
   const ImVec2 end(origin.x + width - 3.0f * dp, origin.y + height - inset_y);
   const float pill_round = corner_rounding((end.y - pill.y) * 0.5f, surface, (end.y - pill.y) * 0.5f);

   if (selection > 0.001f) {
      draw->AddRectFilled(pill, end, ImGui::GetColorU32(with_alpha(surface.button, selection)), pill_round);
   }
   if (hovered || held) {
      draw->AddRectFilled(pill, end, ImGui::GetColorU32(held ? surface.pressed : surface.hover), pill_round);
   }
   if (selection > 0.001f) {
      draw->AddRectFilled(ImVec2(pill.x + 2.0f * dp, pill.y + 10.0f * dp),
                          ImVec2(pill.x + 4.5f * dp, end.y - 10.0f * dp),
                          ImGui::GetColorU32(with_alpha(surface.accent, selection)), 1.5f * dp);
   }

   const ImVec4 idle = hovered ? surface.text : surface.text_secondary;
   const ImU32 ink = ImGui::GetColorU32(mixed(idle, surface.on_button, selection));
   const ImVec2 centre(pill.x + 25.0f * dp, origin.y + height * 0.5f);
   draw_nav_icon(draw, label, centre, 9.0f * dp, ink, 1.8f * dp);

   draw->PushClipRect(ImVec2(pill.x + 45.0f * dp, pill.y), ImVec2(end.x - 6.0f * dp, end.y), true);
   draw->AddText(ImVec2(pill.x + 45.0f * dp, origin.y + (height - font) * 0.5f), ink, label);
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
   const float total = ImGui::GetContentRegionAvail().x;
   const ImVec2 origin = ImGui::GetCursorScreenPos();
   const ShellSurface surface = shell_current_surface();
   ImDrawList *draw = ImGui::GetWindowDrawList();
   // Keep the track clear of the window's rounded top corners.
   const float inset = std::min(ImGui::GetStyle().WindowRounding * 0.6f, total * 0.08f);
   const float start_x = origin.x + inset;
   const float usable = std::max(1.0f, total - inset * 2.0f);
   const float width = usable / static_cast<float>(std::max(1, count));
   const float track_round = corner_rounding((height - 8.0f) * 0.5f, surface, (height - 8.0f) * 0.5f);

   draw->AddRectFilled(ImVec2(start_x, origin.y + 4.0f), ImVec2(start_x + usable, origin.y + height - 4.0f),
                       ImGui::GetColorU32(with_alpha(surface.field, 0.55f)), track_round);

   int pressed = -1;
   for (int index = 0; index < count; ++index) {
      const float x = start_x + width * static_cast<float>(index);
      ImGui::SetCursorScreenPos(ImVec2(x, origin.y));
      ImGui::PushID(index);
      if (ImGui::InvisibleButton("##page", ImVec2(width, height), ImGuiButtonFlags_EnableNav)) pressed = index;
      const bool hovered = ImGui::IsItemHovered();
      const bool held = ImGui::IsItemActive();
      ImGui::PopID();
      const bool active = selected == index;
      const ImVec2 pill_min(x + 2.0f, origin.y + 5.0f);
      const ImVec2 pill_max(x + width - 2.0f, origin.y + height - 5.0f);
      const float pill_round = corner_rounding((pill_max.y - pill_min.y) * 0.5f, surface, (pill_max.y - pill_min.y) * 0.5f);

      if (active) {
         draw->AddRectFilled(pill_min, pill_max, ImGui::GetColorU32(surface.button), pill_round);
      } else if (hovered || held) {
         draw->AddRectFilled(pill_min, pill_max, ImGui::GetColorU32(held ? surface.pressed : surface.hover), pill_round);
      }

      const float available = std::max(1.0f, width - 12.0f);
      const float scale = std::min(0.9f, available / std::max(1.0f, ImGui::CalcTextSize(labels[index]).x));
      const float text_width = ImGui::CalcTextSize(labels[index]).x * scale;
      sized_text(draw, ImVec2(x + (width - text_width) * 0.5f, origin.y + (height - font * scale) * 0.5f), scale,
                 ImGui::GetColorU32(active ? surface.on_button : (hovered ? surface.text : surface.text_secondary)),
                 labels[index]);
   }
   ImGui::SetCursorScreenPos(ImVec2(origin.x, origin.y + height));
   return pressed;
}

float shell_status_height(bool has_caption)
{
   return ImGui::GetFontSize() * (has_caption ? 3.1f : 2.2f);
}

void shell_status(const EngineStatus &status, const std::string &caption, float width)
{
   float font = ImGui::GetFontSize();
   float dp = font / 16.0f;
   float avail = width > 0.0f ? width : ImGui::GetContentRegionAvail().x;
   avail = std::max(avail, font * 4.0f);
   const std::string sub = !status.detail.empty() ? status.detail : caption;
   const bool has_sub = !sub.empty();
   float height = shell_status_height(has_sub);
   ImVec2 origin = ImGui::GetCursorScreenPos();
   ImDrawList *draw = ImGui::GetWindowDrawList();
   ShellSurface surface = shell_current_surface();

   ImGui::InvisibleButton("##status", ImVec2(avail, height));

   if (ImGui::IsItemHovered() && !status.tooltip.empty()) {
      ImGui::SetTooltip("%s", status.tooltip.c_str());
   }

   const ImVec2 end(origin.x + avail, origin.y + height);
   const float rounding = corner_rounding(14.0f * dp, surface, height * 0.5f);
   draw->AddRectFilled(origin, end, ImGui::GetColorU32(surface.card_high), rounding);
   draw->AddRect(origin, end, ImGui::GetColorU32(with_alpha(surface.outline, 0.3f)), rounding, 0, 1.0f);

   const ImVec4 light = light_color(status.light);
   float pulse = 0.0f;
   if (status.light == EngineLight::loading && surface.animations_enabled) {
      pulse = 0.5f + 0.5f * std::sin(static_cast<float>(ImGui::GetTime()) * 3.4f);
   }
   const ImVec2 dot(origin.x + 18.0f * dp, origin.y + height * 0.5f);
   draw->AddCircleFilled(dot, (10.0f + 3.0f * pulse) * dp, ImGui::GetColorU32(with_alpha(light, 0.16f + 0.11f * pulse)));
   draw->AddCircleFilled(dot, 4.2f * dp, ImGui::GetColorU32(light));

   const float text_x = origin.x + 34.0f * dp;
   draw->PushClipRect(ImVec2(text_x, origin.y), ImVec2(end.x - 8.0f * dp, end.y), true);
   if (has_sub) {
      const float top = origin.y + 9.0f * dp;
      draw->AddText(ImVec2(text_x, top), ImGui::GetColorU32(surface.text), status.label.c_str());
      sized_text(draw, ImVec2(text_x, top + font + 2.0f * dp), kCaptionScale, ImGui::GetColorU32(surface.text_secondary), sub.c_str());
   } else {
      draw->AddText(ImVec2(text_x, origin.y + (height - font) * 0.5f), ImGui::GetColorU32(surface.text), status.label.c_str());
   }
   draw->PopClipRect();
}

void shell_scan_row(const char *text)
{
   float font = ImGui::GetFontSize();
   float dp = font / 16.0f;
   float width = ImGui::GetContentRegionAvail().x;
   float height = font * 1.8f;
   ImVec2 origin = ImGui::GetCursorScreenPos();
   ImDrawList *draw = ImGui::GetWindowDrawList();
   ShellSurface surface = shell_current_surface();

   ImGui::Dummy(ImVec2(width, height));

   float pulse = surface.animations_enabled ? 0.5f + 0.5f * std::sin(static_cast<float>(ImGui::GetTime()) * 4.2f) : 0.5f;
   const ImVec2 dot(origin.x + 11.0f * dp, origin.y + height * 0.5f);
   draw->AddCircleFilled(dot, (8.0f + 3.0f * pulse) * dp, ImGui::GetColorU32(with_alpha(surface.accent, 0.14f + 0.08f * pulse)));
   draw->AddCircleFilled(dot, 3.6f * dp, ImGui::GetColorU32(surface.accent));
   draw->PushClipRect(origin, ImVec2(origin.x + width, origin.y + height), true);
   draw->AddText(ImVec2(dot.x + 12.0f * dp, origin.y + (height - font) * 0.5f),
                 ImGui::GetColorU32(surface.text_secondary), text);
   draw->PopClipRect();
}

bool shell_link_button(const char *label)
{
   float font = ImGui::GetFontSize();
   ImVec2 text_size = ImGui::CalcTextSize(label);
   ImVec2 origin = ImGui::GetCursorScreenPos();
   ImDrawList *draw = ImGui::GetWindowDrawList();
   ShellSurface surface = shell_current_surface();
   const float width = text_size.x + font * 0.6f;
   const float height = font * 1.7f;

   ImGui::PushID(label);
   bool pressed = ImGui::InvisibleButton("##link", ImVec2(width, height), ImGuiButtonFlags_EnableNav);
   bool hovered = ImGui::IsItemHovered();
   bool held = ImGui::IsItemActive();
   ImGui::PopID();

   const ImVec2 end(origin.x + width, origin.y + height);
   const float radius = corner_rounding(height * 0.5f, surface, height * 0.5f);
   const ImVec4 base = mixed(surface.card_high, surface.accent, 0.10f);
   draw->AddRectFilled(origin, end, ImGui::GetColorU32(base), radius);
   draw->AddRect(origin, end, ImGui::GetColorU32(with_alpha(surface.accent, 0.35f)), radius, 0, 1.0f);
   if (hovered || held) {
      draw->AddRectFilled(origin, end,
                          ImGui::GetColorU32(with_alpha(surface.text, held ? kMSStatePressed : kMSStateHover)),
                          radius);
   }

   const ImVec4 ink = mixed(surface.accent, surface.text, hovered ? 0.22f : 0.0f);
   draw->AddText(ImVec2(origin.x + font * 0.3f, origin.y + (height - font) * 0.5f), ImGui::GetColorU32(ink), label);

   return pressed;
}

void shell_page_title(const char *title)
{
   float font = ImGui::GetFontSize();
   ImVec2 origin = ImGui::GetCursorScreenPos();
   ImDrawList *draw = ImGui::GetWindowDrawList();
   ShellSurface surface = shell_current_surface();
   const float bar_width = font * 0.22f;
   const float title_height = font * kTitleScale;

   draw->AddRectFilled(ImVec2(origin.x, origin.y + font * 0.16f),
                       ImVec2(origin.x + bar_width, origin.y + font * 0.16f + title_height * 0.82f),
                       ImGui::GetColorU32(surface.accent), corner_rounding(bar_width * 0.5f, surface, bar_width * 0.5f));

   const float text_x = origin.x + bar_width + font * 0.55f;
   sized_text(draw, ImVec2(text_x, origin.y), kTitleScale, ImGui::GetColorU32(surface.text), title);
   ImGui::Dummy(ImVec2(bar_width + font * 0.55f + sized_width(title, kTitleScale), title_height + font * 0.35f));
}

void shell_section(const char *title)
{
   float font = ImGui::GetFontSize();
   ImVec2 origin = ImGui::GetCursorScreenPos();
   ImDrawList *draw = ImGui::GetWindowDrawList();
   ShellSurface surface = shell_current_surface();
   const float size = font * kSectionScale;
   const float bar = font * 0.17f;
   const float bar_top = origin.y + (size - font * 0.86f) * 0.5f;

   draw->AddRectFilled(ImVec2(origin.x, bar_top), ImVec2(origin.x + bar, bar_top + font * 0.86f),
                       ImGui::GetColorU32(surface.accent), corner_rounding(bar * 0.5f, surface, bar * 0.5f));

   const float text_x = origin.x + bar + font * 0.45f;
   sized_text(draw, ImVec2(text_x, origin.y), kSectionScale, ImGui::GetColorU32(surface.text), title);
   ImGui::Dummy(ImVec2(text_x - origin.x + sized_width(title, kSectionScale), size + font * 0.32f));
}

void shell_divider()
{
   float width = ImGui::GetContentRegionAvail().x;
   ImVec2 origin = ImGui::GetCursorScreenPos();
   ImDrawList *draw = ImGui::GetWindowDrawList();
   float y = origin.y + ImGui::GetStyle().ItemSpacing.y * 0.5f;

   draw->AddLine(ImVec2(origin.x, y), ImVec2(origin.x + width, y),
                 ImGui::GetColorU32(with_alpha(shell_current_surface().divider, 0.6f)));
   ImGui::Dummy(ImVec2(width, ImGui::GetStyle().ItemSpacing.y));
}

namespace {

bool card_window_begin(const char *id, ImVec2 size, float padding_x, float padding_y, float base_radius)
{
   float font = ImGui::GetFontSize();
   float dp = font / 16.0f;
   ShellSurface surface = shell_current_surface();
   ImGuiChildFlags flags = ImGuiChildFlags_AlwaysUseWindowPadding | ImGuiChildFlags_Borders;
   if (size.y == 0.0f) flags |= ImGuiChildFlags_AutoResizeY;

   ImGui::PushStyleColor(ImGuiCol_ChildBg, surface.card);
   ImGui::PushStyleColor(ImGuiCol_Border, with_alpha(surface.outline, 0.35f));
   ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, corner_rounding(base_radius * dp, surface, font * 1.4f));
   ImGui::PushStyleVar(ImGuiStyleVar_ChildBorderSize, 1.0f);
   ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(padding_x, padding_y));

   bool open = ImGui::BeginChild(id, size, flags);
   ImGui::PopStyleVar(3);
   ImGui::PopStyleColor(2);
   return open;
}

}

float shell_card_padding_y()
{
   return ImGui::GetFontSize() * 0.62f;
}

bool shell_card_begin(const char *id, ImVec2 size)
{
   return card_window_begin(id, size, ImGui::GetFontSize() * 0.9f, shell_card_padding_y(), 16.0f);
}

void shell_card_end()
{
   ImGui::EndChild();
}

bool shell_bar_begin(const char *id, ImVec2 size)
{
   float font = ImGui::GetFontSize();

   return card_window_begin(id, size, font * 0.5f, font * 0.35f, 14.0f);
}

void shell_bar_end()
{
   ImGui::EndChild();
}

float shell_banner_height()
{
   return ImGui::GetFontSize() * 2.1f;
}

ShellBanner shell_banner(const char *id, const char *text, const char *action_label, const ImVec4 &tone, bool pulsing,
                         const char *tooltip)
{
   float font = ImGui::GetFontSize();
   float dp = font / 16.0f;
   float width = std::max(ImGui::GetContentRegionAvail().x, font * 4.0f);
   float height = shell_banner_height();
   ImVec2 origin = ImGui::GetCursorScreenPos();
   ImDrawList *draw = ImGui::GetWindowDrawList();
   ShellSurface surface = shell_current_surface();
   const float padding_x = font * 0.6f;
   const float action_height = font * 1.6f;
   const bool has_tooltip = tooltip != nullptr && tooltip[0] != '\0';

   ImGui::PushID(id);

   float action_width = 0.0f;
   if (action_label != nullptr && action_label[0] != '\0') {
      action_width = ImGui::CalcTextSize(action_label).x + font * 1.1f;
      action_width = std::min(action_width, std::max(font * 3.0f, width - padding_x * 2.0f - font * 2.2f));
   }

   const ImVec2 end(origin.x + width, origin.y + height);
   const float rounding = corner_rounding(12.0f * dp, surface, height * 0.5f);
   const ImVec4 fill = mixed(surface.card, tone, 0.10f);

   draw->AddRectFilled(origin, end, ImGui::GetColorU32(fill), rounding);
   draw->AddRect(origin, end, ImGui::GetColorU32(with_alpha(tone, 0.35f)), rounding, 0, 1.0f);

   float pulse = 0.5f;
   if (pulsing && surface.animations_enabled) {
      pulse = 0.5f + 0.5f * std::sin(static_cast<float>(ImGui::GetTime()) * 4.2f);
   }
   const ImVec2 dot(origin.x + padding_x + 7.0f * dp, origin.y + height * 0.5f);
   draw->AddCircleFilled(dot, (8.0f + 3.0f * pulse) * dp, ImGui::GetColorU32(with_alpha(tone, 0.16f + 0.08f * pulse)));
   draw->AddCircleFilled(dot, 3.6f * dp, ImGui::GetColorU32(tone));

   const float text_left = dot.x + 13.0f * dp;
   const float text_right = origin.x + width - padding_x - (action_width > 0.0f ? action_width + font * 0.5f : 0.0f);
   if (text_right - text_left > font * 2.5f) {
      draw->PushClipRect(ImVec2(text_left, origin.y), ImVec2(text_right, origin.y + height), true);
      draw->AddText(ImVec2(text_left, origin.y + (height - font) * 0.5f), ImGui::GetColorU32(surface.text), text);
      draw->PopClipRect();
   }

   ShellBanner result;
   ImVec2 action_min(origin.x + width, origin.y);
   if (action_width > 0.0f) {
      action_min = ImVec2(origin.x + width - padding_x - action_width, origin.y + (height - action_height) * 0.5f);
      const ImVec2 action_max(action_min.x + action_width, action_min.y + action_height);
      const float action_rounding = corner_rounding(action_height * 0.5f, surface, action_height * 0.5f);

      ImGui::SetCursorScreenPos(action_min);
      bool pressed = ImGui::InvisibleButton("##action", ImVec2(action_width, action_height), ImGuiButtonFlags_EnableNav);
      bool hovered = ImGui::IsItemHovered();
      bool held = ImGui::IsItemActive();

      draw->AddRectFilled(action_min, action_max, ImGui::GetColorU32(surface.button), action_rounding);
      if (hovered || held) {
         draw->AddRectFilled(action_min, action_max,
                             ImGui::GetColorU32(with_alpha(surface.on_button, held ? kMSStatePressed : kMSStateHover)),
                             action_rounding);
      }
      const ImVec2 label_size = ImGui::CalcTextSize(action_label);
      draw->PushClipRect(action_min, action_max, true);
      draw->AddText(ImVec2(action_min.x + (action_width - label_size.x) * 0.5f,
                           action_min.y + (action_height - label_size.y) * 0.5f),
                    ImGui::GetColorU32(surface.on_button), action_label);
      draw->PopClipRect();
      result.action = pressed;
   }

   const ImVec2 hover_min(origin.x, origin.y);
   const ImVec2 hover_max(action_width > 0.0f ? action_min.x : origin.x + width, origin.y + height);
   if (has_tooltip && ImGui::IsWindowHovered(ImGuiHoveredFlags_None)
       && ImGui::IsMouseHoveringRect(hover_min, hover_max, true)) {
      ImGui::SetTooltip("%s", tooltip);
   }

   ImGui::PopID();

   // Advance past the banner without adding a trailing item, so a caller's
   // tooltip stays on the action button.
   ImGui::SetCursorScreenPos(ImVec2(origin.x, origin.y + height + ImGui::GetStyle().ItemSpacing.y));
   return result;
}

float shell_switch_chip_width(const char *label)
{
   float font = ImGui::GetFontSize();

   return font * 0.45f + ImGui::CalcTextSize(label).x + font * 0.35f + font * 2.0f + font * 0.45f;
}

float shell_switch_chip_height()
{
   return ImGui::GetFontSize() * 2.05f;
}

bool shell_switch_chip(const char *id, const char *label, bool *value)
{
   float font = ImGui::GetFontSize();
   float dp = font / 16.0f;
   const float width = shell_switch_chip_width(label);
   const float height = shell_switch_chip_height();
   const ImVec2 origin = ImGui::GetCursorScreenPos();

   ImGui::PushID(id);
   bool pressed = ImGui::InvisibleButton("##chip", ImVec2(width, height), ImGuiButtonFlags_EnableNav);
   ImGui::PopID();

   if (pressed) {
      *value = !*value;
   }

   const bool hovered = ImGui::IsItemHovered();
   const bool held = ImGui::IsItemActive();
   const float shown = toggle_progress(*value);
   ImDrawList *draw = ImGui::GetWindowDrawList();
   ShellSurface surface = shell_current_surface();
   const ImVec2 end(origin.x + width, origin.y + height);
   const float rounding = corner_rounding(height * 0.5f, surface, height * 0.5f);

   const ImVec4 fill = mixed(surface.card_high, surface.accent, 0.12f * shown);
   draw->AddRectFilled(origin, end, ImGui::GetColorU32(fill), rounding);
   if (hovered || held) {
      draw->AddRectFilled(origin, end,
                          ImGui::GetColorU32(with_alpha(surface.text, held ? kMSStatePressed : kMSStateHover)), rounding);
   }
   draw->AddRect(origin, end,
                 ImGui::GetColorU32(with_alpha(mixed(surface.outline, surface.accent, shown), 0.35f + 0.3f * shown)),
                 rounding, 0, 1.0f);

   const float padding_x = font * 0.45f;
   const float switch_width = font * 2.0f;
   const float switch_height = font * 1.4f;
   const ImVec2 switch_min(end.x - padding_x - switch_width, origin.y + (height - switch_height) * 0.5f);
   draw->PushClipRect(origin, ImVec2(switch_min.x, end.y), true);
   draw->AddText(ImVec2(origin.x + padding_x, origin.y + (height - font) * 0.5f),
                 ImGui::GetColorU32(surface.text), label);
   draw->PopClipRect();

   const ImVec2 switch_max(switch_min.x + switch_width, switch_min.y + switch_height);
   const float switch_rounding = corner_rounding(switch_height * 0.5f, surface, switch_height * 0.5f);

   draw->AddRectFilled(switch_min, switch_max, ImGui::GetColorU32(mixed(surface.field, surface.accent, shown)), switch_rounding);
   if (shown < 0.995f) {
      draw->AddRect(ImVec2(switch_min.x + dp, switch_min.y + dp), ImVec2(switch_max.x - dp, switch_max.y - dp),
                    ImGui::GetColorU32(with_alpha(surface.outline, (1.0f - shown) * 0.9f)),
                    std::max(0.0f, switch_rounding - dp), 0, 1.6f * dp);
   }
   const float knob_radius = (5.5f + 1.9f * shown) * dp;
   const float travel = switch_width - switch_height;
   const ImVec2 knob(switch_min.x + switch_height * 0.5f + travel * shown, switch_min.y + switch_height * 0.5f);
   draw->AddCircleFilled(knob, knob_radius, ImGui::GetColorU32(mixed(surface.outline, surface.on_accent, shown)));

   return pressed;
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

bool shell_list_row(const char *label, const char *source, bool *enabled, bool listed,
                    bool *removed, bool force_collapse)
{
   float font = ImGui::GetFontSize();
   float dp = font / 16.0f;
   float width = ImGui::GetContentRegionAvail().x;
   float height = shell_list_row_height();
   ImVec2 toggle = shell_toggle_size();
   float toggle_zone = toggle.x + font * 1.2f;
   bool can_remove = removed != nullptr && listed;
   float remove_zone = can_remove ? font * 1.5f : 0.0f;
   ImVec2 origin = ImGui::GetCursorScreenPos();
   ImVec2 end = ImVec2(origin.x + width, origin.y + height);
   ImDrawList *draw = ImGui::GetWindowDrawList();
   ShellSurface surface = shell_current_surface();
   float dim = listed ? 1.0f : 0.6f;
   float row_rounding = corner_rounding(10.0f * dp, surface, height * 0.5f);

   // The toggle first, so it is not the last item.
   ImGui::SetCursorScreenPos(ImVec2(origin.x + width - toggle_zone, origin.y));
   bool flipped = ImGui::InvisibleButton("##on", ImVec2(toggle_zone, height), ImGuiButtonFlags_EnableNav);

   if (flipped) {
      *enabled = !*enabled;
   }

   bool toggle_hovered = ImGui::IsItemHovered();
   float shown = toggle_progress(*enabled);
   ImGui::SetItemTooltip(*enabled ? "Turn off" : "Turn on");

   bool remove_hovered = false;
   bool remove_pressed = false;
   if (can_remove) {
      ImGui::SetCursorScreenPos(ImVec2(origin.x + width - toggle_zone - remove_zone, origin.y));
      remove_pressed = ImGui::InvisibleButton("##remove", ImVec2(remove_zone, height), ImGuiButtonFlags_EnableNav);
      remove_hovered = ImGui::IsItemHovered();
      if (remove_pressed) {
         *removed = true;
      }
      ImGui::SetItemTooltip("Remove from preset");
   }

   // The expander: a vector chevron in its own flat slot, rotated as the row opens.
   ImGuiID expanded = ImGui::GetID("##expanded");
   bool open = force_collapse ? false : ImGui::GetStateStorage()->GetBool(expanded);
   if (force_collapse) {
      ImGui::GetStateStorage()->SetBool(expanded, false);
   }
   float arrow = ImGui::GetFrameHeight();
   float chevron_size = font * 0.58f;

   ImGui::SetCursorScreenPos(ImVec2(origin.x + font * 0.3f, origin.y));
   bool arrow_pressed = ImGui::InvisibleButton("##expand", ImVec2(arrow, height), ImGuiButtonFlags_EnableNav);
   if (arrow_pressed) {
      open = !open;
      ImGui::GetStateStorage()->SetBool(expanded, open);
   }
   bool arrow_hovered = ImGui::IsItemHovered();
   float turn = transition(open, 0x6b21u);

   // The name, last, with the gap below the row as its spacing.
   float name_x = origin.x + font * 0.3f + arrow;
   float right_controls = toggle_zone + remove_zone;
   float name_width = std::max(font * 2.0f, width - right_controls - (name_x - origin.x));

   ImGui::SetCursorScreenPos(ImVec2(name_x, origin.y));

   if (ImGui::InvisibleButton("##settings", ImVec2(name_width, height), ImGuiButtonFlags_EnableNav)) {
      open = !open;
      ImGui::GetStateStorage()->SetBool(expanded, open);
   }

   bool name_hovered = ImGui::IsItemHovered();
   bool row_hovered = name_hovered || toggle_hovered || arrow_hovered || remove_hovered;

   // Subtle tinted plate + left accent pill bar when enabled, so active effects
   // pop visually at a glance without clutter.
   if (*enabled) {
      draw->AddRectFilled(origin, end, ImGui::GetColorU32(with_alpha(surface.accent, 0.09f)), row_rounding);
      float bar_w = std::max(2.5f, 3.0f * dp);
      float bar_pad = std::max(4.0f, 6.0f * dp);
      draw->AddRectFilled(ImVec2(origin.x + 1.0f, origin.y + bar_pad),
                          ImVec2(origin.x + 1.0f + bar_w, end.y - bar_pad),
                          ImGui::GetColorU32(with_alpha(surface.accent, 0.92f)), bar_w * 0.5f);
   }

   float hover_amount = transition(row_hovered, 0x1953u);
   if (hover_amount > 0.001f) {
      draw->AddRectFilled(origin, end, ImGui::GetColorU32(with_alpha(surface.hover, surface.hover.w * hover_amount)),
         row_rounding);
   }

   // The chevron sits centred in the expander slot, turning from right to down.
   const ImVec2 chevron_origin(origin.x + font * 0.3f + arrow * 0.5f, origin.y + height * 0.5f);
   if (arrow_hovered || arrow_pressed) {
      draw->AddCircleFilled(chevron_origin, font * 0.86f,
                            ImGui::GetColorU32(with_alpha(surface.text, arrow_pressed ? kMSStatePressed : kMSStateHover)));
   }
   {
      const float angle = turn * kPi * 0.5f;
      const float cosine = std::cos(angle), sine = std::sin(angle);
      ImVec2 raw[3] = {ImVec2(-chevron_size * 0.42f, -chevron_size * 0.7f), ImVec2(chevron_size * 0.42f, 0.0f),
                       ImVec2(-chevron_size * 0.42f, chevron_size * 0.7f)};
      ImVec2 points[3];
      for (int index = 0; index < 3; index++) {
         points[index] = ImVec2(chevron_origin.x + raw[index].x * cosine - raw[index].y * sine,
                                chevron_origin.y + raw[index].x * sine + raw[index].y * cosine);
      }
      draw->AddPolyline(points, 3, ImGui::GetColorU32(with_alpha(*enabled ? surface.text : surface.text_secondary, 0.95f * dim)),
                        ImDrawFlags_None, std::max(1.6f, 1.7f * dp));
   }

   float middle = origin.y + height * 0.5f;
   ImU32 ink = ImGui::GetColorU32(with_alpha(*enabled ? surface.text : surface.text_secondary, dim));
   float text_left = name_x + font * 0.4f;
   float text_right = origin.x + width - right_controls;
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
                 ImGui::GetColorU32(with_alpha(surface.text_secondary, 0.65f * dim)), source);
      draw->PopClipRect();
   }

   draw->PopClipRect();

   // Quick-remove icon shown on row hover so users don't need right-click.
   if (can_remove && (row_hovered || remove_hovered)) {
      ImVec2 cross_centre(origin.x + width - toggle_zone - remove_zone * 0.5f, middle);
      float r = font * 0.24f;
      if (remove_hovered) {
         draw->AddCircleFilled(cross_centre, font * 0.55f, ImGui::GetColorU32(with_alpha(surface.error, 0.18f)));
      }
      ImU32 cross_ink = ImGui::GetColorU32(remove_hovered ? surface.error : with_alpha(surface.text_secondary, 0.72f));
      float stroke = std::max(1.4f, 1.5f * dp);
      draw->AddLine(ImVec2(cross_centre.x - r, cross_centre.y - r), ImVec2(cross_centre.x + r, cross_centre.y + r), cross_ink, stroke);
      draw->AddLine(ImVec2(cross_centre.x + r, cross_centre.y - r), ImVec2(cross_centre.x - r, cross_centre.y + r), cross_ink, stroke);
   }

   draw_toggle(draw, ImVec2(origin.x + width - font * 0.6f - toggle.x, middle - toggle.y * 0.5f), shown, toggle_hovered, dim);

   return open;
}

float shell_filter_pills_width(const char *const *labels, int count)
{
   float font = ImGui::GetFontSize();
   float total = font * 0.35f;
   for (int i = 0; i < count; ++i) {
      total += ImGui::CalcTextSize(labels[i]).x + font * 1.1f;
   }
   return total + font * 0.35f;
}

int shell_filter_pills(const char *id, const char *const *labels, int count, int selected)
{
   float font = ImGui::GetFontSize();
   float dp = font / 16.0f;
   float height = ImGui::GetFrameHeight();
   float pad = font * 0.18f;
   float total_w = shell_filter_pills_width(labels, count);
   ImVec2 origin = ImGui::GetCursorScreenPos();
   ImDrawList *draw = ImGui::GetWindowDrawList();
   ShellSurface surface = shell_current_surface();
   float outer_r = corner_rounding(height * 0.5f, surface, height * 0.5f);
   float inner_r = corner_rounding((height - pad * 2.0f) * 0.5f, surface, (height - pad * 2.0f) * 0.5f);

   draw->AddRectFilled(origin, ImVec2(origin.x + total_w, origin.y + height),
                       ImGui::GetColorU32(with_alpha(surface.card, 0.85f)), outer_r);
   draw->AddRect(origin, ImVec2(origin.x + total_w, origin.y + height),
                 ImGui::GetColorU32(with_alpha(surface.outline, 0.32f)), outer_r, 0, std::max(1.0f, dp));

   int result = selected;
   float cursor_x = origin.x + pad;
   ImGui::PushID(id);
   for (int i = 0; i < count; ++i) {
      float seg_w = ImGui::CalcTextSize(labels[i]).x + font * 1.1f;
      ImVec2 seg_min(cursor_x, origin.y + pad);
      ImVec2 seg_max(cursor_x + seg_w, origin.y + height - pad);
      ImGui::SetCursorScreenPos(seg_min);
      ImGui::PushID(i);
      bool pressed = ImGui::InvisibleButton("##seg", ImVec2(seg_w, height - pad * 2.0f), ImGuiButtonFlags_EnableNav);
      bool hovered = ImGui::IsItemHovered();
      ImGui::PopID();
      if (pressed) {
         result = i;
      }
      bool is_selected = result == i;
      if (is_selected) {
         draw->AddRectFilled(seg_min, seg_max, ImGui::GetColorU32(with_alpha(surface.accent, 0.24f)), inner_r);
      } else if (hovered) {
         draw->AddRectFilled(seg_min, seg_max, ImGui::GetColorU32(with_alpha(surface.hover, surface.hover.w * 0.7f)), inner_r);
      }
      ImVec2 text_size = ImGui::CalcTextSize(labels[i]);
      ImU32 ink = ImGui::GetColorU32(is_selected ? surface.text : surface.text_secondary);
      draw->AddText(ImVec2(seg_min.x + (seg_w - text_size.x) * 0.5f,
                           seg_min.y + ((seg_max.y - seg_min.y) - text_size.y) * 0.5f),
                    ink, labels[i]);
      cursor_x += seg_w;
   }
   ImGui::PopID();
   ImGui::SetCursorScreenPos(ImVec2(origin.x + total_w, origin.y));
   ImGui::Dummy(ImVec2(0.0f, height));
   return result;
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
   bool held = enabled && ImGui::IsItemActive();
   ImDrawList *draw = ImGui::GetWindowDrawList();
   ShellSurface surface = shell_current_surface();
   float dim = enabled ? 1.0f : 0.4f;
   float track_x = origin.x + width - toggle.x - font * 0.2f;
   float label_y = has_hint ? origin.y + font * 0.35f : origin.y + (height - font) * 0.5f;

   if (hovered || held) {
      draw->AddRectFilled(origin, ImVec2(origin.x + width, origin.y + height),
                          ImGui::GetColorU32(held ? surface.pressed : surface.hover),
                          corner_rounding(12.0f * (font / 16.0f), surface, height * 0.5f));
   }

   draw->PushClipRect(origin, ImVec2(track_x - font * 0.4f, origin.y + height), true);
   draw->AddText(ImVec2(origin.x + font * 0.25f, label_y), ImGui::GetColorU32(with_alpha(surface.text, surface.text.w * dim)), label);

   if (has_hint) {
      sized_text(draw, ImVec2(origin.x + font * 0.25f, label_y + font * 1.25f), kCaptionScale,
                 ImGui::GetColorU32(with_alpha(surface.text_secondary, surface.text_secondary.w * dim)), hint);
   }

   draw->PopClipRect();
   draw_toggle(draw, ImVec2(track_x, origin.y + (height - toggle.y) * 0.5f), shown, hovered, dim);

   return pressed;
}

bool shell_check(const char *id, const char *label, bool *value)
{
   float font = ImGui::GetFontSize();
   float dp = font / 16.0f;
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
   float border = std::max(1.8f, 2.0f * dp);
   float rounding = corner_rounding(4.0f * dp, surface, box * 0.5f);

   if (*value) {
      draw->AddRectFilled(box_origin, box_end, ImGui::GetColorU32(hovered ? darker(surface.accent, 0.12f) : surface.accent), rounding);
      draw_check(draw, ImVec2((box_origin.x + box_end.x) * 0.5f, (box_origin.y + box_end.y) * 0.5f), box * 0.72f,
                 ImGui::GetColorU32(surface.on_accent), border);
   } else {
      float inset = border * 0.5f;
      draw->AddRect(ImVec2(box_origin.x + inset, box_origin.y + inset), ImVec2(box_end.x - inset, box_end.y - inset),
                    ImGui::GetColorU32(hovered ? surface.text : surface.text_secondary), rounding, 0, border);
   }

   draw->AddText(ImVec2(box_end.x + font * 0.6f, origin.y + (height - font) * 0.5f), ImGui::GetColorU32(surface.text), label);

   return pressed;
}

bool shell_slider_row(const char *id, const char *label, float *value, float minimum, float maximum, const char *format,
                      const char *tooltip)
{
   float font = ImGui::GetFontSize();
   float dp = font / 16.0f;
   float width = ImGui::GetContentRegionAvail().x;
   float frame = ImGui::GetFrameHeight();
   float slider_width = std::max(width * kSliderShare, font * 6.0f);
   float readout_width = font * 3.5f;
   float track_width = std::max(font * 2.0f, slider_width - readout_width - ImGui::GetStyle().ItemInnerSpacing.x);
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

   ImGui::PushID(id);
   bool changed = ImGui::SliderFloat("##value", value, minimum, maximum, "", ImGuiSliderFlags_AlwaysClamp);
   bool highlighted = ImGui::IsItemHovered() || ImGui::IsItemActive();
   ImGui::PopID();
   ImGui::PopStyleColor(6);

   ShellSurface surface = shell_current_surface();
   float middle = origin.y + frame * 0.5f;
   bool editing_text = ImGui::IsItemActive() && ImGui::GetIO().KeyCtrl;
   if (!editing_text) {
      float left = origin.x + width - slider_width + 6.0f * dp;
      float right = left + track_width - 12.0f * dp;
      float range = maximum - minimum;
      float progress = range > 0.0f ? std::clamp((*value - minimum) / range, 0.0f, 1.0f) : 0.0f;
      float marker = left + (right - left) * progress;
      float track = std::max(3.0f, font * 0.22f);
      draw->AddRectFilled(ImVec2(left, middle - track * 0.5f), ImVec2(right, middle + track * 0.5f),
                          ImGui::GetColorU32(with_alpha(surface.text, 0.15f)), track * 0.5f);
      draw->AddRectFilled(ImVec2(left, middle - track * 0.5f), ImVec2(marker, middle + track * 0.5f),
                          ImGui::GetColorU32(surface.accent), track * 0.5f);
      if (highlighted) {
         draw->AddCircleFilled(ImVec2(marker, middle), font * 0.56f,
                               ImGui::GetColorU32(with_alpha(surface.accent, 0.14f)));
      }
      draw->AddCircleFilled(ImVec2(marker, middle), font * 0.32f, ImGui::GetColorU32(surface.accent));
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
   float dp = font / 16.0f;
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

   float tile = font * 1.85f;
   float gap = font * 0.45f;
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
      float rounding = corner_rounding(9.0f * dp, surface, tile * 0.42f);

      draw->AddRectFilled(origin, end, ImGui::GetColorU32(hovered ? mixed(color, surface.text, 0.12f) : color), rounding);

      if (selected) {
         float ring = std::max(2.0f, 2.0f * dp);
         float pad = 2.5f * dp;

         draw->AddRect(ImVec2(origin.x - pad, origin.y - pad), ImVec2(end.x + pad, end.y + pad),
                       ImGui::GetColorU32(surface.text), rounding + pad, 0, ring);
         draw_check(draw, ImVec2((origin.x + end.x) * 0.5f, (origin.y + end.y) * 0.5f), tile * 0.42f,
                    luminance(color) > 0.55f ? IM_COL32(20, 23, 28, 255) : IM_COL32(255, 255, 255, 255),
                    std::max(1.6f, 2.0f * dp));
      }

      bool next_fits = ImGui::GetItemRectMax().x + gap + tile <= swatches_right;
      if (next_fits) ImGui::SameLine(0.0f, gap);
   }

   // Any other color: ImGui's picker button, a tile like the others.
   float picker_padding = std::max(0.0f, (tile - font) * 0.5f);
   bool custom = prefs->accent_enabled
      && std::none_of(std::begin(kSwatches), std::end(kSwatches), [&](const Swatch &swatch) { return near_color(prefs->accent, swatch); });

   ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(style.FramePadding.x, picker_padding));
   ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, corner_rounding(9.0f * dp, surface, tile * 0.42f));

   if (ImGui::ColorEdit3("##custom_accent", prefs->accent, ImGuiColorEditFlags_NoInputs | ImGuiColorEditFlags_NoLabel)) {
      prefs->accent_enabled = true;
      change.apply = true;
   }

   ImGui::PopStyleVar(2);
   change.save |= ImGui::IsItemDeactivatedAfterEdit();
   ImGui::SetItemTooltip("Custom color");

   if (custom) {
      ImVec2 minimum = ImGui::GetItemRectMin();
      ImVec2 maximum = ImGui::GetItemRectMax();
      float ring = std::max(2.0f, 2.0f * dp);
      float pad = 2.5f * dp;
      float rounding = corner_rounding(9.0f * dp, surface, tile * 0.42f);

      draw->AddRect(ImVec2(minimum.x - pad, minimum.y - pad), ImVec2(maximum.x + pad, maximum.y + pad),
                    ImGui::GetColorU32(surface.text), rounding + pad, 0, ring);
   }

   ImGui::Dummy(ImVec2(0.0f, font * 0.3f));
   shell_divider();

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
   float font = ImGui::GetFontSize();
   float dp = font / 16.0f;
   float width = ImGui::GetContentRegionAvail().x;
   float frame = ImGui::GetFrameHeight();
   float field_width = box_width(width);
   ImVec2 origin = ImGui::GetCursorScreenPos();
   ImVec2 field = ImVec2(origin.x + width - field_width, origin.y);
   ImDrawList *draw = ImGui::GetWindowDrawList();
   ShellSurface surface = shell_current_surface();

   row_label(draw, origin, field.x, frame, label);

   ImGui::SetCursorScreenPos(field);
   bool pressed = ImGui::InvisibleButton(id, ImVec2(field_width, frame), ImGuiButtonFlags_EnableNav);
   bool hovered = ImGui::IsItemHovered();
   ImVec2 field_end = ImVec2(field.x + field_width, field.y + frame);
   float rounding = corner_rounding(10.0f * dp, surface, frame * 0.5f);

   // A tonal key field: highest surface, a quiet outline, the accent while it listens.
   draw->AddRectFilled(field, field_end, ImGui::GetColorU32(surface.field), rounding);
   ImVec4 border = capturing ? surface.accent : with_alpha(surface.outline, hovered ? 0.95f : 0.55f);
   draw->AddRect(field, field_end, ImGui::GetColorU32(border), rounding, 0, capturing ? std::max(2.0f, font * 0.13f) : 1.0f);

   const char *text = capturing ? "Press a key..." : chord.c_str();
   ImU32 text_color = ImGui::GetColorU32(unset && !capturing ? surface.text_secondary : surface.text);
   ImVec2 text_position = ImVec2(field.x + font * 0.5f, field.y + (frame - font) * 0.5f);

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
      float border = std::max(1.7f, font * 0.12f);

      if (selected) {
         draw->AddCircle(center, radio * 0.46f, ImGui::GetColorU32(surface.accent), 24, border);
         draw->AddCircleFilled(center, radio * 0.24f, ImGui::GetColorU32(surface.accent));
      } else {
         if (hovered) draw->AddCircleFilled(center, radio * 0.78f, ImGui::GetColorU32(surface.hover));
         draw->AddCircle(center, radio * 0.46f, ImGui::GetColorU32(hovered ? surface.text : surface.text_secondary), 24, border);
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
   if (count <= 0) {
      return false;
   }

   float width = ImGui::GetContentRegionAvail().x;
   float frame = ImGui::GetFrameHeight();
   float field_width = box_width(width);
   ImVec2 origin = ImGui::GetCursorScreenPos();
   ImDrawList *draw = ImGui::GetWindowDrawList();
   bool changed = false;
   int current = std::clamp(*value, 0, count - 1);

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

bool shell_arrow_button(const char *id, ImGuiDir direction, const ImVec2 &size)
{
   float font = ImGui::GetFontSize();
   ImVec2 origin = ImGui::GetCursorScreenPos();
   ImVec2 button_size = ImVec2(size.x, size.y > 0.0f ? size.y : ImGui::GetFrameHeight());
   bool pressed = ImGui::InvisibleButton(id, button_size, ImGuiButtonFlags_EnableNav);
   bool hovered = ImGui::IsItemHovered();
   bool held = ImGui::IsItemActive();
   ImDrawList *draw = ImGui::GetWindowDrawList();
   ShellSurface surface = shell_current_surface();
   const ImVec2 end(origin.x + button_size.x, origin.y + button_size.y);
   const ImVec2 centre(origin.x + button_size.x * 0.5f, origin.y + button_size.y * 0.5f);
   const float radius = std::min(button_size.x, button_size.y) * 0.5f;
   const float rounding = corner_rounding(radius, surface, radius);

   draw->AddRectFilled(origin, end, ImGui::GetColorU32(surface.button), rounding);
   if (hovered || held) {
      draw->AddRectFilled(origin, end, ImGui::GetColorU32(with_alpha(surface.on_button, held ? kMSStatePressed : kMSStateHover)), rounding);
   }
   draw_chevron(draw, centre, radius * 0.44f, direction != ImGuiDir_Left, ImGui::GetColorU32(surface.on_button),
                std::max(1.8f, font * 0.11f));
   return pressed;
}

ImVec2 shell_launcher_size()
{
   float font = ImGui::GetFontSize();
   float padding = font * 0.62f;
   float mark = font * 1.5f;
   float gap = font * 0.55f;
   float title = ImGui::CalcTextSize("PrismShade").x;
   float subtitle = sized_width("In-game overlay", kCaptionScale);

   return ImVec2(padding * 2.0f + mark + gap + std::max(title, subtitle),
                 padding * 2.0f + font + font * 0.15f + font * kCaptionScale);
}

void shell_launcher(ImDrawList *draw, ImVec2 origin, bool hovered, bool pressed)
{
   float font = ImGui::GetFontSize();
   float padding = font * 0.62f;
   float mark = font * 1.5f;
   float gap = font * 0.55f;
   ImVec2 size = shell_launcher_size();
   ImVec2 end = ImVec2(origin.x + size.x, origin.y + size.y);
   ShellSurface surface = shell_current_surface();
   const float rounding = corner_rounding(font * 0.7f, surface, size.y * 0.5f);

   // Soft shadow keeps the plate readable over a bright scene.
   draw->AddRectFilled(ImVec2(origin.x + 1.0f, origin.y + 3.0f), ImVec2(end.x + 1.0f, end.y + 4.0f),
                       ImGui::GetColorU32(black(0.22f)), rounding);
   draw->AddRectFilled(ImVec2(origin.x, origin.y + 1.0f), ImVec2(end.x, end.y + 2.0f),
                       ImGui::GetColorU32(black(0.12f)), rounding);

   ImVec4 plate = with_alpha(surface.card_high, 0.96f);
   if (pressed) {
      plate = mixed(plate, surface.accent, 0.18f);
   } else if (hovered) {
      plate = mixed(plate, surface.accent, 0.08f);
   }
   draw->AddRectFilled(origin, end, ImGui::GetColorU32(plate), rounding);
   draw->AddRect(origin, end,
                 ImGui::GetColorU32(with_alpha(hovered ? surface.accent : surface.outline, hovered ? 0.9f : 0.5f)),
                 rounding, 0, 1.0f);

   draw_logo(draw, ImVec2(origin.x + padding + mark * 0.5f, origin.y + size.y * 0.5f), mark * 0.5f, surface.accent,
             surface.on_accent);

   const float text_x = origin.x + padding + mark + gap;
   const float caption = font * kCaptionScale;
   const float total = font + font * 0.15f + caption;
   const float top = origin.y + (size.y - total) * 0.5f;
   draw->AddText(ImVec2(text_x, top), ImGui::GetColorU32(surface.text), "PrismShade");
   sized_text(draw, ImVec2(text_x, top + font + font * 0.15f), kCaptionScale, ImGui::GetColorU32(surface.text_secondary),
              "In-game overlay");
}

void shell_stat(const char *id, const char *title, const std::string &value, const char *unit, const std::string &detail,
                const std::vector<float> &history, float scale, float width)
{
   float font = ImGui::GetFontSize();
   float dp = font / 16.0f;
   float big = font * kTitleScale;
   float caption = font * kCaptionScale;
   float padding = font * 0.8f;
   float graph_height = font * 1.9f;
   float height = padding * 2.0f + caption + font * 0.25f + big + font * 0.05f + caption + font * 0.55f + graph_height;
   ImVec2 origin = ImGui::GetCursorScreenPos();
   ImVec2 end = ImVec2(origin.x + width, origin.y + height);
   ImDrawList *draw = ImGui::GetWindowDrawList();
   ShellSurface surface = shell_current_surface();
   const ImVec4 accent = surface.accent;
   const float rounding = corner_rounding(16.0f * dp, surface, font * 1.4f);

   ImGui::PushID(id);
   ImGui::Dummy(ImVec2(width, height));
   ImGui::PopID();

   draw->AddRectFilled(origin, end, ImGui::GetColorU32(surface.card), rounding);
   draw->AddRect(origin, end, ImGui::GetColorU32(with_alpha(surface.outline, 0.35f)), rounding, 0, 1.0f);

   const float x = origin.x + padding;
   const float right = end.x - padding;
   float y = origin.y + padding;

   sized_text(draw, ImVec2(x, y), kCaptionScale, ImGui::GetColorU32(surface.text_secondary), title);
   y += caption + font * 0.25f;

   sized_text(draw, ImVec2(x, y), kTitleScale, ImGui::GetColorU32(surface.text), value.c_str());
   float value_width = sized_width(value.c_str(), kTitleScale);
   draw->AddText(ImVec2(x + value_width + font * 0.35f, y + big - font * 0.92f), ImGui::GetColorU32(surface.text_secondary), unit);
   y += big + font * 0.05f;

   sized_text(draw, ImVec2(x, y), kCaptionScale, ImGui::GetColorU32(surface.text_secondary), detail.c_str());
   y += caption + font * 0.55f;

   const float graph_top = y;
   const float graph_bottom = y + graph_height;

   // The graph: a filled band under the line, on a hairline baseline.
   draw->AddLine(ImVec2(x, graph_bottom), ImVec2(right, graph_bottom),
                 ImGui::GetColorU32(with_alpha(surface.outline, 0.4f)), 1.0f);

   std::size_t count = history.size();
   float top_value = std::max(scale, 1.0f);

   if (count >= 2) {
      float step = (right - x) / static_cast<float>(RateMeter::kHistoryLength - 1);
      float start = right - step * static_cast<float>(count - 1);
      ImU32 fill = ImGui::GetColorU32(with_alpha(accent, 0.16f));
      ImU32 line = ImGui::GetColorU32(accent);
      ImVec2 previous;
      bool has_previous = false;
      const float plot = graph_height - font * 0.1f;

      for (std::size_t index = 0; index < count; index++) {
         float share = std::clamp(history[index] / top_value, 0.0f, 1.0f);
         ImVec2 point = ImVec2(start + step * static_cast<float>(index), graph_bottom - share * plot);

         if (has_previous) {
            draw->AddQuadFilled(ImVec2(previous.x, graph_bottom), previous, point, ImVec2(point.x, graph_bottom), fill);
            draw->AddLine(previous, point, line, std::max(1.5f, 1.6f * dp));
         }

         previous = point;
         has_previous = true;
      }

      if (has_previous) {
         draw->AddCircleFilled(previous, std::max(2.0f, 2.6f * dp), line);
      }
   } else {
      sized_text(draw, ImVec2(x, graph_top + (graph_height - caption) * 0.5f), kCaptionScale,
                 ImGui::GetColorU32(surface.text_secondary), "Collecting...");
   }
}

void shell_meter_row(const char *label, const std::string &note, const std::string &value, float fraction,
                     const std::string &detail)
{
   ImGuiStyle &style = ImGui::GetStyle();
   float font = ImGui::GetFontSize();
   float width = ImGui::GetContentRegionAvail().x;
   float bar_height = std::max(4.0f, font * 0.28f);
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
   float rounding = bar_height * 0.5f;

   draw->AddRectFilled(ImVec2(origin.x, bar_top), ImVec2(origin.x + width, bar_top + bar_height),
                       ImGui::GetColorU32(with_alpha(surface.field, 0.8f)), rounding);

   if (fraction >= 0.0f) {
      float filled = std::min(width, std::max(bar_height, width * std::clamp(fraction, 0.0f, 1.0f)));
      ImVec4 fill = fraction > 0.9f ? palette().warning : surface.accent;

      draw->AddRectFilled(ImVec2(origin.x, bar_top), ImVec2(origin.x + filled, bar_top + bar_height),
                          ImGui::GetColorU32(fill), rounding);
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
   float rounding = corner_rounding(font * 0.5f, surface, size.y * 0.5f);

   // The badge is the only thing drawn over the game rather than inside the
   // menu, so it inverts the theme: the theme's text colour becomes the card,
   // the theme's content colour becomes the text on it. It used to be a fixed
   // near-white card, which left light text on a light card in every theme whose
   // text is near-white - the whole badge was unreadable.
   const ImVec4 card = ImVec4(surface.text.x, surface.text.y, surface.text.z, 0.92f);
   const ImVec4 on_card = ImVec4(surface.content.x, surface.content.y, surface.content.z, 1.0f);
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
