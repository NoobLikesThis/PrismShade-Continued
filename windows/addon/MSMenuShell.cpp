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

// BLOWOUT Material 3 shell metrics: slim 58px icon rail + floating 22px stage.
constexpr float kWideFromFonts = 35.0f;       // >= ~560px -> slim icon rail + floating stage
constexpr float kPaneFonts = 3.75f;           // ~60px quiet BLOWOUT icon rail
constexpr float kHeaderBarFonts = 3.30f;
constexpr float kFooterBarFonts = 1.80f;
constexpr float kNavItemFonts = 2.65f;
constexpr float kRowFonts = 2.38f;
constexpr float kCompactRowFonts = 1.95f;
constexpr float kPivotFonts = 2.45f;
constexpr float kToggleWidthFonts = 2.35f;    // Crisp BLOWOUT ~38px Material 3 switch
constexpr float kToggleHeightFonts = 1.26f;   // Crisp BLOWOUT ~20px Material 3 switch
constexpr float kCheckFonts = 1.12f;
constexpr float kTitleScale = 1.55f;
constexpr float kSectionScale = 1.02f;
constexpr float kCaptionScale = 0.8f;
constexpr float kToggleAnimationRate = 18.0f;
constexpr float kSliderShare = 0.5f;
constexpr float kBoxShare = 0.42f;
constexpr float kBoxMinimumFonts = 7.0f;
// The row shows its file name beside the effect name from this width.
constexpr float kRowSourceFromFonts = 18.5f;
constexpr int kShadowSteps = 8;

constexpr float kPi = 3.14159265f;
constexpr float kLogoCornerTurn = 13.0f * kPi / 180.0f;
constexpr int kLogoCornerSegments = 5;
constexpr int kLogoPoints = 4 * (kLogoCornerSegments + 1);

const ShellSurface *g_active_surface = nullptr;
ImTextureID g_grain_texture = 0;
ImFont *g_bold_font = nullptr;
ImFont *g_display_font = nullptr;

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

ImVec4 lighter(const ImVec4 &color, float amount)
{
   return ImVec4(color.x + (1.0f - color.x) * amount,
                 color.y + (1.0f - color.y) * amount,
                 color.z + (1.0f - color.z) * amount,
                 color.w);
}

// Per-vertex linear gradient shading that preserves anti-aliased fringe alpha.
void shade_verts_gradient(ImDrawList *draw, int vtx_start, ImVec2 p0, ImVec2 p1,
                          const ImVec4 &col0, const ImVec4 &col1)
{
   const ImVec2 d(p1.x - p0.x, p1.y - p0.y);
   const float len2 = d.x * d.x + d.y * d.y;
   if (len2 <= 1e-6f) return;
   const float inv = 1.0f / len2;
   ImDrawVert *verts = draw->VtxBuffer.Data;
   const int vtx_end = draw->VtxBuffer.Size;
   for (int i = vtx_start; i < vtx_end; ++i) {
      const float t = std::clamp(((verts[i].pos.x - p0.x) * d.x + (verts[i].pos.y - p0.y) * d.y) * inv, 0.0f, 1.0f);
      const float orig_a = static_cast<float>((verts[i].col >> IM_COL32_A_SHIFT) & 0xFF) / 255.0f;
      const ImVec4 c(
         col0.x + (col1.x - col0.x) * t,
         col0.y + (col1.y - col0.y) * t,
         col0.z + (col1.z - col0.z) * t,
         (col0.w + (col1.w - col0.w) * t) * orig_a);
      verts[i].col = ImGui::GetColorU32(c);
   }
}

void derive_gradient_pair(const ImVec4 &base, bool dark, float strength, ImVec4 &c0, ImVec4 &c1)
{
   const float hi = dark ? strength * 0.62f : strength * 0.48f;
   const float lo = dark ? strength * 0.92f : strength * 0.56f;
   c0 = lighter(base, hi);
   c1 = darker(base, lo);
   c0.w = base.w;
   c1.w = base.w;
}

void accent_gradient_pair(const ShellSurface &surface, const ImVec4 &accent, float alpha, ImVec4 &c0, ImVec4 &c1)
{
   const ImVec4 hi = lighter(accent, surface.dark ? 0.22f : 0.16f);
   const ImVec4 lo = mixed(darker(accent, surface.dark ? 0.20f : 0.24f), surface.tertiary, 0.34f);
   c0 = with_alpha(hi, alpha);
   c1 = with_alpha(lo, alpha);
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

void bold_text(ImDrawList *draw, ImVec2 position, float size_px, ImU32 color, const char *text)
{
   ImFont *f = g_bold_font != nullptr ? g_bold_font : ImGui::GetFont();
   draw->AddText(f, size_px, position, color, text);
}

float bold_width(const char *text, float size_px)
{
   ImFont *f = g_bold_font != nullptr ? g_bold_font : ImGui::GetFont();
   return f->CalcTextSizeA(size_px, FLT_MAX, 0.0f, text).x;
}

void display_text(ImDrawList *draw, ImVec2 position, float size_px, ImU32 color, const char *text)
{
   ImFont *f = g_display_font != nullptr ? g_display_font : (g_bold_font != nullptr ? g_bold_font : ImGui::GetFont());
   draw->AddText(f, size_px, position, color, text);
}

float display_width(const char *text, float size_px)
{
   ImFont *f = g_display_font != nullptr ? g_display_font : (g_bold_font != nullptr ? g_bold_font : ImGui::GetFont());
   return f->CalcTextSizeA(size_px, FLT_MAX, 0.0f, text).x;
}

// Editorial tracked uppercase text (`letter-spacing: 0.14em`).
void draw_tracked_text(ImDrawList *draw, ImFont *font_ptr, float size_px, ImVec2 pos, ImU32 color,
                       const char *text, float tracking_px)
{
   float x = pos.x;
   for (const char *p = text; *p != '\0'; ) {
      const unsigned char c = static_cast<unsigned char>(*p);
      int bytes = 1;
      if ((c & 0xE0) == 0xC0) bytes = 2;
      else if ((c & 0xF0) == 0xE0) bytes = 3;
      else if ((c & 0xF8) == 0xF0) bytes = 4;
      draw->AddText(font_ptr, size_px, ImVec2(x, pos.y), color, p, p + bytes);
      x += font_ptr->CalcTextSizeA(size_px, FLT_MAX, 0.0f, p, p + bytes).x + tracking_px;
      p += bytes;
   }
}

void draw_amber_diamond(ImDrawList *draw, ImVec2 c, float r, ImU32 fill, ImU32 ink)
{
   const ImVec2 pts[4] = {ImVec2(c.x, c.y - r), ImVec2(c.x + r, c.y),
                          ImVec2(c.x, c.y + r), ImVec2(c.x - r, c.y)};
   draw->AddConvexPolyFilled(pts, 4, fill);
   draw->AddPolyline(pts, 4, ink, ImDrawFlags_Closed, 1.25f);
   draw->AddLine(ImVec2(c.x, c.y - r * 0.44f), ImVec2(c.x, c.y + r * 0.14f), ink, 1.35f);
   draw->AddCircleFilled(ImVec2(c.x, c.y + r * 0.42f), 1.0f, ink, 8);
}

// Signature PrismShade luminous accent pill: subtle soft bloom + smooth gradient.
void draw_luminous_pill(ImDrawList *draw, ImVec2 pmin, ImVec2 pmax, float radius, const ImVec4 &accent,
                        float alpha, bool dark, float dp)
{
   if (alpha <= 0.002f) return;
   if (dark) {
      const float spread = 2.0f * dp;
      const float drop = 1.0f * dp;
      draw->AddRectFilled(ImVec2(pmin.x - spread, pmin.y - spread * 0.2f + drop),
                          ImVec2(pmax.x + spread, pmax.y + spread * 0.45f + drop),
                          ImGui::GetColorU32(with_alpha(accent, 0.11f * alpha)), radius + spread);
   }
   const ShellSurface surface = shell_current_surface();
   ImVec4 c0, c1;
   accent_gradient_pair(surface, accent, alpha, c0, c1);
   const int vtx_start = draw->VtxBuffer.Size;
   draw->AddRectFilled(pmin, pmax, IM_COL32_WHITE, radius);
   shade_verts_gradient(draw, vtx_start, pmin, pmax, c0, c1);
}

// Signature PrismShade smoked-glass capsule: clean dark glass fill + 1px hairline rim.
void draw_glass_pill(ImDrawList *draw, ImVec2 pmin, ImVec2 pmax, float radius, const ShellSurface &surface,
                     bool strong_rim = true)
{
   const ImVec4 fill = surface.dark
      ? ImVec4(0.055f, 0.067f, 0.102f, std::clamp(0.76f + surface.content.w * 0.16f, 0.80f, 0.94f))
      : with_alpha(surface.card, 0.94f);
   shell_gradient_fill(draw, pmin, pmax, fill, radius, 0, true, 0.22f);
   const ImVec4 rim = surface.dark
      ? ImVec4(1.0f, 1.0f, 1.0f, strong_rim ? 0.11f : 0.075f)
      : with_alpha(surface.outline, strong_rim ? 0.30f : 0.22f);
   draw->AddRect(pmin, pmax, ImGui::GetColorU32(rim), radius, 0, 1.0f);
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
   {
      const ShellSurface surface = shell_current_surface();
      ImVec4 c0, c1;
      accent_gradient_pair(surface, tile, tile.w, c0, c1);
      const int vtx_start = draw->VtxBuffer.Size;
      draw->AddConvexPolyFilled(points, kLogoPoints, IM_COL32_WHITE);
      shade_verts_gradient(draw, vtx_start, ImVec2(centre.x - half, centre.y - half),
                           ImVec2(centre.x + half, centre.y + half), c0, c1);
   }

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
   if (std::strcmp(label, "Home") == 0 || std::strcmp(label, "Effects") == 0) {
      // Clean outlined Material Home icon matching the reference rail.
      const ImVec2 roof[3] = {ImVec2(centre.x - half * 0.92f, centre.y - half * 0.05f),
                              ImVec2(centre.x, centre.y - half * 0.88f),
                              ImVec2(centre.x + half * 0.92f, centre.y - half * 0.05f)};
      draw->AddPolyline(roof, 3, ink, ImDrawFlags_None, stroke * 1.05f);
      const ImVec2 body[4] = {ImVec2(centre.x - half * 0.66f, centre.y - half * 0.16f),
                              ImVec2(centre.x - half * 0.66f, centre.y + half * 0.82f),
                              ImVec2(centre.x + half * 0.66f, centre.y + half * 0.82f),
                              ImVec2(centre.x + half * 0.66f, centre.y - half * 0.16f)};
      draw->AddPolyline(body, 4, ink, ImDrawFlags_None, stroke);
      draw->AddRect(ImVec2(centre.x - half * 0.22f, centre.y + half * 0.22f),
                    ImVec2(centre.x + half * 0.22f, centre.y + half * 0.82f), ink, 0.0f, 0, stroke * 0.9f);
   } else if (std::strcmp(label, "Weather") == 0) {
      // Crisp cloud + sun peeking behind upper right
      const ImVec2 sun(centre.x + half * 0.32f, centre.y - half * 0.34f);
      draw->AddCircle(sun, half * 0.32f, ink, 16, stroke * 0.95f);
      draw->AddCircleFilled(ImVec2(centre.x - half * 0.28f, centre.y + half * 0.16f), half * 0.34f, ink, 16);
      draw->AddCircleFilled(ImVec2(centre.x + half * 0.08f, centre.y + half * 0.04f), half * 0.40f, ink, 18);
      draw->AddCircleFilled(ImVec2(centre.x + half * 0.40f, centre.y + half * 0.22f), half * 0.28f, ink, 16);
      draw->AddRectFilled(ImVec2(centre.x - half * 0.28f, centre.y + half * 0.14f),
                          ImVec2(centre.x + half * 0.40f, centre.y + half * 0.50f), ink, half * 0.10f);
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

// Minimal vector icons for the independent frosted-glass bottom quick-toggle chips.
void draw_chip_icon(ImDrawList *draw, const char *label, ImVec2 c, float r, ImU32 ink, float stroke)
{
   if (std::strcmp(label, "Shaders") == 0 || std::strcmp(label, "Master") == 0) {
      // Crisp 4-point sparkle star.
      const float reach = r * 1.02f;
      const float waist = r * 0.28f;
      const ImVec2 v[4] = {ImVec2(c.x, c.y - reach), ImVec2(c.x + waist, c.y),
                           ImVec2(c.x, c.y + reach), ImVec2(c.x - waist, c.y)};
      const ImVec2 h[4] = {ImVec2(c.x - reach, c.y), ImVec2(c.x, c.y - waist),
                           ImVec2(c.x + reach, c.y), ImVec2(c.x, c.y + waist)};
      draw->AddConvexPolyFilled(v, 4, ink);
      draw->AddConvexPolyFilled(h, 4, ink);
   } else if (std::strcmp(label, "Performance mode") == 0 || std::strcmp(label, "Perf mode") == 0) {
      // Crisp lightning bolt.
      const ImVec2 pts[4] = {ImVec2(c.x + r * 0.22f, c.y - r * 0.95f), ImVec2(c.x - r * 0.55f, c.y + r * 0.08f),
                             ImVec2(c.x + r * 0.55f, c.y - r * 0.08f), ImVec2(c.x - r * 0.22f, c.y + r * 0.95f)};
      draw->AddPolyline(pts, 4, ink, ImDrawFlags_None, stroke * 1.15f);
   } else if (std::strcmp(label, "Record") == 0) {
      draw->AddCircle(c, r * 0.85f, ink, 20, stroke);
      draw->AddCircleFilled(c, r * 0.40f, ink, 16);
   } else if (std::strcmp(label, "Over UI") == 0) {
      // Two stacked diamonds / layers.
      const ImVec2 top[4] = {ImVec2(c.x, c.y - r * 0.88f), ImVec2(c.x + r * 0.92f, c.y - r * 0.26f),
                             ImVec2(c.x, c.y + r * 0.34f), ImVec2(c.x - r * 0.92f, c.y - r * 0.26f)};
      draw->AddPolyline(top, 4, ink, ImDrawFlags_Closed, stroke);
      const ImVec2 bot[3] = {ImVec2(c.x - r * 0.88f, c.y + r * 0.28f), ImVec2(c.x, c.y + r * 0.86f),
                             ImVec2(c.x + r * 0.88f, c.y + r * 0.28f)};
      draw->AddPolyline(bot, 3, ink, ImDrawFlags_None, stroke);
   } else if (std::strcmp(label, "Steady") == 0) {
      // Smooth sine-wave stabilizer curve.
      const ImVec2 pts[5] = {ImVec2(c.x - r * 0.95f, c.y + r * 0.15f), ImVec2(c.x - r * 0.45f, c.y - r * 0.62f),
                             ImVec2(c.x, c.y), ImVec2(c.x + r * 0.45f, c.y + r * 0.62f),
                             ImVec2(c.x + r * 0.95f, c.y - r * 0.15f)};
      draw->AddPolyline(pts, 5, ink, ImDrawFlags_None, stroke * 1.1f);
   } else {
      // Real distances: clean linear depth-range arrow.
      draw->AddLine(ImVec2(c.x - r * 0.85f, c.y), ImVec2(c.x + r * 0.85f, c.y), ink, stroke);
      draw->AddLine(ImVec2(c.x - r * 0.85f, c.y - r * 0.50f), ImVec2(c.x - r * 0.85f, c.y + r * 0.50f), ink, stroke);
      draw->AddLine(ImVec2(c.x + r * 0.85f, c.y - r * 0.50f), ImVec2(c.x + r * 0.85f, c.y + r * 0.50f), ink, stroke);
      draw->AddCircleFilled(c, r * 0.26f, ink, 12);
   }
}

void draw_warning_triangle(ImDrawList *draw, ImVec2 c, float r, ImU32 ink, float stroke)
{
   const ImVec2 tri[3] = {ImVec2(c.x, c.y - r * 0.92f), ImVec2(c.x + r * 0.95f, c.y + r * 0.78f),
                          ImVec2(c.x - r * 0.95f, c.y + r * 0.78f)};
   draw->AddPolyline(tri, 3, ink, ImDrawFlags_Closed, stroke);
   draw->AddLine(ImVec2(c.x, c.y - r * 0.30f), ImVec2(c.x, c.y + r * 0.22f), ink, stroke * 1.05f);
   draw->AddCircleFilled(ImVec2(c.x, c.y + r * 0.48f), std::max(1.0f, stroke * 0.58f), ink, 10);
}

// Crisp BLOWOUT Material 3 toggle switch (38px x 20px):
// ON: clean solid accent track with crisp on-accent/white thumb.
// OFF: tonal raised track + subtle hairline outline + soft muted thumb.
void draw_toggle(ImDrawList *draw, ImVec2 origin, float shown, bool hovered, float dim)
{
   const float font = ImGui::GetFontSize();
   const float dp = font / 16.0f;
   const ShellSurface surface = shell_current_surface();
   const float width = font * kToggleWidthFonts;
   const float height = font * kToggleHeightFonts;
   const ImVec2 end(origin.x + width, origin.y + height);
   const float radius = corner_rounding(height * 0.5f, surface, height * 0.5f);

   const ImVec4 off_track = surface.dark
      ? with_alpha(hovered ? surface.field : surface.card_high, 0.96f * dim)
      : ImVec4(0.84f, 0.87f, 0.92f, 0.96f * dim);
   const ImVec4 on_track = with_alpha(surface.accent, dim);
   draw->AddRectFilled(origin, end, ImGui::GetColorU32(mixed(off_track, on_track, shown)), radius);

   if (shown < 0.95f) {
      const ImVec4 rim = surface.dark
         ? ImVec4(1.0f, 1.0f, 1.0f, (hovered ? 0.20f : 0.12f) * (1.0f - shown) * dim)
         : with_alpha(surface.outline, 0.34f * (1.0f - shown) * dim);
      draw->AddRect(origin, end, ImGui::GetColorU32(rim), radius, 0, 1.0f);
   }

   const float pad = 2.5f * dp;
   const float knob_r = std::max(4.5f, height * 0.5f - pad);
   const float travel = std::max(0.0f, width - height);
   const ImVec2 knob(origin.x + height * 0.5f + travel * shown, origin.y + height * 0.5f);

   if (hovered) {
      draw->AddCircleFilled(knob, height * 0.68f,
                            ImGui::GetColorU32(with_alpha(shown > 0.5f ? surface.accent : surface.text, 0.14f * dim)));
   }
   draw->AddCircleFilled(ImVec2(knob.x, knob.y + 0.8f * dp), knob_r + 0.15f * dp,
                         ImGui::GetColorU32(black(0.24f * dim)), 22);
   const ImVec4 knob_idle = surface.dark
      ? ImVec4(0.82f, 0.85f, 0.92f, hovered ? 0.95f : 0.80f)
      : ImVec4(1.0f, 1.0f, 1.0f, 0.98f);
   const ImVec4 knob_on = surface.dark ? surface.on_accent : ImVec4(1.0f, 1.0f, 1.0f, 1.0f);
   draw->AddCircleFilled(knob, knob_r, ImGui::GetColorU32(with_alpha(mixed(knob_idle, knob_on, shown), dim)), 24);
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

// Unified 6-color PrismShade palette — identical names, order, and seeds to Launcher Settings.
constexpr Swatch kSwatches[] = {
   {"Coral",  232.0f / 255.0f, 104.0f / 255.0f, 120.0f / 255.0f},
   {"Rose",   233.0f / 255.0f, 150.0f / 255.0f, 168.0f / 255.0f},
   {"Amber",  232.0f / 255.0f, 174.0f / 255.0f,  94.0f / 255.0f},
   {"Teal",    63.0f / 255.0f, 185.0f / 255.0f, 168.0f / 255.0f},
   {"Blue",   100.0f / 255.0f, 150.0f / 255.0f, 240.0f / 255.0f},
   {"Violet", 155.0f / 255.0f, 123.0f / 255.0f, 240.0f / 255.0f},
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

void shell_set_bold_font(ImFont *font)
{
   g_bold_font = font;
}

ImFont *shell_bold_font()
{
   return g_bold_font != nullptr ? g_bold_font : ImGui::GetFont();
}

void shell_set_display_font(ImFont *font)
{
   g_display_font = font;
}

ImFont *shell_display_font()
{
   return g_display_font != nullptr ? g_display_font : shell_bold_font();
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
   const ImVec4 primary_cont = material_color(role.primary_container);
   const ImVec4 tertiary = material_color(role.tertiary);
   const ImVec4 surface_base = material_color(role.surface);
   const ImVec4 surface_lowest = material_color(role.surface_container_lowest);
   const ImVec4 surface_low = material_color(role.surface_container_low);
   const ImVec4 surface_plain = material_color(role.surface_container);
   const ImVec4 surface_high = material_color(role.surface_container_high);

   surface.dark = dark;
   // BLOWOUT Material 3 surface stepping:
   // Outer canvas (`surface.content`) honors window_opacity cleanly, while floating
   // stage (`surface.pane`) and tonal cards (`surface.card`) stay crisp & high-contrast
   // so bright game HUDs never muddy text panels.
   const float shell_alpha = std::clamp(0.42f + opacity * 0.56f, 0.48f, 0.98f);
   const float stage_alpha = std::clamp(0.74f + opacity * 0.24f, 0.82f, 0.98f);
   const float card_alpha  = std::clamp(0.80f + opacity * 0.18f, 0.86f, 0.99f);
   surface.content = with_alpha(surface_lowest, shell_alpha);
   surface.wash_bottom = with_alpha(surface_lowest, shell_alpha);
   surface.glow = with_alpha(primary, dark ? 0.03f : 0.015f);
   surface.pane = with_alpha(surface_low, stage_alpha);
   surface.card = with_alpha(surface_plain, card_alpha);
   surface.card_high = with_alpha(surface_high, std::min(0.99f, card_alpha + 0.02f));
   surface.recess = with_alpha(dark ? surface_high : surface_plain, card_alpha);
   surface.outline = material_color(role.outline_variant);
   surface.text = material_color(role.on_surface);
   surface.text_secondary = material_color(role.on_surface_variant);
   surface.divider = surface.outline;
   surface.hover = with_alpha(surface.text, dark ? 0.07f : kMSStateHover);
   surface.pressed = with_alpha(surface.text, dark ? 0.12f : kMSStatePressed);
   surface.field = material_color(role.surface_container_highest);
   surface.button = material_color(role.secondary_container);
   surface.on_button = material_color(role.on_secondary_container);
   surface.accent = primary;
   surface.on_accent = material_color(role.on_primary);
   surface.accent_fill = primary;
   surface.on_accent_fill = material_color(role.on_primary);
   surface.tertiary = tertiary;
   surface.primary_container = primary_cont;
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
   return ImGui::GetFontSize() * kHeaderBarFonts;
}

float shell_header_bar_height()
{
   return ImGui::GetFontSize() * kHeaderBarFonts;
}

float shell_footer_bar_height()
{
   return ImGui::GetFontSize() * kFooterBarFonts;
}

void shell_gradient_rect(ImDrawList *draw, ImVec2 pmin, ImVec2 pmax, const ImVec4 &col_start, const ImVec4 &col_end,
                         float rounding, ImDrawFlags flags, bool diagonal)
{
   if (pmax.x <= pmin.x || pmax.y <= pmin.y) return;
   const int vtx_start = draw->VtxBuffer.Size;
   draw->AddRectFilled(pmin, pmax, IM_COL32_WHITE, rounding, flags);
   const ImVec2 g1 = diagonal ? pmax : ImVec2(pmin.x, pmax.y);
   shade_verts_gradient(draw, vtx_start, pmin, g1, col_start, col_end);
}

void shell_gradient_fill(ImDrawList *draw, ImVec2 pmin, ImVec2 pmax, const ImVec4 &base,
                         float rounding, ImDrawFlags flags, bool diagonal, float strength)
{
   const ShellSurface surface = shell_current_surface();
   ImVec4 c0, c1;
   derive_gradient_pair(base, surface.dark, strength, c0, c1);
   shell_gradient_rect(draw, pmin, pmax, c0, c1, rounding, flags, diagonal);
}

void shell_gradient_accent(ImDrawList *draw, ImVec2 pmin, ImVec2 pmax, const ImVec4 &accent,
                           float rounding, ImDrawFlags flags, float alpha)
{
   const ShellSurface surface = shell_current_surface();
   ImVec4 c0, c1;
   accent_gradient_pair(surface, accent, alpha, c0, c1);
   shell_gradient_rect(draw, pmin, pmax, c0, c1, rounding, flags, true);
}

void shell_gradient_circle(ImDrawList *draw, ImVec2 centre, float radius, const ImVec4 &base,
                           int segments, float strength)
{
   if (radius <= 0.0f) return;
   const ShellSurface surface = shell_current_surface();
   ImVec4 c0, c1;
   derive_gradient_pair(base, surface.dark, strength, c0, c1);
   const int vtx_start = draw->VtxBuffer.Size;
   draw->AddCircleFilled(centre, radius, IM_COL32_WHITE, segments);
   shade_verts_gradient(draw, vtx_start, ImVec2(centre.x - radius, centre.y - radius),
                        ImVec2(centre.x + radius, centre.y + radius), c0, c1);
}

void shell_backdrop(ImVec2 origin, ImVec2 size, float rounding)
{
   if (size.x <= 0.0f || size.y <= 0.0f) return;

   ImDrawList *draw = ImGui::GetWindowDrawList();
   const ShellSurface surface = shell_current_surface();
   const ImVec2 end(origin.x + size.x, origin.y + size.y);
   const float radius = std::clamp(rounding, 0.0f, std::min(size.x, size.y) * 0.5f);

   // Clean BLOWOUT surface-container-lowest obsidian canvas with razor-clean 1px border.
   draw->AddRectFilled(origin, end, ImGui::GetColorU32(surface.content), radius);
   const ImVec4 rim_col = surface.dark ? ImVec4(1.0f, 1.0f, 1.0f, 0.085f) : with_alpha(surface.outline, 0.30f);
   draw->AddRect(ImVec2(origin.x + 0.5f, origin.y + 0.5f), ImVec2(end.x - 0.5f, end.y - 0.5f),
                 ImGui::GetColorU32(rim_col), radius, 0, 1.0f);
}

void shell_window_shadow(ImVec2 origin, ImVec2 size)
{
   ImDrawList *draw = ImGui::GetBackgroundDrawList();
   float font = ImGui::GetFontSize();
   float reach = font * 1.45f;

   for (int step = 1; step <= kShadowSteps; step++) {
      float t = static_cast<float>(step) / static_cast<float>(kShadowSteps);
      float spread = reach * t;
      float alpha = 0.075f * (1.0f - t * 0.85f);

      draw->AddRectFilled(ImVec2(origin.x - spread, origin.y - spread * 0.35f + font * 0.45f),
                          ImVec2(origin.x + size.x + spread, origin.y + size.y + spread * 1.15f),
                          ImGui::GetColorU32(black(alpha)),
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
   sized_text(draw, ImVec2(text_x, cap_y), kCaptionScale, ImGui::GetColorU32(surface.text_secondary),
              "In-game overlay");
   draw->PopClipRect();

   ImGui::Dummy(ImVec2(width, mark));
}

void shell_eyebrow(const char *text, const ImVec4 &dot_color, const char *right_status,
                   const ImVec4 *right_dot)
{
   const float font = ImGui::GetFontSize();
   const float dp = font / 16.0f;
   const float avail_w = ImGui::GetContentRegionAvail().x;
   const ImVec2 origin = ImGui::GetCursorScreenPos();
   ImDrawList *draw = ImGui::GetWindowDrawList();
   const ShellSurface surface = shell_current_surface();

   const float px = 10.5f * dp;
   const float h = px + 6.0f * dp;
   const float cy = origin.y + h * 0.5f;

   const ImVec2 dot(origin.x + 3.5f * dp, cy);
   draw->AddCircleFilled(dot, 4.5f * dp, ImGui::GetColorU32(with_alpha(dot_color, 0.22f)));
   draw->AddCircleFilled(dot, 2.1f * dp, ImGui::GetColorU32(dot_color));

   const ImU32 text_col = ImGui::GetColorU32(surface.dark ? ImVec4(1.0f, 1.0f, 1.0f, 0.45f)
                                                          : with_alpha(surface.text_secondary, 0.85f));
   draw_tracked_text(draw, shell_bold_font(), px, ImVec2(dot.x + 8.0f * dp, cy - px * 0.50f),
                     text_col, text, 1.35f * dp);

   if (right_status != nullptr && right_status[0] != '\0') {
      const float spx = 11.5f * dp;
      const float sw = ImGui::GetFont()->CalcTextSizeA(spx, FLT_MAX, 0.0f, right_status).x;
      const ImVec4 rcol = right_dot != nullptr ? *right_dot : palette().success;
      const float rx = origin.x + avail_w - sw;
      const ImVec2 rdot(rx - 8.5f * dp, cy);
      draw->AddCircleFilled(rdot, 4.8f * dp, ImGui::GetColorU32(with_alpha(rcol, 0.26f)));
      draw->AddCircleFilled(rdot, 2.3f * dp, ImGui::GetColorU32(rcol));
      draw->AddText(ImGui::GetFont(), spx, ImVec2(rx, cy - spx * 0.52f),
                    ImGui::GetColorU32(surface.dark ? ImVec4(1.0f, 1.0f, 1.0f, 0.72f) : surface.text_secondary),
                    right_status);
   }

   ImGui::Dummy(ImVec2(avail_w, h));
}

ShellBarAction shell_header_bar(const char *title, const char *const *labels, int count, int selected,
                                const EngineStatus &status, const std::string &status_tooltip,
                                bool compact_blade)
{
   const float font = ImGui::GetFontSize();
   const float dp = font / 16.0f;
   const float width = ImGui::GetContentRegionAvail().x;
   const float height = shell_header_bar_height();
   const ImVec2 origin = ImGui::GetCursorScreenPos();
   ImDrawList *draw = ImGui::GetWindowDrawList();
   const ShellSurface surface = shell_current_surface();
   ShellBarAction action;

   ImGui::SetNextItemAllowOverlap();
   ImGui::InvisibleButton("##move_header", ImVec2(width, height));
   action.dragging = ImGui::IsItemActive() && ImGui::IsMouseDragging(ImGuiMouseButton_Left, 0.0f);

   const float pad_x = 20.0f * dp;
   const float cy = origin.y + height * 0.54f;

   // 1. Left: PrismShade icon (+ wordmark when wide).
   const float mark = 24.0f * dp;
   const float brand_x = origin.x + pad_x;
   const ImVec2 logo_c(brand_x + mark * 0.5f, cy);
   if (surface.dark) {
      draw->AddCircleFilled(logo_c, mark * 0.74f, ImGui::GetColorU32(with_alpha(surface.accent, 0.20f)), 24);
   }
   draw_logo(draw, logo_c, mark * 0.5f, surface.accent, surface.on_accent);
   float left_end = brand_x + mark;
   if (!compact_blade) {
      const float title_px = font * 0.98f;
      const float name_x = left_end + 8.0f * dp;
      bold_text(draw, ImVec2(name_x, cy - title_px * 0.52f), title_px, ImGui::GetColorU32(surface.text), title);
      left_end = name_x + bold_width(title, title_px);
   }

   // 2. Right: minimal close × button (+ slim glowing status pill in wide mode, or tiny About `i` button in compact blade).
   const float close_d = 26.0f * dp;
   const ImVec2 close_min(origin.x + width - pad_x - close_d, cy - close_d * 0.5f);
   const ImVec2 close_centre(close_min.x + close_d * 0.5f, cy);

   ImGui::SetCursorScreenPos(close_min);
   action.close = ImGui::InvisibleButton("##close_header", ImVec2(close_d, close_d), ImGuiButtonFlags_EnableNav);
   const bool close_hovered = ImGui::IsItemHovered();
   const bool close_held = ImGui::IsItemActive();
   if (close_hovered || close_held) {
      draw->AddCircleFilled(close_centre, close_d * 0.5f,
                            ImGui::GetColorU32(ImVec4(1.0f, 1.0f, 1.0f, close_held ? 0.16f : 0.09f)));
   }
   const ImU32 close_ink = ImGui::GetColorU32(close_hovered ? surface.text : with_alpha(surface.text, 0.52f));
   const float reach = 4.2f * dp;
   draw->AddLine(ImVec2(close_centre.x - reach, close_centre.y - reach),
                 ImVec2(close_centre.x + reach, close_centre.y + reach), close_ink, 1.5f * dp);
   draw->AddLine(ImVec2(close_centre.x + reach, close_centre.y - reach),
                 ImVec2(close_centre.x - reach, close_centre.y + reach), close_ink, 1.5f * dp);

   float right_edge = close_min.x - 8.0f * dp;

   // Identify if an "About" tab exists at the end so compact blade renders [Effects | Perf | Settings] + subtle ⓘ button.
   int about_index = -1;
   for (int i = 0; i < count; ++i) {
      if (std::strcmp(labels[i], "About") == 0) {
         about_index = i;
         break;
      }
   }
   const bool fold_about = compact_blade && about_index >= 0 && count > 3;

   if (fold_about) {
      const float info_d = 24.0f * dp;
      const ImVec2 imin(right_edge - info_d, cy - info_d * 0.5f);
      const ImVec2 ic(imin.x + info_d * 0.5f, cy);
      ImGui::SetCursorScreenPos(imin);
      if (ImGui::InvisibleButton("##about_btn", ImVec2(info_d, info_d), ImGuiButtonFlags_EnableNav)) {
         action.selected_tab = about_index;
      }
      const bool ihov = ImGui::IsItemHovered();
      const bool iactive = selected == about_index;
      if (ihov) ImGui::SetTooltip("About PrismShade");
      if (iactive) {
         draw->AddCircleFilled(ic, info_d * 0.5f, ImGui::GetColorU32(surface.accent));
      } else if (ihov) {
         draw->AddCircleFilled(ic, info_d * 0.5f, ImGui::GetColorU32(surface.hover));
      }
      const ImU32 iink = ImGui::GetColorU32(iactive ? surface.on_accent : (ihov ? surface.text : with_alpha(surface.text, 0.48f)));
      draw->AddCircle(ic, 6.2f * dp, iink, 20, 1.25f * dp);
      draw->AddCircleFilled(ImVec2(ic.x, ic.y - 2.6f * dp), 1.0f * dp, iink, 10);
      draw->AddLine(ImVec2(ic.x, ic.y - 0.4f * dp), ImVec2(ic.x, ic.y + 3.2f * dp), iink, 1.35f * dp);
      right_edge = imin.x - 8.0f * dp;
   } else if (!compact_blade) {
      // Wide mode: slim glowing dot + `6 active` beside close ×.
      std::string st = !status.detail.empty() ? status.detail : status.label;
      const std::size_t ef_pos = st.find(" effects on");
      if (ef_pos != std::string::npos) {
         st.replace(ef_pos, 11, " active");
      } else {
         const std::size_t one_pos = st.find(" effect on");
         if (one_pos != std::string::npos) st.replace(one_pos, 10, " active");
      }
      const float spx = 12.0f * dp;
      const float sw = ImGui::GetFont()->CalcTextSizeA(spx, FLT_MAX, 0.0f, st.c_str()).x;
      const float pill_w = 20.0f * dp + sw + 10.0f * dp;
      const float pill_h = 26.0f * dp;
      const ImVec2 st_min(right_edge - pill_w, cy - pill_h * 0.5f);
      const ImVec2 st_max(right_edge, cy + pill_h * 0.5f);
      ImGui::SetCursorScreenPos(st_min);
      ImGui::InvisibleButton("##wide_status", ImVec2(pill_w, pill_h));
      if (ImGui::IsItemHovered() && !status_tooltip.empty()) {
         ImGui::SetTooltip("%s", status_tooltip.c_str());
      }
      shell_gradient_fill(draw, st_min, st_max, surface.recess, pill_h * 0.5f, 0, false, 0.24f);
      draw->AddRect(st_min, st_max,
                    ImGui::GetColorU32(surface.dark ? ImVec4(1.0f, 1.0f, 1.0f, 0.07f) : with_alpha(surface.outline, 0.24f)),
                    pill_h * 0.5f, 0, 1.0f);
      const ImVec4 light = light_color(status.light);
      const ImVec2 dot(st_min.x + 11.0f * dp, cy);
      draw->AddCircleFilled(dot, 5.2f * dp, ImGui::GetColorU32(with_alpha(light, 0.26f)));
      draw->AddCircleFilled(dot, 2.5f * dp, ImGui::GetColorU32(light));
      draw->AddText(ImGui::GetFont(), spx, ImVec2(dot.x + 8.0f * dp, cy - spx * 0.52f),
                    ImGui::GetColorU32(surface.dark ? ImVec4(1.0f, 1.0f, 1.0f, 0.80f) : surface.text_secondary),
                    st.c_str());
      right_edge = st_min.x - 10.0f * dp;
   }

   // 3. Sleek full-pill tab bar (`Effects`, `Perf`, `Settings` [+ `About` in wide]).
   std::vector<int> shown_tabs;
   std::vector<const char *> shown_labels;
   for (int i = 0; i < count; ++i) {
      if (fold_about && i == about_index) continue;
      shown_tabs.push_back(i);
      shown_labels.push_back(labels[i]);
   }

   const int n = static_cast<int>(shown_tabs.size());
   if (n > 0) {
      const float nav_pad = 3.0f * dp;
      const float nav_h = 30.0f * dp;
      const float nav_font_px = 12.5f * dp;
      const float item_pad = compact_blade ? 10.5f * dp : 13.0f * dp;
      float nav_inner_w = 0.0f;
      std::vector<float> tab_w(static_cast<std::size_t>(n), 0.0f);
      for (int i = 0; i < n; ++i) {
         tab_w[static_cast<std::size_t>(i)] = bold_width(shown_labels[static_cast<std::size_t>(i)], nav_font_px) + item_pad * 2.0f;
         nav_inner_w += tab_w[static_cast<std::size_t>(i)];
      }
      const float nav_total_w = nav_inner_w + nav_pad * 2.0f;
      const float min_x = left_end + (compact_blade ? 10.0f * dp : 16.0f * dp);
      const float avail_w = std::max(80.0f * dp, right_edge - min_x);
      const float scale_x = nav_total_w > avail_w ? (avail_w / nav_total_w) : 1.0f;
      const float drawn_w = nav_total_w * scale_x;
      const float nav_x = min_x + std::max(0.0f, (avail_w - drawn_w) * 0.5f);

      const ImVec2 track_min(nav_x, cy - nav_h * 0.5f);
      const ImVec2 track_max(nav_x + drawn_w, cy + nav_h * 0.5f);
      const float track_r = corner_rounding(nav_h * 0.5f, surface, nav_h * 0.5f);
      const float pill_r = corner_rounding((nav_h - nav_pad * 2.0f) * 0.5f, surface, (nav_h - nav_pad * 2.0f) * 0.5f);

      shell_gradient_fill(draw, track_min, track_max, surface.recess, track_r, 0, false, 0.24f);
      draw->AddRect(track_min, track_max,
                    ImGui::GetColorU32(surface.dark ? ImVec4(1.0f, 1.0f, 1.0f, 0.075f) : with_alpha(surface.outline, 0.24f)),
                    track_r, 0, 1.0f);

      float cx = track_min.x + nav_pad * scale_x;
      ImGui::PushID("##header_nav");
      for (int i = 0; i < n; ++i) {
         const int tab_idx = shown_tabs[static_cast<std::size_t>(i)];
         const char *lbl = shown_labels[static_cast<std::size_t>(i)];
         const float tw = tab_w[static_cast<std::size_t>(i)] * scale_x;
         const ImVec2 pmin(cx, track_min.y + nav_pad);
         const ImVec2 pmax(cx + tw, track_max.y - nav_pad);

         ImGui::SetCursorScreenPos(pmin);
         ImGui::PushID(i);
         if (ImGui::InvisibleButton("##tab", ImVec2(tw, pmax.y - pmin.y), ImGuiButtonFlags_EnableNav)) {
            action.selected_tab = tab_idx;
         }
         const bool hovered = ImGui::IsItemHovered();
         const bool held = ImGui::IsItemActive();
         const float sel = transition(selected == tab_idx, 0x8123u);
         ImGui::PopID();

         if (sel > 0.002f) {
            draw_luminous_pill(draw, pmin, pmax, pill_r, surface.accent_fill, sel, surface.dark, dp);
         } else if (hovered || held) {
            draw->AddRectFilled(pmin, pmax, ImGui::GetColorU32(held ? surface.pressed : surface.hover), pill_r);
         }

         const ImVec4 idle_col = hovered ? surface.text : surface.text_secondary;
         const ImU32 ink = ImGui::GetColorU32(mixed(idle_col, surface.on_accent_fill, sel));
         const float lpx = nav_font_px * std::min(1.0f, scale_x);
         const float lw = (selected == tab_idx ? bold_width(lbl, lpx)
                                               : ImGui::GetFont()->CalcTextSizeA(lpx, FLT_MAX, 0.0f, lbl).x);
         const ImVec2 tpos(pmin.x + (tw - lw) * 0.5f, (pmin.y + pmax.y - lpx) * 0.5f);
         if (selected == tab_idx) {
            bold_text(draw, tpos, lpx, ink, lbl);
         } else {
            draw->AddText(ImGui::GetFont(), lpx, tpos, ink, lbl);
         }
         cx += tw;
      }
      ImGui::PopID();
   }

   ImGui::SetCursorScreenPos(ImVec2(origin.x, origin.y + height));
   return action;
}

ShellFooterAction shell_footer_bar(const EngineStatus &status, const char *depth_label, bool depth_ready,
                                   const char *depth_tooltip)
{
   ShellFooterAction result;
   const float font = ImGui::GetFontSize();
   const float dp = font / 16.0f;
   const float width = ImGui::GetWindowWidth();
   const float height = shell_footer_bar_height();
   const ImVec2 origin(ImGui::GetWindowPos().x, ImGui::GetWindowPos().y + ImGui::GetWindowHeight() - height);
   const ImVec2 end(origin.x + width, origin.y + height);
   ImDrawList *draw = ImGui::GetWindowDrawList();
   const ShellSurface surface = shell_current_surface();
   const float pad_x = 20.0f * dp;
   const float cy = origin.y + height * 0.5f;

   // Ultra-thin hairline above the 28px footer.
   draw->AddLine(ImVec2(origin.x + pad_x, origin.y + 0.5f), ImVec2(end.x - pad_x, origin.y + 0.5f),
                 ImGui::GetColorU32(surface.dark ? ImVec4(1.0f, 1.0f, 1.0f, 0.05f) : with_alpha(surface.outline, 0.18f)),
                 1.0f);

   // Right: live effect count (`6 effects on`).
   const float px = 11.5f * dp;
   const std::string right_text = !status.detail.empty() ? status.detail : std::string();
   float right_reserved = 0.0f;
   if (!right_text.empty()) {
      const float tw = ImGui::GetFont()->CalcTextSizeA(px, FLT_MAX, 0.0f, right_text.c_str()).x;
      const ImVec4 count_col = surface.dark ? ImVec4(1.0f, 1.0f, 1.0f, 0.45f) : surface.text_secondary;
      draw->AddText(ImGui::GetFont(), px, ImVec2(end.x - pad_x - tw, cy - px * 0.52f),
                    ImGui::GetColorU32(count_col), right_text.c_str());
      right_reserved = tw + 12.0f * dp;
   }

   // Left: `Engine on · Scene depth` (or soft amber `Engine on · No depth`).
   const float left_x = origin.x + pad_x;
   const float max_left_w = std::max(0.0f, end.x - pad_x - right_reserved - left_x);
   if (max_left_w > 40.0f * dp) {
      ImGui::SetCursorScreenPos(ImVec2(left_x, origin.y + 2.0f * dp));
      const bool clicked = ImGui::InvisibleButton("##footer_status", ImVec2(max_left_w, height - 4.0f * dp));
      if (clicked && !depth_ready) {
         result.open_depth_help = true;
      }
      const bool hovered = ImGui::IsItemHovered();
      if (hovered && depth_tooltip != nullptr && depth_tooltip[0] != '\0') {
         ImGui::SetTooltip("%s", depth_tooltip);
      }

      const ImVec4 amber = surface.dark ? ImVec4(0.949f, 0.761f, 0.361f, 0.92f) : ImVec4(0.68f, 0.42f, 0.0f, 1.0f);
      const ImVec4 dot_col = depth_ready ? palette().success : amber;
      const ImVec2 dot(left_x + 3.5f * dp, cy);
      draw->AddCircleFilled(dot, 4.4f * dp, ImGui::GetColorU32(with_alpha(dot_col, 0.24f)));
      draw->AddCircleFilled(dot, 2.1f * dp, ImGui::GetColorU32(dot_col));

      std::string summary = !status.label.empty() ? status.label : std::string("Engine on");
      if (depth_label != nullptr && depth_label[0] != '\0') {
         summary += "  \xC2\xB7  ";
         summary += depth_label;
      }
      const ImVec4 text_col = !depth_ready
         ? (hovered ? surface.text : amber)
         : (surface.dark ? ImVec4(1.0f, 1.0f, 1.0f, hovered ? 0.78f : 0.46f) : surface.text_secondary);
      draw->PushClipRect(ImVec2(dot.x + 8.0f * dp, origin.y), ImVec2(left_x + max_left_w, end.y), true);
      draw->AddText(ImGui::GetFont(), px, ImVec2(dot.x + 8.0f * dp, cy - px * 0.52f),
                    ImGui::GetColorU32(text_col), summary.c_str());
      draw->PopClipRect();
   }

   return result;
}

void shell_brand_clean()
{
   const float dp = ImGui::GetFontSize() / 16.0f;
   const float width = ImGui::GetContentRegionAvail().x;
   const float mark = 34.0f * dp;
   const ImVec2 origin = ImGui::GetCursorScreenPos();
   ImDrawList *draw = ImGui::GetWindowDrawList();
   const ShellSurface surface = shell_current_surface();

   const ImVec2 centre(origin.x + width * 0.5f, origin.y + mark * 0.5f);
   draw_logo(draw, centre, mark * 0.5f, surface.accent, surface.on_accent);
   ImGui::Dummy(ImVec2(width, mark + 6.0f * dp));
}

bool shell_close_button_overlay(ImVec2 top_right_origin)
{
   const float dp = ImGui::GetFontSize() / 16.0f;
   const float d = 28.0f * dp;
   const ImVec2 bmin(top_right_origin.x - d, top_right_origin.y);
   const ImVec2 c(bmin.x + d * 0.5f, bmin.y + d * 0.5f);
   const ImVec2 prev = ImGui::GetCursorScreenPos();
   ImGui::SetCursorScreenPos(bmin);
   const bool clicked = ImGui::InvisibleButton("##pane_close", ImVec2(d, d), ImGuiButtonFlags_EnableNav);
   const bool hovered = ImGui::IsItemHovered();
   const bool held = ImGui::IsItemActive();
   ImGui::SetCursorScreenPos(prev);

   ImDrawList *draw = ImGui::GetWindowDrawList();
   const ShellSurface surface = shell_current_surface();
   if (hovered || held) {
      shell_gradient_circle(draw, c, d * 0.5f, with_alpha(surface.error, held ? 0.34f : 0.22f), 24, 0.28f);
   } else {
      shell_gradient_circle(draw, c, d * 0.5f, with_alpha(surface.button, 0.72f), 24, 0.30f);
   }
   const ImU32 ink = ImGui::GetColorU32(hovered ? surface.error : surface.text_secondary);
   const float r = 4.4f * dp;
   draw->AddLine(ImVec2(c.x - r, c.y - r), ImVec2(c.x + r, c.y + r), ink, 1.6f * dp);
   draw->AddLine(ImVec2(c.x + r, c.y - r), ImVec2(c.x - r, c.y + r), ink, 1.6f * dp);
   return clicked;
}

void shell_status_card(const EngineStatus &status, const char *depth_label, bool depth_ready,
                       const char *depth_tooltip, bool *clicked_depth)
{
   const float dp = ImGui::GetFontSize() / 16.0f;
   const float avail = std::max(ImGui::GetContentRegionAvail().x, 36.0f * dp);
   const float btn = 36.0f * dp;
   const ImVec2 origin = ImGui::GetCursorScreenPos();
   const ImVec2 centre(origin.x + avail * 0.5f, origin.y + btn * 0.5f);
   const ShellSurface surface = shell_current_surface();
   ImDrawList *draw = ImGui::GetWindowDrawList();

   ImGui::SetCursorScreenPos(ImVec2(centre.x - btn * 0.5f, origin.y));
   const bool pressed = ImGui::InvisibleButton("##rail_status_card", ImVec2(btn, btn), ImGuiButtonFlags_EnableNav);
   const bool hovered = ImGui::IsItemHovered();
   if (pressed && !depth_ready && clicked_depth != nullptr) {
      *clicked_depth = true;
   }
   if (hovered) {
      std::string tip = !status.detail.empty() ? ("PrismShade — " + status.detail) : ("PrismShade — " + status.label);
      if (depth_label != nullptr && depth_label[0] != '\0') {
         tip += "\n";
         tip += depth_label;
      }
      if (depth_tooltip != nullptr && depth_tooltip[0] != '\0') {
         tip += "\n";
         tip += depth_tooltip;
      }
      ImGui::SetTooltip("%s", tip.c_str());
   }

   const ImVec4 dot_col = !depth_ready ? palette().warning : light_color(status.light);
   const ImVec4 bg = hovered ? surface.card_high : surface.card;
   draw->AddCircleFilled(centre, btn * 0.46f, ImGui::GetColorU32(bg), 28);
   draw->AddCircle(centre, btn * 0.46f,
                   ImGui::GetColorU32(!depth_ready ? with_alpha(palette().warning, 0.55f)
                                                   : (surface.dark ? ImVec4(1.0f, 1.0f, 1.0f, 0.09f)
                                                                   : with_alpha(surface.outline, 0.28f))),
                   28, 1.0f);
   draw->AddCircleFilled(centre, 7.2f * dp, ImGui::GetColorU32(with_alpha(dot_col, 0.22f)), 20);
   draw->AddCircleFilled(centre, 3.6f * dp, ImGui::GetColorU32(dot_col), 16);

   ImGui::SetCursorScreenPos(ImVec2(origin.x, origin.y + btn));
   ImGui::Dummy(ImVec2(avail, 0.0f));
}

void shell_splitter_bar()
{
   const float dp = ImGui::GetFontSize() / 16.0f;
   const float avail = ImGui::GetContentRegionAvail().x;
   const ImVec2 origin = ImGui::GetCursorScreenPos();
   const float h = 10.0f * dp;
   const ShellSurface surface = shell_current_surface();
   ImDrawList *draw = ImGui::GetWindowDrawList();
   const float cy = origin.y + h * 0.5f;
   const float thick = 3.5f * dp;
   const ImVec4 s0 = with_alpha(surface.accent, surface.dark ? 0.44f : 0.36f);
   const ImVec4 s1 = with_alpha(surface.tertiary, surface.dark ? 0.38f : 0.30f);
   const int vtx_start = draw->VtxBuffer.Size;
   draw->AddRectFilled(ImVec2(origin.x, cy - thick * 0.5f), ImVec2(origin.x + avail, cy + thick * 0.5f),
                       IM_COL32_WHITE, thick * 0.5f);
   shade_verts_gradient(draw, vtx_start, ImVec2(origin.x, cy), ImVec2(origin.x + avail, cy), s0, s1);
   ImGui::Dummy(ImVec2(avail, h));
}

float shell_tonal_pill_width(const char *label, bool record_dot)
{
   const float dp = ImGui::GetFontSize() / 16.0f;
   const float px = 12.4f * dp;
   const float dot_w = record_dot ? 14.0f * dp : 0.0f;
   return 13.0f * dp + dot_w + bold_width(label, px) + 13.0f * dp;
}

bool shell_tonal_pill_button(const char *id, const char *label, bool active, float explicit_width,
                             bool danger_tone, bool record_dot)
{
   const float dp = ImGui::GetFontSize() / 16.0f;
   const float h = 29.0f * dp;
   const float w = explicit_width > 0.0f ? explicit_width : shell_tonal_pill_width(label, record_dot);
   const ImVec2 origin = ImGui::GetCursorScreenPos();
   ImGui::PushID(id);
   const bool pressed = ImGui::InvisibleButton("##tonal_pill", ImVec2(w, h), ImGuiButtonFlags_EnableNav);
   const bool hovered = ImGui::IsItemHovered();
   const bool held = ImGui::IsItemActive();
   ImGui::PopID();

   const float shown = toggle_progress(active);
   const ShellSurface surface = shell_current_surface();
   ImDrawList *draw = ImGui::GetWindowDrawList();
   const ImVec2 end(origin.x + w, origin.y + h);
   const float r = corner_rounding(11.0f * dp, surface, h * 0.5f);

   const ImVec4 active_bg = danger_tone ? surface.error : surface.accent;
   const ImVec4 active_ink = danger_tone ? ImVec4(0.14f, 0.03f, 0.04f, 1.0f) : surface.on_accent;
   ImVec4 idle_bg = surface.dark
      ? with_alpha(surface.recess, 0.90f)
      : with_alpha(surface.card_high, 0.96f);
   if (record_dot) {
      idle_bg = mixed(idle_bg, with_alpha(surface.error, idle_bg.w), surface.dark ? 0.16f : 0.12f);
   }

   ImVec4 idle0, idle1, act0, act1;
   derive_gradient_pair(idle_bg, surface.dark, 0.16f, idle0, idle1);
   accent_gradient_pair(surface, active_bg, 1.0f, act0, act1);
   shell_gradient_rect(draw, origin, end, mixed(idle0, act0, shown), mixed(idle1, act1, shown), r, 0, true);

   const ImVec4 idle_border = record_dot
      ? with_alpha(surface.error, hovered ? 0.72f : 0.44f)
      : (surface.dark ? ImVec4(1.0f, 1.0f, 1.0f, hovered ? 0.16f : 0.09f)
                      : with_alpha(surface.outline, hovered ? 0.42f : 0.24f));
   const ImVec4 on_border = with_alpha(active_bg, 0.65f);
   draw->AddRect(origin, end, ImGui::GetColorU32(mixed(idle_border, on_border, shown)), r, 0, 1.0f);

   if (hovered || held) {
      draw->AddRectFilled(origin, end,
                          ImGui::GetColorU32(with_alpha(surface.text, held ? 0.12f : 0.06f)), r);
   }

   const float px = 12.2f * dp;
   const float lw = (shown > 0.5f || record_dot) ? bold_width(label, px)
                                                 : ImGui::GetFont()->CalcTextSizeA(px, FLT_MAX, 0.0f, label).x;
   const float dot_w = record_dot ? 13.0f * dp : 0.0f;
   const float content_w = dot_w + lw;
   const float start_x = origin.x + std::max(8.0f * dp, (w - content_w) * 0.5f);
   const float cy = origin.y + h * 0.5f;

   if (record_dot) {
      const ImVec2 dc(start_x + 4.0f * dp, cy);
      if (active) {
         const float pulse = surface.animations_enabled
            ? 0.5f + 0.5f * std::sin(static_cast<float>(ImGui::GetTime()) * 5.0f) : 0.6f;
         draw->AddCircleFilled(dc, (5.5f + 1.5f * pulse) * dp, ImGui::GetColorU32(with_alpha(active_ink, 0.25f)));
         draw->AddCircleFilled(dc, 3.6f * dp, ImGui::GetColorU32(active_ink));
      } else {
         draw->AddCircleFilled(dc, 5.2f * dp, ImGui::GetColorU32(with_alpha(surface.error, 0.22f)), 16);
         draw->AddCircleFilled(dc, 3.3f * dp, ImGui::GetColorU32(with_alpha(surface.error, 0.96f)), 14);
      }
   }

   const ImVec4 idle_text = record_dot ? surface.text : (hovered ? surface.text : surface.text_secondary);
   const ImU32 ink = ImGui::GetColorU32(mixed(idle_text, active_ink, shown));
   const ImVec2 pos(start_x + dot_w, cy - px * 0.52f);
   draw->PushClipRect(ImVec2(origin.x + 4.0f * dp, origin.y), ImVec2(end.x - 4.0f * dp, end.y), true);
   if (shown > 0.5f || record_dot) {
      bold_text(draw, pos, px, ink, label);
   } else {
      draw->AddText(ImGui::GetFont(), px, pos, ink, label);
   }
   draw->PopClipRect();
   return pressed;
}

void shell_pane_begin()
{
   const float font = ImGui::GetFontSize();
   const float dp = font / 16.0f;
   const float width = shell_pane_width();
   const ImVec2 window = ImGui::GetWindowPos();

   // Quiet BLOWOUT icon rail sitting directly on the obsidian canvas (no heavy sidebar box).
   shell_grain(ImVec2(window.x, window.y), ImVec2(width, ImGui::GetWindowHeight()));

   ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(8.0f * dp, 16.0f * dp));
   ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(4.0f * dp, 4.0f * dp));
   ImGui::BeginChild("##pane", ImVec2(width, 0.0f), ImGuiChildFlags_AlwaysUseWindowPadding,
                     ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);
   ImGui::PopStyleVar(2);
}

bool shell_nav_item(const char *label, bool selected)
{
   const float font = ImGui::GetFontSize(), dp = font / 16.0f;
   const float width = ImGui::GetContentRegionAvail().x;
   const float height = font * kNavItemFonts;
   const float btn = std::min(width, 40.0f * dp);
   const ImVec2 origin = ImGui::GetCursorScreenPos();
   const ImVec2 centre(origin.x + width * 0.5f, origin.y + height * 0.5f);
   const ImVec2 pill(centre.x - btn * 0.5f, centre.y - btn * 0.5f);
   const ImVec2 end(centre.x + btn * 0.5f, centre.y + btn * 0.5f);

   ImGui::SetCursorScreenPos(pill);
   ImGui::PushID(label);
   const bool pressed = ImGui::InvisibleButton("##nav", ImVec2(btn, btn), ImGuiButtonFlags_EnableNav);
   const bool hovered = ImGui::IsItemHovered(), held = ImGui::IsItemActive();
   const float selection = transition(selected, 0x7731u);
   if (hovered) {
      ImGui::SetTooltip("%s", label);
   }
   ImGui::PopID();

   const ShellSurface surface = shell_current_surface();
   ImDrawList *draw = ImGui::GetWindowDrawList();
   const float pill_round = corner_rounding(btn * 0.5f, surface, btn * 0.5f);

   if (selection > 0.001f) {
      const ImVec4 active_bg = surface.dark
         ? with_alpha(mixed(surface.card_high, surface.accent, 0.24f), selection)
         : with_alpha(surface.button, selection);
      draw->AddRectFilled(pill, end, ImGui::GetColorU32(active_bg), pill_round);
      draw->AddRect(pill, end, ImGui::GetColorU32(with_alpha(surface.accent, 0.35f * selection)), pill_round, 0, 1.0f);
   }
   if (hovered || held) {
      draw->AddRectFilled(pill, end, ImGui::GetColorU32(held ? surface.pressed : surface.hover), pill_round);
   }

   const ImVec4 idle = hovered ? surface.text : surface.text_secondary;
   const ImVec4 active_ink = surface.dark ? surface.accent : surface.on_button;
   const ImU32 ink = ImGui::GetColorU32(mixed(idle, active_ink, selection));
   draw_nav_icon(draw, label, centre, 8.6f * dp, ink, 1.7f * dp);

   ImGui::SetCursorScreenPos(ImVec2(origin.x, origin.y + height));
   ImGui::Dummy(ImVec2(width, 0.0f));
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
   const float inset = font * 0.9f;
   const float start_x = origin.x + inset;
   const float usable = std::max(1.0f, total - inset * 2.0f);
   const float width = usable / static_cast<float>(std::max(1, count));
   const float track_round = corner_rounding((height - 6.0f) * 0.5f, surface, (height - 6.0f) * 0.5f);

   draw->AddRectFilled(ImVec2(start_x, origin.y + 3.0f), ImVec2(start_x + usable, origin.y + height - 3.0f),
                       ImGui::GetColorU32(surface.recess), track_round);
   draw->AddRect(ImVec2(start_x, origin.y + 3.0f), ImVec2(start_x + usable, origin.y + height - 3.0f),
                 ImGui::GetColorU32(with_alpha(surface.dark ? ImVec4(1.0f, 1.0f, 1.0f, 1.0f) : surface.outline,
                                               surface.dark ? 0.06f : 0.22f)), track_round, 0, 1.0f);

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
      const ImVec2 pill_min(x + 3.0f, origin.y + 5.5f);
      const ImVec2 pill_max(x + width - 3.0f, origin.y + height - 5.5f);
      const float pill_round = corner_rounding((pill_max.y - pill_min.y) * 0.5f, surface, (pill_max.y - pill_min.y) * 0.5f);

      if (active) {
         draw_luminous_pill(draw, pill_min, pill_max, pill_round, surface.accent_fill, 1.0f, surface.dark, font / 16.0f);
      } else if (hovered || held) {
         draw->AddRectFilled(pill_min, pill_max, ImGui::GetColorU32(held ? surface.pressed : surface.hover), pill_round);
      }

      const float available = std::max(1.0f, width - 10.0f);
      const float scale = std::min(0.88f, available / std::max(1.0f, ImGui::CalcTextSize(labels[index]).x));
      const float px = font * scale;
      const float text_width = active ? bold_width(labels[index], px)
                                      : ImGui::GetFont()->CalcTextSizeA(px, FLT_MAX, 0.0f, labels[index]).x;
      const ImVec2 pos(x + (width - text_width) * 0.5f, origin.y + (height - px) * 0.5f);
      const ImU32 ink = ImGui::GetColorU32(active ? surface.on_accent_fill : (hovered ? surface.text : surface.text_secondary));
      if (active) {
         bold_text(draw, pos, px, ink, labels[index]);
      } else {
         draw->AddText(ImGui::GetFont(), px, pos, ink, labels[index]);
      }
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
   shell_gradient_fill(draw, origin, end, surface.card_high, rounding, 0, true, 0.24f);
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
   shell_gradient_fill(draw, origin, end, base, radius, 0, true, 0.26f);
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
   const float font = ImGui::GetFontSize();
   const float avail_w = std::max(ImGui::GetContentRegionAvail().x, 1.0f);
   const ImVec2 origin = ImGui::GetCursorScreenPos();
   ImDrawList *draw = ImGui::GetWindowDrawList();
   const ShellSurface surface = shell_current_surface();
   const float title_px = font * 1.48f;

   draw->PushClipRect(origin, ImVec2(origin.x + avail_w, origin.y + title_px + font * 0.25f), true);
   display_text(draw, origin, title_px, ImGui::GetColorU32(surface.text), title);
   draw->PopClipRect();
   ImGui::Dummy(ImVec2(avail_w, title_px + font * 0.16f));
}

void shell_section(const char *title)
{
   const float font = ImGui::GetFontSize();
   const float avail_w = std::max(ImGui::GetContentRegionAvail().x, 1.0f);
   const ImVec2 origin = ImGui::GetCursorScreenPos();
   ImDrawList *draw = ImGui::GetWindowDrawList();
   const ShellSurface surface = shell_current_surface();
   const float px = font * 0.90f;

   draw->PushClipRect(origin, ImVec2(origin.x + avail_w, origin.y + px + font * 0.34f), true);
   bold_text(draw, origin, px, ImGui::GetColorU32(surface.accent), title);
   draw->PopClipRect();
   ImGui::Dummy(ImVec2(avail_w, px + font * 0.34f));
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

   // One clean 1px hairline border — no bright top specular bar and no per-card snow rim.
   const ImVec4 border_col = surface.dark ? ImVec4(1.0f, 1.0f, 1.0f, 0.08f) : with_alpha(surface.outline, 0.24f);
   const float card_r = corner_rounding(base_radius * dp, surface, font * 1.4f);
   ImGui::PushStyleColor(ImGuiCol_ChildBg, surface.card);
   ImGui::PushStyleColor(ImGuiCol_Border, border_col);
   ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, card_r);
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
                         const char *tooltip, bool dismissible)
{
   float font = ImGui::GetFontSize();
   float dp = font / 16.0f;
   float width = std::max(ImGui::GetContentRegionAvail().x, font * 4.0f);
   float height = shell_banner_height();
   ImVec2 origin = ImGui::GetCursorScreenPos();
   ImDrawList *draw = ImGui::GetWindowDrawList();
   ShellSurface surface = shell_current_surface();
   const float padding_x = font * 0.6f;
   const float action_height = font * 1.55f;
   const bool has_tooltip = tooltip != nullptr && tooltip[0] != '\0';

   ImGui::PushID(id);

   const float close_d = dismissible ? font * 1.35f : 0.0f;
   const float close_gap = dismissible ? font * 0.3f : 0.0f;
   float action_width = 0.0f;
   if (action_label != nullptr && action_label[0] != '\0') {
      action_width = ImGui::CalcTextSize(action_label).x + font * 1.0f;
      action_width = std::min(action_width, std::max(font * 3.0f, width - padding_x * 2.0f - font * 2.5f - close_d));
   }

   const ImVec2 end(origin.x + width, origin.y + height);
   const float rounding = corner_rounding(11.0f * dp, surface, height * 0.5f);
   const ImVec4 fill = mixed(surface.card, tone, 0.09f);

   shell_gradient_fill(draw, origin, end, fill, rounding, 0, true, 0.18f);
   draw->AddRect(origin, end, ImGui::GetColorU32(with_alpha(tone, 0.30f)), rounding, 0, 1.0f);

   float pulse = 0.5f;
   if (pulsing && surface.animations_enabled) {
      pulse = 0.5f + 0.5f * std::sin(static_cast<float>(ImGui::GetTime()) * 4.2f);
   }
   const ImVec2 dot(origin.x + padding_x + 6.0f * dp, origin.y + height * 0.5f);
   draw->AddCircleFilled(dot, (7.0f + 2.5f * pulse) * dp, ImGui::GetColorU32(with_alpha(tone, 0.15f + 0.07f * pulse)));
   draw->AddCircleFilled(dot, 3.2f * dp, ImGui::GetColorU32(tone));

   float right_edge = origin.x + width - padding_x;
   ShellBanner result;

   if (dismissible) {
      const ImVec2 cmin(right_edge - close_d, origin.y + (height - close_d) * 0.5f);
      const ImVec2 cc(cmin.x + close_d * 0.5f, origin.y + height * 0.5f);
      ImGui::SetCursorScreenPos(cmin);
      result.dismissed = ImGui::InvisibleButton("##dismiss", ImVec2(close_d, close_d), ImGuiButtonFlags_EnableNav);
      const bool chov = ImGui::IsItemHovered();
      if (chov) {
         draw->AddCircleFilled(cc, close_d * 0.48f, ImGui::GetColorU32(surface.hover));
         ImGui::SetTooltip("Dismiss");
      }
      const float r = 3.2f * dp;
      const ImU32 cink = ImGui::GetColorU32(chov ? surface.text : surface.text_secondary);
      draw->AddLine(ImVec2(cc.x - r, cc.y - r), ImVec2(cc.x + r, cc.y + r), cink, 1.3f * dp);
      draw->AddLine(ImVec2(cc.x + r, cc.y - r), ImVec2(cc.x - r, cc.y + r), cink, 1.3f * dp);
      right_edge = cmin.x - close_gap;
   }

   ImVec2 action_min(right_edge, origin.y);
   if (action_width > 0.0f) {
      action_min = ImVec2(right_edge - action_width, origin.y + (height - action_height) * 0.5f);
      const ImVec2 action_max(action_min.x + action_width, action_min.y + action_height);
      const float action_rounding = corner_rounding(action_height * 0.5f, surface, action_height * 0.5f);

      ImGui::SetCursorScreenPos(action_min);
      bool pressed = ImGui::InvisibleButton("##action", ImVec2(action_width, action_height), ImGuiButtonFlags_EnableNav);
      bool hovered = ImGui::IsItemHovered();
      bool held = ImGui::IsItemActive();

      shell_gradient_fill(draw, action_min, action_max, surface.button, action_rounding, 0, true, 0.24f);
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
      right_edge = action_min.x - font * 0.45f;
   }

   const float text_left = dot.x + 12.0f * dp;
   if (right_edge - text_left > font * 2.5f) {
      draw->PushClipRect(ImVec2(text_left, origin.y), ImVec2(right_edge, origin.y + height), true);
      draw->AddText(ImVec2(text_left, origin.y + (height - font) * 0.5f), ImGui::GetColorU32(surface.text), text);
      draw->PopClipRect();
   }

   const ImVec2 hover_min(origin.x, origin.y);
   const ImVec2 hover_max(right_edge, origin.y + height);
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
   const float font = ImGui::GetFontSize();
   const float px = font * 0.82f;
   const float lw = bold_width(label, px);
   return font * 0.72f + font * 0.85f + lw + font * 0.75f;
}

float shell_switch_chip_height()
{
   return ImGui::GetFontSize() * 1.98f;
}

// Distinct, independent full-pill frosted glass chip with a crisp vector icon
// and subtle accent tint/border when active (never looks like a connected radio bar).
bool shell_switch_chip(const char *id, const char *label, bool *value, float explicit_width)
{
   const float font = ImGui::GetFontSize();
   const float dp = font / 16.0f;
   const float width = explicit_width > 0.0f ? explicit_width : shell_switch_chip_width(label);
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
   const ShellSurface surface = shell_current_surface();
   const ImVec2 end(origin.x + width, origin.y + height);
   const float rounding = corner_rounding(height * 0.5f, surface, height * 0.5f);

   const bool is_record = std::strcmp(label, "Record") == 0;
   const ImVec4 active_tone = is_record ? surface.error : surface.accent;

   const ImVec4 idle_fill = surface.dark
      ? ImVec4(0.085f, 0.098f, 0.138f, 0.62f * surface.content.w)
      : with_alpha(surface.card, 0.90f);
   const ImVec4 on_fill = surface.dark
      ? mixed(ImVec4(0.085f, 0.098f, 0.138f, 0.78f * surface.content.w), with_alpha(active_tone, 0.90f), 0.22f)
      : mixed(surface.card, active_tone, 0.15f);
   shell_gradient_fill(draw, origin, end, mixed(idle_fill, on_fill, shown), rounding, 0, true, 0.26f);
   if (hovered || held) {
      draw->AddRectFilled(origin, end,
                          ImGui::GetColorU32(with_alpha(surface.text, held ? 0.13f : 0.065f)), rounding);
   }

   const ImVec4 idle_border = surface.dark
      ? ImVec4(1.0f, 1.0f, 1.0f, hovered ? 0.18f : 0.09f)
      : with_alpha(surface.outline, hovered ? 0.45f : 0.24f);
   const ImVec4 on_border = with_alpha(active_tone, surface.dark ? 0.52f : 0.55f);
   draw->AddRect(origin, end, ImGui::GetColorU32(mixed(idle_border, on_border, shown)), rounding, 0, 1.0f);

   const float cy = origin.y + height * 0.5f;
   const float px = font * 0.82f;
   const float lw = shown > 0.5f ? bold_width(label, px)
                                 : ImGui::GetFont()->CalcTextSizeA(px, FLT_MAX, 0.0f, label).x;
   const float icon_r = font * 0.30f;
   const float icon_gap = font * 0.42f;
   const float content_w = icon_r * 2.0f + icon_gap + lw;
   const float start_x = origin.x + std::max(font * 0.55f, (width - content_w) * 0.5f);

   const ImVec4 idle_icon = hovered ? surface.text : with_alpha(surface.text_secondary, 0.78f);
   const ImVec4 icon_col = mixed(idle_icon, active_tone, shown);
   draw_chip_icon(draw, label, ImVec2(start_x + icon_r, cy), icon_r,
                  ImGui::GetColorU32(icon_col), std::max(1.3f, 1.35f * dp));

   const ImVec4 idle_text = hovered ? surface.text : with_alpha(surface.text_secondary, 0.86f);
   const ImVec4 on_text = surface.dark ? surface.text : active_tone;
   const ImVec4 ink_col = mixed(idle_text, on_text, shown);
   const ImVec2 text_pos(start_x + icon_r * 2.0f + icon_gap, cy - px * 0.52f);
   draw->PushClipRect(ImVec2(text_pos.x, origin.y), ImVec2(end.x - font * 0.35f, end.y), true);
   if (shown > 0.5f) {
      bold_text(draw, text_pos, px, ImGui::GetColorU32(ink_col), label);
   } else {
      draw->AddText(ImGui::GetFont(), px, text_pos, ImGui::GetColorU32(ink_col), label);
   }
   draw->PopClipRect();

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
                    bool *removed, bool force_collapse, bool depth_warning, float explicit_width,
                    bool master_detail, bool selected, bool *clicked_select)
{
   float font = ImGui::GetFontSize();
   float dp = font / 16.0f;
   float width = explicit_width > 0.0f ? explicit_width : ImGui::GetContentRegionAvail().x;
   float height = shell_list_row_height();
   ImVec2 toggle = shell_toggle_size();
   float toggle_zone = toggle.x + font * 0.85f;
   bool can_remove = removed != nullptr && listed;
   float remove_zone = can_remove ? font * 1.35f : 0.0f;
   float warn_zone = depth_warning ? font * 1.35f : 0.0f;
   ImVec2 origin = ImGui::GetCursorScreenPos();
   ImVec2 end = ImVec2(origin.x + width, origin.y + height);
   ImDrawList *draw = ImGui::GetWindowDrawList();
   ShellSurface surface = shell_current_surface();
   float dim = listed ? 1.0f : 0.72f;

   // Toggle switch on right edge.
   ImGui::SetCursorScreenPos(ImVec2(origin.x + width - toggle_zone, origin.y));
   bool flipped = ImGui::InvisibleButton("##on", ImVec2(toggle_zone, height), ImGuiButtonFlags_EnableNav);
   if (flipped) {
      *enabled = !*enabled;
   }
   bool toggle_hovered = ImGui::IsItemHovered();
   float shown = toggle_progress(*enabled);
   ImGui::SetItemTooltip(*enabled ? "Turn off" : "Turn on");

   bool warn_hovered = false;
   if (depth_warning) {
      ImGui::SetCursorScreenPos(ImVec2(origin.x + width - toggle_zone - warn_zone, origin.y));
      ImGui::InvisibleButton("##depth_warn", ImVec2(warn_zone, height));
      warn_hovered = ImGui::IsItemHovered();
      if (warn_hovered) {
         ImGui::SetTooltip("Depth unavailable — this effect requires scene depth and won't be visible right now.");
      }
   }

   bool remove_hovered = false;
   bool remove_pressed = false;
   if (can_remove) {
      ImGui::SetCursorScreenPos(ImVec2(origin.x + width - toggle_zone - warn_zone - remove_zone, origin.y));
      remove_pressed = ImGui::InvisibleButton("##remove", ImVec2(remove_zone, height), ImGuiButtonFlags_EnableNav);
      remove_hovered = ImGui::IsItemHovered();
      if (remove_pressed) {
         *removed = true;
      }
      ImGui::SetItemTooltip("Remove from preset");
   }

   // Expander slot (only used in narrow blade; in Master-Detail wide mode clicking anywhere selects for Inspector).
   ImGuiID expanded = ImGui::GetID("##expanded");
   bool open = (master_detail || force_collapse) ? false : ImGui::GetStateStorage()->GetBool(expanded);
   if (force_collapse) {
      ImGui::GetStateStorage()->SetBool(expanded, false);
   }
   float arrow = master_detail ? 0.0f : font * 1.25f;
   float chevron_size = font * 0.44f;
   bool arrow_hovered = false;
   bool arrow_pressed = false;
   if (!master_detail) {
      ImGui::SetCursorScreenPos(origin);
      arrow_pressed = ImGui::InvisibleButton("##expand", ImVec2(arrow, height), ImGuiButtonFlags_EnableNav);
      if (arrow_pressed) {
         open = !open;
         ImGui::GetStateStorage()->SetBool(expanded, open);
      }
      arrow_hovered = ImGui::IsItemHovered();
   }
   float turn = transition(open, 0x6b21u);

   // Row name hit target (left as last item so drag-and-drop & right-click attach to the row).
   float name_x = origin.x + arrow;
   float right_controls = toggle_zone + warn_zone + remove_zone;
   float name_width = std::max(font * 2.0f, width - right_controls - (name_x - origin.x));
   ImGui::SetCursorScreenPos(ImVec2(name_x, origin.y));
   if (ImGui::InvisibleButton("##settings", ImVec2(name_width, height), ImGuiButtonFlags_EnableNav)) {
      if (master_detail) {
         if (clicked_select != nullptr) *clicked_select = true;
      } else {
         open = !open;
         ImGui::GetStateStorage()->SetBool(expanded, open);
      }
   }

   bool name_hovered = ImGui::IsItemHovered();
   bool row_hovered = name_hovered || toggle_hovered || arrow_hovered || remove_hovered || warn_hovered;

   // Clean selection highlight + left accent bar in the Effect Chain list.
   if (master_detail && selected) {
      const float r = corner_rounding(10.0f * dp, surface, height * 0.5f);
      const ImVec4 sel0 = with_alpha(mixed(surface.button, surface.accent, surface.dark ? 0.20f : 0.16f), surface.dark ? 0.72f : 0.65f);
      const ImVec4 sel1 = with_alpha(darker(surface.button, surface.dark ? 0.24f : 0.10f), surface.dark ? 0.44f : 0.38f);
      shell_gradient_rect(draw, ImVec2(origin.x + 2.0f, origin.y + 1.5f), ImVec2(end.x - 2.0f, end.y - 1.5f),
                          sel0, sel1, r, 0, true);
      const float bar_h = height * 0.46f;
      draw->AddRectFilled(ImVec2(origin.x + 3.0f, origin.y + (height - bar_h) * 0.5f),
                          ImVec2(origin.x + 5.5f * dp, origin.y + (height + bar_h) * 0.5f),
                          ImGui::GetColorU32(surface.accent), 2.0f * dp);
   }

   float hover_amount = transition(row_hovered, 0x1953u);
   if (hover_amount > 0.001f) {
      const float r = corner_rounding(10.0f * dp, surface, height * 0.5f);
      draw->AddRectFilled(ImVec2(origin.x + 2.0f, origin.y + 1.5f), ImVec2(end.x - 2.0f, end.y - 1.5f),
                          ImGui::GetColorU32(with_alpha(surface.text, 0.055f * hover_amount)), r);
   }

   // Subtle hairline separator between rows.
   draw->AddLine(ImVec2(origin.x + 10.0f * dp, end.y - 0.5f), ImVec2(end.x - 10.0f * dp, end.y - 0.5f),
                 ImGui::GetColorU32(surface.dark ? ImVec4(1.0f, 1.0f, 1.0f, 0.045f) : with_alpha(surface.outline, 0.16f)),
                 1.0f);

   // Expander chevron (narrow mode only).
   float middle = origin.y + height * 0.5f;
   if (!master_detail) {
      const ImVec2 chevron_origin(origin.x + arrow * 0.42f, middle);
      const float angle = turn * kPi * 0.5f;
      const float cosine = std::cos(angle), sine = std::sin(angle);
      ImVec2 raw[3] = {ImVec2(-chevron_size * 0.38f, -chevron_size * 0.62f), ImVec2(chevron_size * 0.38f, 0.0f),
                       ImVec2(-chevron_size * 0.38f, chevron_size * 0.62f)};
      ImVec2 points[3];
      for (int index = 0; index < 3; index++) {
         points[index] = ImVec2(chevron_origin.x + raw[index].x * cosine - raw[index].y * sine,
                                chevron_origin.y + raw[index].x * sine + raw[index].y * cosine);
      }
      const ImVec4 ch_col = *enabled ? with_alpha(surface.text, 0.72f * dim) : with_alpha(surface.text, 0.44f * dim);
      draw->AddPolyline(points, 3, ImGui::GetColorU32(ch_col), ImDrawFlags_None, std::max(1.35f, 1.4f * dp));
   } else if (row_hovered || selected) {
      // Quiet 6-dot drag grip handle on hover/selection so reordering stays discoverable.
      const ImU32 grip_col = ImGui::GetColorU32(with_alpha(surface.text, row_hovered ? 0.36f : 0.22f));
      const float gx = origin.x + 9.5f * dp;
      for (int r = -1; r <= 1; ++r) {
         const float gy = middle + static_cast<float>(r) * 3.4f * dp;
         draw->AddCircleFilled(ImVec2(gx, gy), 1.05f * dp, grip_col, 8);
         draw->AddCircleFilled(ImVec2(gx + 3.2f * dp, gy), 1.05f * dp, grip_col, 8);
      }
   }

   // Bright legible labels for both ON and OFF effects (OFF stays cleanly readable, not washed out).
   const float label_px = 13.8f * dp;
   const ImVec4 on_ink = surface.dark ? ImVec4(1.0f, 1.0f, 1.0f, 0.96f * dim) : with_alpha(surface.text, dim);
   const ImVec4 off_ink = surface.dark ? ImVec4(1.0f, 1.0f, 1.0f, 0.68f * dim) : with_alpha(surface.text_secondary, 0.82f * dim);
   ImU32 ink = ImGui::GetColorU32(*enabled ? on_ink : off_ink);
   float text_left = master_detail ? (origin.x + 19.0f * dp) : (name_x + 2.0f * dp);
   float text_right = origin.x + width - right_controls - 6.0f * dp;

   draw->PushClipRect(ImVec2(text_left, origin.y), ImVec2(text_right, end.y), true);
   float drawn_label_w = 0.0f;
   if (*enabled || (master_detail && selected)) {
      bold_text(draw, ImVec2(text_left, middle - label_px * 0.52f), label_px, ink, label);
      drawn_label_w = bold_width(label, label_px);
   } else {
      draw->AddText(ImGui::GetFont(), label_px, ImVec2(text_left, middle - label_px * 0.52f), ink, label);
      drawn_label_w = ImGui::GetFont()->CalcTextSizeA(label_px, FLT_MAX, 0.0f, label).x;
   }
   if (source != nullptr && source[0] != '\0' && width >= font * kRowSourceFromFonts) {
      const float src_x = text_left + drawn_label_w + 8.0f * dp;
      if (src_x + 38.0f * dp < text_right) {
         const float src_px = 11.2f * dp;
         const ImU32 src_col = ImGui::GetColorU32(surface.dark ? ImVec4(1.0f, 1.0f, 1.0f, 0.36f * dim)
                                                               : with_alpha(surface.text_secondary, 0.62f * dim));
         draw->AddText(ImGui::GetFont(), src_px, ImVec2(src_x, middle - src_px * 0.50f), src_col, source);
      }
   }
   draw->PopClipRect();

   // Sharp amber diamond depth warning directly beside depth-dependent effects.
   if (depth_warning) {
      const ImVec2 wc(origin.x + width - toggle_zone - warn_zone * 0.5f, middle);
      const ImVec4 amber = surface.dark ? ImVec4(0.96f, 0.75f, 0.32f, 1.0f) : ImVec4(0.72f, 0.44f, 0.0f, 1.0f);
      draw_amber_diamond(draw, wc, 6.0f * dp, ImGui::GetColorU32(with_alpha(amber, warn_hovered ? 0.28f : 0.16f)),
                         ImGui::GetColorU32(amber));
   }

   // Quiet quick-remove `×` on hover.
   if (can_remove && (row_hovered || remove_hovered)) {
      ImVec2 cross_centre(origin.x + width - toggle_zone - warn_zone - remove_zone * 0.5f, middle);
      float r = 3.4f * dp;
      if (remove_hovered) {
         draw->AddCircleFilled(cross_centre, 8.0f * dp, ImGui::GetColorU32(with_alpha(surface.error, 0.18f)));
      }
      ImU32 cross_ink = ImGui::GetColorU32(remove_hovered ? surface.error : with_alpha(surface.text, 0.52f));
      float stroke = 1.35f * dp;
      draw->AddLine(ImVec2(cross_centre.x - r, cross_centre.y - r), ImVec2(cross_centre.x + r, cross_centre.y + r), cross_ink, stroke);
      draw->AddLine(ImVec2(cross_centre.x + r, cross_centre.y - r), ImVec2(cross_centre.x - r, cross_centre.y + r), cross_ink, stroke);
   }

   draw_toggle(draw, ImVec2(origin.x + width - 4.0f * dp - toggle.x, middle - toggle.y * 0.5f), shown, toggle_hovered, dim);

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

   shell_gradient_fill(draw, origin, ImVec2(origin.x + total_w, origin.y + height), surface.recess, outer_r, 0, false, 0.26f);
   draw->AddRect(origin, ImVec2(origin.x + total_w, origin.y + height),
                 ImGui::GetColorU32(with_alpha(surface.dark ? ImVec4(1.0f, 1.0f, 1.0f, 1.0f) : surface.outline,
                                               surface.dark ? 0.075f : 0.22f)), outer_r, 0, std::max(1.0f, dp));

   int result = selected;
   float cursor_x = origin.x + pad;
   const float seg_px = font * 0.85f;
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
         draw_luminous_pill(draw, seg_min, seg_max, inner_r, surface.accent_fill, 1.0f, surface.dark, dp);
      } else if (hovered) {
         draw->AddRectFilled(seg_min, seg_max, ImGui::GetColorU32(with_alpha(surface.hover, surface.hover.w * 0.85f)), inner_r);
      }
      float lw = is_selected ? bold_width(labels[i], seg_px)
                             : ImGui::GetFont()->CalcTextSizeA(seg_px, FLT_MAX, 0.0f, labels[i]).x;
      ImU32 ink = ImGui::GetColorU32(is_selected ? surface.on_accent_fill
                                                 : (hovered ? surface.text : surface.text_secondary));
      ImVec2 tpos(seg_min.x + (seg_w - lw) * 0.5f, (seg_min.y + seg_max.y - seg_px) * 0.5f);
      if (is_selected) {
         bold_text(draw, tpos, seg_px, ink, labels[i]);
      } else {
         draw->AddText(ImGui::GetFont(), seg_px, tpos, ink, labels[i]);
      }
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
   ImGui::Indent(font * 1.1f);
   ImGui::PushItemWidth(-1.0f);
}

void shell_settings_end()
{
   float font = ImGui::GetFontSize();

   ImGui::PopItemWidth();
   ImGui::Unindent(font * 1.1f);
   ImGui::Dummy(ImVec2(0.0f, font * 0.4f));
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
      const float hint_w = sized_width(hint, kCaptionScale);
      sized_text(draw, ImVec2(origin.x + font * 0.25f, label_y + font * 1.25f), kCaptionScale,
                 ImGui::GetColorU32(with_alpha(surface.text_secondary, surface.text_secondary.w * dim)), hint);
      if (hovered && hint_w > (track_x - font * 0.65f - origin.x)) {
         ImGui::SetTooltip("%s", hint);
      }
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
      shell_gradient_accent(draw, box_origin, box_end, hovered ? darker(surface.accent, 0.10f) : surface.accent, rounding);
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
      float track = std::max(5.0f, font * 0.34f);
      draw->AddRectFilled(ImVec2(left, middle - track * 0.5f), ImVec2(right, middle + track * 0.5f),
                          ImGui::GetColorU32(surface.dark ? surface.field : with_alpha(surface.outline, 0.30f)),
                          track * 0.5f);
      if (marker > left + 1.0f) {
         draw->AddRectFilled(ImVec2(left, middle - track * 0.5f), ImVec2(marker, middle + track * 0.5f),
                             ImGui::GetColorU32(surface.accent), track * 0.5f);
      }
      if (highlighted) {
         draw->AddCircleFilled(ImVec2(marker, middle), font * 0.58f,
                               ImGui::GetColorU32(with_alpha(surface.accent, 0.18f)));
      }
      draw->AddCircleFilled(ImVec2(marker, middle), font * 0.38f, ImGui::GetColorU32(surface.accent), 22);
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
   ShellSurface surface = shell_current_surface();
   ShellLookChange change;

   shell_section("Appearance");
   static const char *const kThemes[] = {"Charcoal", "Midnight", "Black", "Light"};
   int theme = std::clamp(static_cast<int>(prefs->tone), 0, kToneCount - 1);
   if (shell_combo_row("##theme", "Theme", kThemes, kToneCount, &theme)) {
      prefs->tone = static_cast<Tone>(theme);
      change.apply = true;
      change.save = true;
   }
   ImGui::Spacing();

   // Accent color heading + quiet "Follow launcher" action when overridden.
   {
      const float avail = ImGui::GetContentRegionAvail().x;
      const ImVec2 head_origin = ImGui::GetCursorScreenPos();
      ImGui::TextDisabled("Accent color");
      const char *sync_label = prefs->accent_enabled ? "Follow launcher" : "Following launcher";
      const float sync_px = 11.5f * dp;
      const float sync_w = ImGui::GetFont()->CalcTextSizeA(sync_px, FLT_MAX, 0.0f, sync_label).x + 14.0f * dp;
      const float sync_h = 20.0f * dp;
      if (avail > sync_w + font * 6.0f) {
         const ImVec2 smin(head_origin.x + avail - sync_w, head_origin.y - 1.0f * dp);
         const ImVec2 smax(smin.x + sync_w, smin.y + sync_h);
         const ImVec2 after = ImGui::GetCursorScreenPos();
         ImGui::SetCursorScreenPos(smin);
         ImGui::BeginDisabled(!prefs->accent_enabled);
         const bool reset_sync = ImGui::InvisibleButton("##follow_launcher", ImVec2(sync_w, sync_h), ImGuiButtonFlags_EnableNav);
         const bool shov = ImGui::IsItemHovered();
         ImGui::EndDisabled();
         if (reset_sync) {
            prefs->accent_enabled = false;
            change.apply = true;
            change.save = true;
         }
         ImDrawList *hdraw = ImGui::GetWindowDrawList();
         const float sr = sync_h * 0.5f;
         hdraw->AddRectFilled(smin, smax,
                              ImGui::GetColorU32(shov ? surface.hover : with_alpha(surface.recess, 0.72f)), sr);
         hdraw->AddRect(smin, smax,
                        ImGui::GetColorU32(surface.dark ? ImVec4(1.0f, 1.0f, 1.0f, shov ? 0.16f : 0.08f)
                                                        : with_alpha(surface.outline, 0.24f)),
                        sr, 0, 1.0f);
         const float tw = ImGui::GetFont()->CalcTextSizeA(sync_px, FLT_MAX, 0.0f, sync_label).x;
         hdraw->AddText(ImGui::GetFont(), sync_px,
                        ImVec2(smin.x + (sync_w - tw) * 0.5f, smin.y + (sync_h - sync_px) * 0.5f),
                        ImGui::GetColorU32(prefs->accent_enabled ? (shov ? surface.text : surface.text_secondary)
                                                                 : with_alpha(surface.accent, 0.90f)),
                        sync_label);
         ImGui::SetCursorScreenPos(after);
      }
   }

   float tile = font * 1.72f;
   float gap = font * 0.48f;
   float swatches_right = ImGui::GetCursorScreenPos().x + ImGui::GetContentRegionAvail().x;
   ImDrawList *draw = ImGui::GetWindowDrawList();

   for (std::size_t index = 0; index < static_cast<std::size_t>(IM_ARRAYSIZE(kSwatches)); index++) {
      const Swatch &swatch = kSwatches[index];
      bool selected = prefs->accent_enabled && near_color(prefs->accent, swatch);
      ImVec4 color = ImVec4(swatch.red, swatch.green, swatch.blue, 1.0f);
      ImVec2 origin = ImGui::GetCursorScreenPos();

      ImGui::PushID(static_cast<int>(index));

      if (ImGui::InvisibleButton("##swatch", ImVec2(tile, tile), ImGuiButtonFlags_EnableNav)) {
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
      const ImVec2 orb_c((origin.x + end.x) * 0.5f, (origin.y + end.y) * 0.5f);
      const float orb_r = tile * 0.44f;

      if (selected) {
         draw->AddCircleFilled(orb_c, orb_r + 3.4f * dp, ImGui::GetColorU32(with_alpha(color, 0.20f)), 28);
         draw->AddCircle(orb_c, orb_r + 2.4f * dp, ImGui::GetColorU32(surface.text), 28, std::max(1.7f, 1.8f * dp));
      }
      shell_gradient_circle(draw, orb_c, orb_r, hovered ? mixed(color, surface.text, 0.14f) : color, 28, 0.26f);
      if (selected) {
         draw_check(draw, orb_c, tile * 0.38f,
                    luminance(color) > 0.55f ? IM_COL32(20, 23, 28, 255) : IM_COL32(255, 255, 255, 255),
                    std::max(1.6f, 1.9f * dp));
      }

      bool next_fits = ImGui::GetItemRectMax().x + gap + tile <= swatches_right;
      if (next_fits) ImGui::SameLine(0.0f, gap);
   }

   // Matching circular custom color orb (same exact shape and size as the 6 swatches).
   bool custom = prefs->accent_enabled
      && std::none_of(std::begin(kSwatches), std::end(kSwatches), [&](const Swatch &swatch) { return near_color(prefs->accent, swatch); });
   {
      const ImVec2 origin = ImGui::GetCursorScreenPos();
      const ImVec2 end(origin.x + tile, origin.y + tile);
      const ImVec2 orb_c((origin.x + end.x) * 0.5f, (origin.y + end.y) * 0.5f);
      const float orb_r = tile * 0.44f;

      if (ImGui::InvisibleButton("##custom_accent_orb", ImVec2(tile, tile), ImGuiButtonFlags_EnableNav)) {
         ImGui::OpenPopup("##custom_accent_popup");
      }
      const bool hov = ImGui::IsItemHovered();
      ImGui::SetItemTooltip("Custom color");

      const ImVec4 cur(prefs->accent[0], prefs->accent[1], prefs->accent[2], 1.0f);
      if (custom) {
         draw->AddCircleFilled(orb_c, orb_r + 3.4f * dp, ImGui::GetColorU32(with_alpha(cur, 0.20f)), 28);
         draw->AddCircle(orb_c, orb_r + 2.4f * dp, ImGui::GetColorU32(surface.text), 28, std::max(1.7f, 1.8f * dp));
         shell_gradient_circle(draw, orb_c, orb_r, hov ? mixed(cur, surface.text, 0.14f) : cur, 28, 0.26f);
         draw_check(draw, orb_c, tile * 0.38f,
                    luminance(cur) > 0.55f ? IM_COL32(20, 23, 28, 255) : IM_COL32(255, 255, 255, 255),
                    std::max(1.6f, 1.9f * dp));
      } else {
         draw->AddCircleFilled(orb_c, orb_r,
                               ImGui::GetColorU32(hov ? surface.card_high : surface.recess), 28);
         draw->AddCircle(orb_c, orb_r,
                         ImGui::GetColorU32(surface.dark ? ImVec4(1.0f, 1.0f, 1.0f, hov ? 0.36f : 0.22f)
                                                         : with_alpha(surface.outline, 0.55f)),
                         28, 1.3f * dp);
         const float r = orb_r * 0.38f;
         const ImU32 plus_ink = ImGui::GetColorU32(hov ? surface.text : surface.text_secondary);
         draw->AddLine(ImVec2(orb_c.x - r, orb_c.y), ImVec2(orb_c.x + r, orb_c.y), plus_ink, 1.5f * dp);
         draw->AddLine(ImVec2(orb_c.x, orb_c.y - r), ImVec2(orb_c.x, orb_c.y + r), plus_ink, 1.5f * dp);
      }

      if (ImGui::BeginPopup("##custom_accent_popup")) {
         if (ImGui::ColorPicker3("##custom_accent_picker", prefs->accent,
                                 ImGuiColorEditFlags_NoSidePreview | ImGuiColorEditFlags_NoSmallPreview
                                    | ImGuiColorEditFlags_NoAlpha)) {
            prefs->accent_enabled = true;
            change.apply = true;
         }
         change.save |= ImGui::IsItemDeactivatedAfterEdit();
         ImGui::EndPopup();
      }
   }

   ImGui::Dummy(ImVec2(0.0f, font * 0.3f));
   shell_divider();

   // One switch for the look people ask for by name, with the slider still there for
   // anyone who wants a different amount. Transparent is 0.72: translucent outer glass
   // with a smoked scrim floor on cards so text stays crisp over bright games.
   bool transparent = prefs->window_opacity < 0.95f;
   if (shell_toggle_row("##transparent", "Transparent menu",
          "Translucent outer glass with legible text cards", &transparent)) {
      prefs->window_opacity = transparent ? 0.72f : 1.0f;
      change.apply = true;
      change.save = true;
   }

   bool opacity_changed = shell_slider_row("##opacity", "Opacity", &prefs->window_opacity, kMinOpacity, kMaxOpacity, "%.2f",
                                           "Controls glass translucency behind the menu");
   change.apply |= opacity_changed;
   change.save |= ImGui::IsItemDeactivatedAfterEdit();

   if (shell_slider_row("##scale", "Text size", &prefs->scale, kMinScale, kMaxScale, "%.2fx", "Scales the text and controls")) {
      change.apply = true;
   }

   change.save |= ImGui::IsItemDeactivatedAfterEdit();

   if (shell_slider_row("##rounding", "Roundness", &prefs->rounding, kMinRounding, kMaxRounding,
      "%.2f", "Rounds windows, cards, and controls")) {
      change.apply = true;
   }
   change.save |= ImGui::IsItemDeactivatedAfterEdit();

   if (shell_slider_row("##grain", "Acrylic grain", &prefs->grain_strength, 0.0f, 1.0f,
      "%.2f", "Fine texture on the navigation pane; zero turns it off")) {
      change.apply = true;
   }
   change.save |= ImGui::IsItemDeactivatedAfterEdit();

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

   // Calm lower-contrast recessed slot when unset; crisp field when bound or capturing.
   const ImVec4 slot_bg = (unset && !capturing)
      ? with_alpha(surface.recess, surface.dark ? 0.70f : 0.75f)
      : surface.field;
   shell_gradient_fill(draw, field, field_end, slot_bg, rounding, 0, false, (unset && !capturing) ? 0.12f : 0.22f);
   ImVec4 border = capturing ? surface.accent
      : (unset ? (surface.dark ? ImVec4(1.0f, 1.0f, 1.0f, hovered ? 0.16f : 0.065f) : with_alpha(surface.outline, 0.22f))
               : (surface.dark ? ImVec4(1.0f, 1.0f, 1.0f, hovered ? 0.24f : 0.12f) : with_alpha(surface.outline, hovered ? 0.65f : 0.36f)));
   draw->AddRect(field, field_end, ImGui::GetColorU32(border), rounding, 0, capturing ? std::max(1.8f, font * 0.12f) : 1.0f);

   const char *text = capturing ? "Press a key..." : chord.c_str();
   const ImVec4 unset_ink = surface.dark ? ImVec4(1.0f, 1.0f, 1.0f, hovered ? 0.62f : 0.42f) : with_alpha(surface.text_secondary, 0.68f);
   ImU32 text_color = ImGui::GetColorU32(capturing ? surface.accent : (unset ? unset_ink : surface.text));
   const float pad_x = font * 0.55f;
   const float inner_w = std::max(0.0f, field_width - pad_x * 2.0f);
   const float tw = ImGui::CalcTextSize(text).x;
   ImVec2 text_position = ImVec2(field.x + pad_x + std::max(0.0f, (inner_w - tw) * 0.5f),
                                 field.y + (frame - font) * 0.5f);

   draw->PushClipRect(ImVec2(field.x + pad_x * 0.5f, field.y), ImVec2(field_end.x - pad_x * 0.5f, field_end.y), true);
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

   const float font = ImGui::GetFontSize();
   const float dp = font / 16.0f;
   const float width = ImGui::GetContentRegionAvail().x;
   const float frame = ImGui::GetFrameHeight();
   const float field_width = box_width(width);
   const ImVec2 origin = ImGui::GetCursorScreenPos();
   ImDrawList *draw = ImGui::GetWindowDrawList();
   const ShellSurface surface = shell_current_surface();
   bool changed = false;
   int current = std::clamp(*value, 0, count - 1);

   row_label(draw, origin, origin.x + width - field_width, frame, label);

   ImGui::SetCursorScreenPos(ImVec2(origin.x + width - field_width, origin.y));
   ImGui::SetNextItemWidth(field_width);
   ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, corner_rounding(frame * 0.5f, surface, frame * 0.5f));
   ImGui::PushStyleColor(ImGuiCol_FrameBg, surface.recess);
   ImGui::PushStyleColor(ImGuiCol_FrameBgHovered, surface.card_high);
   ImGui::PushStyleColor(ImGuiCol_FrameBgActive, surface.card_high);

   const bool open = ImGui::BeginCombo(id, "", ImGuiComboFlags_NoArrowButton);
   const ImVec2 rmin = ImGui::GetItemRectMin();
   const ImVec2 rmax = ImGui::GetItemRectMax();
   const bool hovered = ImGui::IsItemHovered();
   ImGui::PopStyleColor(3);
   ImGui::PopStyleVar();

   draw->AddRect(rmin, rmax,
                 ImGui::GetColorU32(surface.dark ? ImVec4(1.0f, 1.0f, 1.0f, hovered || open ? 0.14f : 0.06f)
                                                 : with_alpha(surface.outline, 0.28f)),
                 corner_rounding(frame * 0.5f, surface, frame * 0.5f), 0, 1.0f);
   {
      const float text_left = rmin.x + 12.0f * dp;
      const float text_right = rmax.x - font * 1.45f;
      const float inner_w = std::max(0.0f, text_right - text_left);
      const float tw = ImGui::CalcTextSize(items[current]).x;
      const float tx = text_left + std::max(0.0f, (inner_w - tw) * 0.5f);
      draw->PushClipRect(ImVec2(text_left, rmin.y), ImVec2(std::max(text_left + 4.0f, text_right), rmax.y), true);
      draw->AddText(ImVec2(tx, rmin.y + (frame - font) * 0.5f), ImGui::GetColorU32(surface.text), items[current]);
      draw->PopClipRect();
   }
   {
      const ImVec2 c(rmax.x - font * 0.9f, (rmin.y + rmax.y) * 0.5f);
      const float r = font * 0.22f;
      const ImU32 ink = ImGui::GetColorU32(hovered || open ? surface.text : surface.text_secondary);
      const ImVec2 pts[3] = {ImVec2(c.x - r * 1.15f, c.y - r * 0.45f), ImVec2(c.x, c.y + r * 0.65f),
                             ImVec2(c.x + r * 1.15f, c.y - r * 0.45f)};
      draw->AddPolyline(pts, 3, ink, ImDrawFlags_None, std::max(1.4f, 1.45f * dp));
   }

   if (open) {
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

   shell_gradient_fill(draw, origin, end, surface.button, rounding, 0, true, 0.30f);
   if (hovered || held) {
      draw->AddRectFilled(origin, end, ImGui::GetColorU32(with_alpha(surface.on_button, held ? kMSStatePressed : kMSStateHover)), rounding);
   }
   draw_chevron(draw, centre, radius * 0.42f, direction != ImGuiDir_Left,
                ImGui::GetColorU32(surface.on_button),
                std::max(1.6f, font * 0.105f));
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
   shell_gradient_fill(draw, origin, end, plate, rounding, 0, true, 0.24f);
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

   shell_gradient_fill(draw, origin, end, surface.card, rounding, 0, true, 0.22f);
   draw->AddRect(origin, end,
                 ImGui::GetColorU32(surface.dark ? ImVec4(1.0f, 1.0f, 1.0f, 0.055f) : with_alpha(surface.outline, 0.24f)),
                 rounding, 0, 1.0f);

   const float x = origin.x + padding;
   const float right = end.x - padding;
   const float inner_w = std::max(0.0f, right - x);
   float y = origin.y + padding;

   const float title_w = sized_width(title, kCaptionScale);
   sized_text(draw, ImVec2(x + std::max(0.0f, (inner_w - title_w) * 0.5f), y), kCaptionScale,
              ImGui::GetColorU32(surface.text_secondary), title);
   y += caption + font * 0.25f;

   const float value_width = bold_width(value.c_str(), big);
   const float unit_width = ImGui::CalcTextSize(unit).x;
   const float val_group_w = value_width + font * 0.35f + unit_width;
   const float val_x = x + std::max(0.0f, (inner_w - val_group_w) * 0.5f);
   bold_text(draw, ImVec2(val_x, y), big, ImGui::GetColorU32(surface.text), value.c_str());
   draw->AddText(ImVec2(val_x + value_width + font * 0.35f, y + big - font * 0.92f), ImGui::GetColorU32(surface.text_secondary), unit);
   y += big + font * 0.05f;

   const float detail_w = sized_width(detail.c_str(), kCaptionScale);
   draw->PushClipRect(ImVec2(x, y), ImVec2(right, y + caption + 4.0f), true);
   sized_text(draw, ImVec2(x + std::max(0.0f, (inner_w - detail_w) * 0.5f), y), kCaptionScale,
              ImGui::GetColorU32(surface.text_secondary), detail.c_str());
   draw->PopClipRect();
   y += caption + font * 0.55f;

   const float graph_top = y;
   const float graph_bottom = y + graph_height;

   // The graph: calm filled band under a crisp line, subtle 50% mid-scale guide + scale cap label.
   const float graph_mid = (graph_top + graph_bottom) * 0.5f;
   draw->AddLine(ImVec2(x, graph_mid), ImVec2(right, graph_mid),
                 ImGui::GetColorU32(surface.dark ? ImVec4(1.0f, 1.0f, 1.0f, 0.055f) : with_alpha(surface.outline, 0.18f)),
                 1.0f);
   draw->AddLine(ImVec2(x, graph_bottom), ImVec2(right, graph_bottom),
                 ImGui::GetColorU32(surface.dark ? ImVec4(1.0f, 1.0f, 1.0f, 0.10f) : with_alpha(surface.outline, 0.34f)),
                 1.0f);

   std::size_t count = history.size();
   float top_value = std::max(scale, 1.0f);
   {
      char cap[24];
      std::snprintf(cap, sizeof(cap), "%.0f", top_value);
      const float cap_px = font * 0.68f;
      const float cap_w = ImGui::GetFont()->CalcTextSizeA(cap_px, FLT_MAX, 0.0f, cap).x;
      draw->AddText(ImGui::GetFont(), cap_px, ImVec2(right - cap_w, graph_top - 1.0f),
                    ImGui::GetColorU32(with_alpha(surface.text_secondary, 0.55f)), cap);
   }

   if (count >= 2) {
      float step = (right - x) / static_cast<float>(RateMeter::kHistoryLength - 1);
      float start = right - step * static_cast<float>(count - 1);
      ImU32 fill = ImGui::GetColorU32(with_alpha(accent, 0.11f));
      ImU32 line = ImGui::GetColorU32(with_alpha(accent, 0.90f));
      ImVec2 previous;
      bool has_previous = false;
      const float plot = graph_height - font * 0.12f;

      for (std::size_t index = 0; index < count; index++) {
         float share = std::clamp(history[index] / top_value, 0.0f, 1.0f);
         ImVec2 point = ImVec2(start + step * static_cast<float>(index), graph_bottom - share * plot);

         if (has_previous) {
            draw->AddQuadFilled(ImVec2(previous.x, graph_bottom), previous, point, ImVec2(point.x, graph_bottom), fill);
            draw->AddLine(previous, point, line, std::max(1.4f, 1.5f * dp));
         }

         previous = point;
         has_previous = true;
      }

      if (has_previous) {
         draw->AddCircleFilled(previous, std::max(2.0f, 2.4f * dp), line);
      }
   } else {
      const float cw = sized_width("Collecting...", kCaptionScale);
      sized_text(draw, ImVec2(x + std::max(0.0f, (inner_w - cw) * 0.5f), graph_top + (graph_height - caption) * 0.5f),
                 kCaptionScale, ImGui::GetColorU32(surface.text_secondary), "Collecting...");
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

      shell_gradient_accent(draw, ImVec2(origin.x, bar_top), ImVec2(origin.x + filled, bar_top + bar_height),
                            fill, rounding);
   }

   draw->PushClipRect(origin, ImVec2(origin.x + width, origin.y + height), true);
   sized_text(draw, ImVec2(origin.x, bar_top + bar_height + style.ItemInnerSpacing.y), kCaptionScale,
              ImGui::GetColorU32(surface.text_secondary), detail.c_str());
   draw->PopClipRect();
}

ImVec2 shell_fps_badge_size()
{
   float font = ImGui::GetFontSize();
   float pad_x = font * 0.72f;
   float pad_y = font * 0.50f;
   float labels = std::max(ImGui::CalcTextSize("Roblox").x, ImGui::CalcTextSize("Overlay").x);
   float values = bold_width("000 FPS", font * 0.94f);
   float bar_gutter = font * 0.45f;

   return ImVec2(pad_x * 2.0f + bar_gutter + labels + font * 1.0f + values,
                 pad_y * 2.0f + font * 2.0f + font * 0.22f);
}

void shell_fps_badge(ImDrawList *draw, ImVec2 origin, const std::string &game, const std::string &overlay)
{
   const float font = ImGui::GetFontSize();
   const float dp = font / 16.0f;
   const float pad_x = font * 0.72f;
   const float pad_y = font * 0.50f;
   const ImVec2 size = shell_fps_badge_size();
   const ImVec2 end(origin.x + size.x, origin.y + size.y);
   const ShellSurface surface = shell_current_surface();
   const float rounding = corner_rounding(11.0f * dp, surface, size.y * 0.5f);

   // Sleek obsidian translucent glass readout matching PrismShade's design language
   // (soft shadow + dark smoked glass + 1px hairline + slim accent bar).
   draw->AddRectFilled(ImVec2(origin.x + 1.0f, origin.y + 3.0f), ImVec2(end.x + 1.0f, end.y + 4.0f),
                       ImGui::GetColorU32(black(surface.dark ? 0.34f : 0.14f)), rounding);

   const float glass_a = std::clamp(0.76f + surface.content.w * 0.16f, 0.80f, 0.93f);
   const ImVec4 card_top = surface.dark ? ImVec4(0.068f, 0.080f, 0.114f, glass_a) : ImVec4(0.97f, 0.98f, 0.99f, 0.92f);
   const ImVec4 card_bot = surface.dark ? ImVec4(0.042f, 0.050f, 0.074f, glass_a) : ImVec4(0.92f, 0.93f, 0.96f, 0.92f);
   shell_gradient_rect(draw, origin, end, card_top, card_bot, rounding, 0, true);

   const ImVec4 border = surface.dark ? ImVec4(1.0f, 1.0f, 1.0f, 0.12f) : with_alpha(surface.outline, 0.30f);
   draw->AddRect(origin, end, ImGui::GetColorU32(border), rounding, 0, 1.0f);

   // Slim vertical accent indicator along the left edge.
   const float bar_pad = pad_y + 2.0f * dp;
   draw->AddRectFilled(ImVec2(origin.x + pad_x * 0.58f, origin.y + bar_pad),
                       ImVec2(origin.x + pad_x * 0.58f + 2.5f * dp, end.y - bar_pad),
                       ImGui::GetColorU32(with_alpha(surface.accent, 0.92f)), 1.5f * dp);

   const ImVec4 label_col = surface.dark ? ImVec4(1.0f, 1.0f, 1.0f, 0.62f) : with_alpha(surface.text_secondary, 0.88f);
   const ImVec4 value_col = surface.dark ? ImVec4(0.96f, 0.97f, 0.99f, 0.98f) : surface.text;
   const float text_x = origin.x + pad_x + font * 0.45f;
   const float label_px = font * 0.90f;
   const float val_px = font * 0.94f;
   const char *labels[2] = {"Roblox", "Overlay"};
   const std::string *values[2] = {&game, &overlay};

   for (int row = 0; row < 2; row++) {
      const float y = origin.y + pad_y + static_cast<float>(row) * (font + font * 0.22f);
      const std::string text = *values[row] + " FPS";
      const float text_width = bold_width(text.c_str(), val_px);

      draw->AddText(ImGui::GetFont(), label_px, ImVec2(text_x, y + (font - label_px) * 0.5f),
                    ImGui::GetColorU32(label_col), labels[row]);
      bold_text(draw, ImVec2(end.x - pad_x - text_width, y + (font - val_px) * 0.5f), val_px,
                ImGui::GetColorU32(value_col), text.c_str());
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
