#include "MSMenuTheme.h"

namespace prismshade::menu {

namespace {

constexpr float kFrameRoundingFonts = 0.2f;
constexpr float kScrollbarRoundingFonts = 0.6f;
constexpr float kScrollbarSizeFonts = 0.8f;

const Palette kDefaultPalette = {
   ImVec4(0.862745f, 0.862745f, 0.862745f, 1.00f),
   ImVec4(0.862745f, 0.862745f, 0.862745f, 0.58f),
   ImVec4(0.392157f, 0.588235f, 0.941176f, 1.00f),
   ImVec4(0.400000f, 0.850000f, 0.450000f, 1.00f),
   ImVec4(0.800000f, 0.800000f, 0.000000f, 1.00f),
   ImVec4(0.941176f, 0.392157f, 0.392157f, 1.00f),
};

const Palette *g_active_palette = nullptr;

ImVec4 mixed(const ImVec4 &from, const ImVec4 &to, float amount)
{
   return ImVec4(from.x + (to.x - from.x) * amount, from.y + (to.y - from.y) * amount,
                 from.z + (to.z - from.z) * amount, from.w + (to.w - from.w) * amount);
}

// ReShade's default style, as runtime_gui.cpp builds it.
void default_colors(ImVec4 *colors)
{
   for (int index = 0; index < ImGuiCol_COUNT; index++) {
      colors[index] = ImVec4(0.0f, 0.0f, 0.0f, 0.0f);
   }

   colors[ImGuiCol_Text] = ImVec4(0.862745f, 0.862745f, 0.862745f, 1.00f);
   colors[ImGuiCol_TextDisabled] = ImVec4(0.862745f, 0.862745f, 0.862745f, 0.58f);
   colors[ImGuiCol_WindowBg] = ImVec4(0.117647f, 0.117647f, 0.117647f, 1.00f);
   colors[ImGuiCol_ChildBg] = ImVec4(0.156863f, 0.156863f, 0.156863f, 0.00f);
   colors[ImGuiCol_Border] = ImVec4(0.862745f, 0.862745f, 0.862745f, 0.30f);
   colors[ImGuiCol_FrameBg] = ImVec4(0.156863f, 0.156863f, 0.156863f, 1.00f);
   colors[ImGuiCol_FrameBgHovered] = ImVec4(0.392157f, 0.588235f, 0.941176f, 0.470588f);
   colors[ImGuiCol_FrameBgActive] = ImVec4(0.392157f, 0.588235f, 0.941176f, 0.588235f);
   colors[ImGuiCol_TitleBg] = ImVec4(0.392157f, 0.588235f, 0.941176f, 0.45f);
   colors[ImGuiCol_TitleBgCollapsed] = ImVec4(0.392157f, 0.588235f, 0.941176f, 0.35f);
   colors[ImGuiCol_TitleBgActive] = ImVec4(0.392157f, 0.588235f, 0.941176f, 0.58f);
   colors[ImGuiCol_MenuBarBg] = ImVec4(0.156863f, 0.156863f, 0.156863f, 0.57f);
   colors[ImGuiCol_ScrollbarBg] = ImVec4(0.156863f, 0.156863f, 0.156863f, 1.00f);
   colors[ImGuiCol_ScrollbarGrab] = ImVec4(0.392157f, 0.588235f, 0.941176f, 0.31f);
   colors[ImGuiCol_ScrollbarGrabHovered] = ImVec4(0.392157f, 0.588235f, 0.941176f, 0.78f);
   colors[ImGuiCol_ScrollbarGrabActive] = ImVec4(0.392157f, 0.588235f, 0.941176f, 1.00f);
   colors[ImGuiCol_PopupBg] = ImVec4(0.117647f, 0.117647f, 0.117647f, 0.92f);
   colors[ImGuiCol_CheckMark] = ImVec4(0.392157f, 0.588235f, 0.941176f, 0.80f);
   colors[ImGuiCol_SliderGrab] = ImVec4(0.392157f, 0.588235f, 0.941176f, 0.784314f);
   colors[ImGuiCol_SliderGrabActive] = ImVec4(0.392157f, 0.588235f, 0.941176f, 1.00f);
   colors[ImGuiCol_Button] = ImVec4(0.392157f, 0.588235f, 0.941176f, 0.44f);
   colors[ImGuiCol_ButtonHovered] = ImVec4(0.392157f, 0.588235f, 0.941176f, 0.86f);
   colors[ImGuiCol_ButtonActive] = ImVec4(0.392157f, 0.588235f, 0.941176f, 1.00f);
   colors[ImGuiCol_Header] = ImVec4(0.392157f, 0.588235f, 0.941176f, 0.76f);
   colors[ImGuiCol_HeaderHovered] = ImVec4(0.392157f, 0.588235f, 0.941176f, 0.86f);
   colors[ImGuiCol_HeaderActive] = ImVec4(0.392157f, 0.588235f, 0.941176f, 1.00f);
   colors[ImGuiCol_Separator] = ImVec4(0.862745f, 0.862745f, 0.862745f, 0.32f);
   colors[ImGuiCol_SeparatorHovered] = ImVec4(0.862745f, 0.862745f, 0.862745f, 0.78f);
   colors[ImGuiCol_SeparatorActive] = ImVec4(0.862745f, 0.862745f, 0.862745f, 1.00f);
   colors[ImGuiCol_ResizeGrip] = ImVec4(0.392157f, 0.588235f, 0.941176f, 0.20f);
   colors[ImGuiCol_ResizeGripHovered] = ImVec4(0.392157f, 0.588235f, 0.941176f, 0.78f);
   colors[ImGuiCol_ResizeGripActive] = ImVec4(0.392157f, 0.588235f, 0.941176f, 1.00f);
   colors[ImGuiCol_Tab] = colors[ImGuiCol_Button];
   colors[ImGuiCol_TabSelected] = colors[ImGuiCol_ButtonActive];
   colors[ImGuiCol_TabSelectedOverline] = colors[ImGuiCol_ButtonActive];
   colors[ImGuiCol_TabHovered] = colors[ImGuiCol_ButtonHovered];
   colors[ImGuiCol_TabDimmed] = mixed(colors[ImGuiCol_Tab], colors[ImGuiCol_TitleBg], 0.80f);
   colors[ImGuiCol_TabDimmedSelected] = mixed(colors[ImGuiCol_TabSelected], colors[ImGuiCol_TitleBg], 0.40f);
   colors[ImGuiCol_TabDimmedSelectedOverline] = colors[ImGuiCol_TabDimmedSelected];
   colors[ImGuiCol_PlotLines] = ImVec4(0.862745f, 0.862745f, 0.862745f, 0.63f);
   colors[ImGuiCol_PlotLinesHovered] = ImVec4(0.392157f, 0.588235f, 0.941176f, 1.00f);
   colors[ImGuiCol_PlotHistogram] = ImVec4(0.862745f, 0.862745f, 0.862745f, 0.63f);
   colors[ImGuiCol_PlotHistogramHovered] = ImVec4(0.392157f, 0.588235f, 0.941176f, 1.00f);
   colors[ImGuiCol_TextSelectedBg] = ImVec4(0.392157f, 0.588235f, 0.941176f, 0.43f);
   colors[ImGuiCol_TableHeaderBg] = ImVec4(0.156863f, 0.156863f, 0.156863f, 1.00f);
   colors[ImGuiCol_TableBorderStrong] = ImVec4(0.862745f, 0.862745f, 0.862745f, 0.30f);
   colors[ImGuiCol_TableBorderLight] = ImVec4(0.862745f, 0.862745f, 0.862745f, 0.15f);
   colors[ImGuiCol_TableRowBgAlt] = ImVec4(1.0f, 1.0f, 1.0f, 0.06f);
   colors[ImGuiCol_DragDropTarget] = ImVec4(1.0f, 1.0f, 0.0f, 0.90f);
   colors[ImGuiCol_NavCursor] = colors[ImGuiCol_HeaderHovered];
   colors[ImGuiCol_NavWindowingHighlight] = ImVec4(1.0f, 1.0f, 1.0f, 0.70f);
   colors[ImGuiCol_NavWindowingDimBg] = ImVec4(0.8f, 0.8f, 0.8f, 0.20f);
   colors[ImGuiCol_ModalWindowDimBg] = ImVec4(0.8f, 0.8f, 0.8f, 0.35f);
   colors[ImGuiCol_TextLink] = colors[ImGuiCol_HeaderActive];
   colors[ImGuiCol_InputTextCursor] = colors[ImGuiCol_Text];
   colors[ImGuiCol_TreeLines] = colors[ImGuiCol_Border];
   colors[ImGuiCol_DockingPreview] = ImVec4(0.392157f, 0.588235f, 0.941176f, 0.70f);
   colors[ImGuiCol_DockingEmptyBg] = colors[ImGuiCol_WindowBg];
}

// The colors ReShade's style derives from its active item color, plus the
// tabs copied from them.
constexpr ImGuiCol kAccentColors[] = {
   ImGuiCol_FrameBgHovered, ImGuiCol_FrameBgActive, ImGuiCol_TitleBg, ImGuiCol_TitleBgCollapsed,
   ImGuiCol_TitleBgActive, ImGuiCol_ScrollbarGrab, ImGuiCol_ScrollbarGrabHovered, ImGuiCol_ScrollbarGrabActive,
   ImGuiCol_CheckMark, ImGuiCol_SliderGrab, ImGuiCol_SliderGrabActive, ImGuiCol_Button,
   ImGuiCol_ButtonHovered, ImGuiCol_ButtonActive, ImGuiCol_Header, ImGuiCol_HeaderHovered,
   ImGuiCol_HeaderActive, ImGuiCol_ResizeGrip, ImGuiCol_ResizeGripHovered, ImGuiCol_ResizeGripActive,
   ImGuiCol_PlotLinesHovered, ImGuiCol_PlotHistogramHovered, ImGuiCol_TextSelectedBg, ImGuiCol_Tab,
   ImGuiCol_TabHovered, ImGuiCol_TabSelected, ImGuiCol_TabSelectedOverline, ImGuiCol_TabDimmed,
   ImGuiCol_TabDimmedSelected, ImGuiCol_TabDimmedSelectedOverline, ImGuiCol_TextLink, ImGuiCol_NavCursor,
   ImGuiCol_DockingPreview,
};

}

ImVec4 accent_color(const Prefs &prefs)
{
   if (prefs.accent_enabled) {
      return ImVec4(prefs.accent[0], prefs.accent[1], prefs.accent[2], 1.0f);
   }

   return kDefaultPalette.accent;
}

void theme_colors(const Prefs &prefs, ImVec4 *colors)
{
   default_colors(colors);

   if (!prefs.accent_enabled) {
      return;
   }

   for (ImGuiCol color : kAccentColors) {
      colors[color] = ImVec4(prefs.accent[0], prefs.accent[1], prefs.accent[2], colors[color].w);
   }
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
   previous_ = g_active_palette;
   g_active_palette = &palette_;

   ImVec4 colors[ImGuiCol_COUNT];
   theme_colors(prefs, colors);

   for (int index = 0; index < ImGuiCol_COUNT; index++) {
      ImGui::PushStyleColor(index, colors[index]);
   }

   pushed_colors_ = ImGuiCol_COUNT;

   // ImGui's own layout values, scaled with the font the window draws at, so
   // the window looks the same whatever spacing ReShade's pages are set to.
   // Every rounded corner follows the roundness preference.
   float font = ImGui::GetFontSize();
   float scale = prefs.scale;
   float corner = font * prefs.rounding;

   ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 0.0f);
   ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);
   ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(4.0f * scale, 3.0f * scale));
   ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, corner * kFrameRoundingFonts);
   ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize, 0.0f);
   ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(8.0f * scale, 4.0f * scale));
   ImGui::PushStyleVar(ImGuiStyleVar_ItemInnerSpacing, ImVec2(4.0f * scale, 4.0f * scale));
   ImGui::PushStyleVar(ImGuiStyleVar_IndentSpacing, 21.0f * scale);
   ImGui::PushStyleVar(ImGuiStyleVar_ScrollbarSize, font * kScrollbarSizeFonts);
   ImGui::PushStyleVar(ImGuiStyleVar_ScrollbarRounding, corner * kScrollbarRoundingFonts);
   ImGui::PushStyleVar(ImGuiStyleVar_GrabMinSize, 10.0f * scale);
   ImGui::PushStyleVar(ImGuiStyleVar_GrabRounding, corner * kFrameRoundingFonts);
   ImGui::PushStyleVar(ImGuiStyleVar_PopupRounding, corner * kFrameRoundingFonts);
   ImGui::PushStyleVar(ImGuiStyleVar_PopupBorderSize, 1.0f);
   ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, 0.0f);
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
