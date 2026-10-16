#include "MSMenuTheme.h"

namespace prismshade::menu {

namespace {

constexpr float kScrollbarSizeFonts = 0.6f;

// Fluent's light palette: near-black text, Windows' blue, and its green,
// orange and red for status.
const Palette kDefaultPalette = {
   ImVec4(0.0f, 0.0f, 0.0f, 0.90f),
   ImVec4(0.0f, 0.0f, 0.0f, 0.55f),
   ImVec4(0.0f, 120.0f / 255.0f, 215.0f / 255.0f, 1.00f),
   ImVec4(16.0f / 255.0f, 137.0f / 255.0f, 62.0f / 255.0f, 1.00f),
   ImVec4(202.0f / 255.0f, 80.0f / 255.0f, 16.0f / 255.0f, 1.00f),
   ImVec4(232.0f / 255.0f, 17.0f / 255.0f, 35.0f / 255.0f, 1.00f),
};

const Palette *g_active_palette = nullptr;

ImVec4 black(float alpha)
{
   return ImVec4(0.0f, 0.0f, 0.0f, alpha);
}

ImVec4 with_alpha(const ImVec4 &color, float alpha)
{
   return ImVec4(color.x, color.y, color.z, alpha);
}

ImVec4 darker(const ImVec4 &color, float amount)
{
   float keep = 1.0f - amount;

   return ImVec4(color.x * keep, color.y * keep, color.z * keep, color.w);
}

}

ImVec4 accent_color(const Prefs &prefs)
{
   if (prefs.accent_enabled) {
      return ImVec4(prefs.accent[0], prefs.accent[1], prefs.accent[2], 1.0f);
   }

   return kDefaultPalette.accent;
}

// Fluent's light controls over a white content area: white boxes with grey
// borders, grey buttons, and the accent on marks, grabs, selections and
// links.
void theme_colors(const Prefs &prefs, ImVec4 *colors)
{
   ImVec4 accent = accent_color(prefs);
   bool dark = prefs.tone != Tone::light;
   ImVec4 white = dark ? ImVec4(0.13f, 0.14f, 0.16f, 1.0f) : ImVec4(1.0f, 1.0f, 1.0f, 1.0f);
   auto neutral = [dark](float alpha) { return dark ? ImVec4(1.0f, 1.0f, 1.0f, alpha) : black(alpha); };

   for (int index = 0; index < ImGuiCol_COUNT; index++) {
      colors[index] = ImVec4(0.0f, 0.0f, 0.0f, 0.0f);
   }

   colors[ImGuiCol_Text] = neutral(0.90f);
   colors[ImGuiCol_TextDisabled] = neutral(0.55f);
   colors[ImGuiCol_WindowBg] = white;
   colors[ImGuiCol_ChildBg] = ImVec4(0.0f, 0.0f, 0.0f, 0.0f);
   colors[ImGuiCol_Border] = neutral(0.32f);
   colors[ImGuiCol_FrameBg] = white;
   colors[ImGuiCol_FrameBgHovered] = white;
   colors[ImGuiCol_FrameBgActive] = white;
   colors[ImGuiCol_TitleBg] = white;
   colors[ImGuiCol_TitleBgCollapsed] = white;
   colors[ImGuiCol_TitleBgActive] = white;
   colors[ImGuiCol_MenuBarBg] = white;
   colors[ImGuiCol_ScrollbarBg] = ImVec4(0.0f, 0.0f, 0.0f, 0.0f);
   colors[ImGuiCol_ScrollbarGrab] = neutral(0.22f);
   colors[ImGuiCol_ScrollbarGrabHovered] = neutral(0.35f);
   colors[ImGuiCol_ScrollbarGrabActive] = neutral(0.45f);
   colors[ImGuiCol_PopupBg] = with_alpha(white, 0.98f);
   colors[ImGuiCol_CheckMark] = accent;
   colors[ImGuiCol_SliderGrab] = accent;
   colors[ImGuiCol_SliderGrabActive] = darker(accent, 0.2f);
   colors[ImGuiCol_Button] = neutral(0.06f);
   colors[ImGuiCol_ButtonHovered] = neutral(0.12f);
   colors[ImGuiCol_ButtonActive] = neutral(0.20f);
   colors[ImGuiCol_Header] = neutral(0.06f);
   colors[ImGuiCol_HeaderHovered] = neutral(0.10f);
   colors[ImGuiCol_HeaderActive] = neutral(0.14f);
   colors[ImGuiCol_Separator] = neutral(0.10f);
   colors[ImGuiCol_SeparatorHovered] = accent;
   colors[ImGuiCol_SeparatorActive] = accent;
   colors[ImGuiCol_ResizeGrip] = neutral(0.0f);
   colors[ImGuiCol_ResizeGripHovered] = with_alpha(accent, 0.6f);
   colors[ImGuiCol_ResizeGripActive] = accent;
   colors[ImGuiCol_Tab] = neutral(0.0f);
   colors[ImGuiCol_TabHovered] = neutral(0.06f);
   colors[ImGuiCol_TabSelected] = neutral(0.0f);
   colors[ImGuiCol_TabSelectedOverline] = accent;
   colors[ImGuiCol_TabDimmed] = neutral(0.0f);
   colors[ImGuiCol_TabDimmedSelected] = neutral(0.0f);
   colors[ImGuiCol_TabDimmedSelectedOverline] = accent;
   colors[ImGuiCol_PlotLines] = accent;
   colors[ImGuiCol_PlotLinesHovered] = darker(accent, 0.2f);
   colors[ImGuiCol_PlotHistogram] = accent;
   colors[ImGuiCol_PlotHistogramHovered] = darker(accent, 0.2f);
   colors[ImGuiCol_TextSelectedBg] = with_alpha(accent, 0.30f);
   colors[ImGuiCol_TableHeaderBg] = neutral(0.04f);
   colors[ImGuiCol_TableBorderStrong] = neutral(0.20f);
   colors[ImGuiCol_TableBorderLight] = neutral(0.10f);
   colors[ImGuiCol_TableRowBgAlt] = neutral(0.03f);
   colors[ImGuiCol_DragDropTarget] = accent;
   colors[ImGuiCol_NavCursor] = with_alpha(accent, 0.8f);
   colors[ImGuiCol_NavWindowingHighlight] = neutral(0.5f);
   colors[ImGuiCol_NavWindowingDimBg] = neutral(0.2f);
   colors[ImGuiCol_ModalWindowDimBg] = neutral(0.3f);
   colors[ImGuiCol_TextLink] = accent;
   colors[ImGuiCol_InputTextCursor] = neutral(0.90f);
   colors[ImGuiCol_TreeLines] = neutral(0.15f);
   colors[ImGuiCol_DockingPreview] = with_alpha(accent, 0.7f);
   colors[ImGuiCol_DockingEmptyBg] = white;
}

const Palette &palette()
{
   if (g_active_palette != nullptr) {
      return *g_active_palette;
   }

   return kDefaultPalette;
}

ThemeScope::ThemeScope(const Prefs &prefs) : palette_(kDefaultPalette)
{
   palette_.accent = accent_color(prefs);
   if (prefs.tone != Tone::light) {
      palette_.text = ImVec4(1.0f, 1.0f, 1.0f, 0.92f);
      palette_.text_disabled = ImVec4(1.0f, 1.0f, 1.0f, 0.60f);
      palette_.success = ImVec4(0.40f, 0.85f, 0.55f, 1.0f);
      palette_.warning = ImVec4(1.0f, 0.72f, 0.30f, 1.0f);
   }
   previous_ = g_active_palette;
   g_active_palette = &palette_;

   ImVec4 colors[ImGuiCol_COUNT];
   theme_colors(prefs, colors);

   for (int index = 0; index < ImGuiCol_COUNT; index++) {
      ImGui::PushStyleColor(index, colors[index]);
   }

   pushed_colors_ = ImGuiCol_COUNT;

   // Small controls retain distinct corners at maximum roundness. Window
   // curvature scales independently so checkboxes never turn into circles.
   float font = ImGui::GetFontSize();
   float scale = prefs.scale;

   ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, font * prefs.rounding * 0.85f);
   ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 1.0f);
   ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(10.0f * scale, 7.0f * scale));
   ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, font * prefs.rounding * 0.20f);
   ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize, 1.0f);
   ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(8.0f * scale, 8.0f * scale));
   ImGui::PushStyleVar(ImGuiStyleVar_ItemInnerSpacing, ImVec2(6.0f * scale, 4.0f * scale));
   ImGui::PushStyleVar(ImGuiStyleVar_IndentSpacing, 24.0f * scale);
   ImGui::PushStyleVar(ImGuiStyleVar_ScrollbarSize, font * kScrollbarSizeFonts);
   ImGui::PushStyleVar(ImGuiStyleVar_ScrollbarRounding, 0.0f);
   ImGui::PushStyleVar(ImGuiStyleVar_GrabMinSize, 18.0f * scale);
   ImGui::PushStyleVar(ImGuiStyleVar_GrabRounding, font);
   ImGui::PushStyleVar(ImGuiStyleVar_PopupRounding, font * prefs.rounding * 0.6f);
   ImGui::PushStyleVar(ImGuiStyleVar_PopupBorderSize, 1.0f);
   ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, font * prefs.rounding * 0.45f);
   ImGui::PushStyleVar(ImGuiStyleVar_ChildBorderSize, 0.0f);
   pushed_vars_ = 16;
}

ThemeScope::~ThemeScope()
{
   ImGui::PopStyleVar(pushed_vars_);
   ImGui::PopStyleColor(pushed_colors_);
   g_active_palette = previous_;
}

}
