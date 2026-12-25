#include "MSMenuTheme.h"
#include "MSMenuShell.h"

#include <algorithm>

namespace prismshade::menu {

namespace {
const Palette *g_active_palette = nullptr;

// The color the launcher was set to, read from Session.ini beside this module.
// The menu and the launcher must agree; the menu's own accent override still wins
// when enabled. Cached for a second so a file read never lands in a draw.
std::uint32_t launcher_accent()
{
   static std::uint32_t cached = 0;
   static ULONGLONG read_at = 0;
   const ULONGLONG now = GetTickCount64();
   if (now - read_at < 1000) return cached;
   read_at = now;
   cached = 0;

   wchar_t path[MAX_PATH]{};
   HMODULE self = nullptr;
   if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS
          | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
          reinterpret_cast<LPCWSTR>(&launcher_accent), &self) == FALSE) return 0;
   if (GetModuleFileNameW(self, path, MAX_PATH) == 0) return 0;
   if (wchar_t *slash = wcsrchr(path, L'\\')) *slash = 0;
   wcscat_s(path, _TRUNCATE, L"\\Session.ini");

   HANDLE file = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
      OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
   if (file == INVALID_HANDLE_VALUE) return 0;
   char text[512]{};
   DWORD got = 0;
   const BOOL read = ReadFile(file, text, sizeof(text) - 1, &got, nullptr);
   CloseHandle(file);
   if (read == FALSE) return 0;

   const char *key = strstr(text, "accent=");
   if (key == nullptr) return 0;
   key += 7;
   std::uint32_t value = 0;
   int digits = 0;
   while (digits < 6 && key[digits] != 0) {
      const char ch = key[digits];
      std::uint32_t nibble = 0;
      if (ch >= '0' && ch <= '9') nibble = static_cast<std::uint32_t>(ch - '0');
      else if (ch >= 'a' && ch <= 'f') nibble = static_cast<std::uint32_t>(ch - 'a' + 10);
      else if (ch >= 'A' && ch <= 'F') nibble = static_cast<std::uint32_t>(ch - 'A' + 10);
      else break;
      value = (value << 4) | nibble;
      ++digits;
   }
   if (digits != 6) return 0;
   cached = 0xFF000000u | value;
   return cached;
}

const Palette kDefaultPalette = {
   ImVec4(0.90f, 0.89f, 0.92f, 1.0f), ImVec4(0.77f, 0.76f, 0.80f, 1.0f),
   ImVec4(0.69f, 0.78f, 1.0f, 1.0f), ImVec4(0.4f, 0.85f, 0.55f, 1.0f),
   ImVec4(1.0f, 0.75f, 0.35f, 1.0f), ImVec4(1.0f, 0.70f, 0.67f, 1.0f),
};
}

ImVec4 material_color(std::uint32_t argb)
{
   return ImVec4(static_cast<float>((argb >> 16) & 255) / 255.0f,
      static_cast<float>((argb >> 8) & 255) / 255.0f, static_cast<float>(argb & 255) / 255.0f, 1.0f);
}

// Crisp BLOWOUT Material 3 obsidian neutral steps blended with a subtle whisper of the
// HCT seed hue so dark surfaces stay clean deep slate/obsidian (never muddy brown) and
// light surfaces stay crisp alabaster/white matching the Launcher.
void apply_tonal_surfaces(MSMaterialScheme &scheme, Tone tone, std::uint32_t seed)
{
   auto tint = [seed](std::uint32_t base, float amount) {
      return ms_material_blend(base, seed, amount);
   };

   if (tone == Tone::light) {
      scheme.background                = tint(0xFFF3F5FAu, 0.02f);
      scheme.surface                   = tint(0xFFF3F5FAu, 0.02f);
      scheme.surface_dim               = tint(0xFFEAEFF7u, 0.03f);
      scheme.surface_container_lowest  = tint(0xFFF3F5FAu, 0.02f);
      scheme.surface_container_low     = tint(0xFFFFFFFFu, 0.01f);
      scheme.surface_container         = tint(0xFFEEF1F7u, 0.025f);
      scheme.surface_container_high    = tint(0xFFE3E7F1u, 0.03f);
      scheme.surface_container_highest = tint(0xFFD6DCE9u, 0.035f);
      scheme.on_surface                = 0xFF12151Eu;
      scheme.on_surface_variant        = 0xFF4C5569u;
      scheme.outline                   = 0xFF8C95AAu;
      scheme.outline_variant           = 0xFFC8CFDEu;
      return;
   }

   if (tone == Tone::black) {
      scheme.background                = 0xFF000000u;
      scheme.surface                   = tint(0xFF050608u, 0.02f);
      scheme.surface_dim               = 0xFF000000u;
      scheme.surface_container_lowest  = 0xFF000000u;
      scheme.surface_container_low     = tint(0xFF0B0C10u, 0.03f);
      scheme.surface_container         = tint(0xFF12141Au, 0.035f);
      scheme.surface_container_high    = tint(0xFF191C24u, 0.04f);
      scheme.surface_container_highest = tint(0xFF222631u, 0.045f);
   } else if (tone == Tone::midnight) {
      scheme.background                = tint(0xFF04060Du, 0.03f);
      scheme.surface                   = tint(0xFF060913u, 0.03f);
      scheme.surface_dim               = tint(0xFF04060Du, 0.03f);
      scheme.surface_container_lowest  = tint(0xFF04060Du, 0.03f);
      scheme.surface_container_low     = tint(0xFF0B0F1Bu, 0.04f);
      scheme.surface_container         = tint(0xFF121829u, 0.045f);
      scheme.surface_container_high    = tint(0xFF192138u, 0.05f);
      scheme.surface_container_highest = tint(0xFF222C49u, 0.055f);
   } else {
      // Default Charcoal — exact BLOWOUT obsidian surface stepping.
      scheme.background                = tint(0xFF080A0Fu, 0.03f);
      scheme.surface                   = tint(0xFF0A0C12u, 0.035f);
      scheme.surface_dim               = tint(0xFF080A0Fu, 0.03f);
      scheme.surface_container_lowest  = tint(0xFF080A0Fu, 0.03f);
      scheme.surface_container_low     = tint(0xFF11141Cu, 0.045f);
      scheme.surface_container         = tint(0xFF171B26u, 0.05f);
      scheme.surface_container_high    = tint(0xFF1F2433u, 0.055f);
      scheme.surface_container_highest = tint(0xFF282E40u, 0.06f);
   }

   scheme.on_surface         = 0xFFF4F6FCu;
   scheme.on_surface_variant = 0xFF9DA6BCu;
   scheme.outline            = 0xFF555E74u;
   scheme.outline_variant    = 0xFF2D3446u;
}

const MSMaterialScheme &material_scheme(const Prefs &prefs)
{
   auto channel = [](float value) { return static_cast<std::uint32_t>(std::clamp(value, 0.0f, 1.0f) * 255.0f + 0.5f); };
   const std::uint32_t seed = prefs.accent_enabled ? 0xFF000000u | (channel(prefs.accent[0]) << 16)
      | (channel(prefs.accent[1]) << 8) | channel(prefs.accent[2])
      : (launcher_accent() != 0 ? launcher_accent() : 0xFFE86878u);
   const bool dark = prefs.tone != Tone::light;
   static std::uint32_t previous_seed = 0;
   static bool previous_dark = false;
   static Tone previous_tone = Tone::charcoal;
   static MSMaterialScheme scheme{};
   if (seed != previous_seed || dark != previous_dark || prefs.tone != previous_tone) {
      scheme = ms_material_scheme(seed, dark);
      apply_tonal_surfaces(scheme, prefs.tone, seed);
      previous_seed = seed;
      previous_dark = dark;
      previous_tone = prefs.tone;
   }
   return scheme;
}

ImVec4 accent_color(const Prefs &prefs) { return material_color(material_scheme(prefs).primary); }

void theme_colors(const Prefs &prefs, ImVec4 *colors)
{
   const auto &role = material_scheme(prefs);
   const ImVec4 text = material_color(role.on_surface);
   const ImVec4 secondary = material_color(role.on_surface_variant);
   const ImVec4 accent = material_color(role.primary);
   auto layer = [&role](std::uint32_t base, float amount) {
      return material_color(ms_material_blend(base, role.on_surface, amount));
   };
   for (int i = 0; i < ImGuiCol_COUNT; ++i) colors[i] = text;
   colors[ImGuiCol_Text] = text;
   colors[ImGuiCol_TextDisabled] = secondary;
   colors[ImGuiCol_WindowBg] = material_color(role.surface_container_low);
   colors[ImGuiCol_ChildBg] = ImVec4(0, 0, 0, 0);
   colors[ImGuiCol_PopupBg] = material_color(role.surface_container_high);
   colors[ImGuiCol_Border] = material_color(role.outline_variant);
   colors[ImGuiCol_BorderShadow] = ImVec4(0, 0, 0, 0);
   colors[ImGuiCol_FrameBg] = material_color(role.surface_container_highest);
   colors[ImGuiCol_FrameBgHovered] = layer(role.surface_container_highest, kMSStateHover);
   colors[ImGuiCol_FrameBgActive] = layer(role.surface_container_highest, kMSStatePressed);
   colors[ImGuiCol_TitleBg] = material_color(role.surface_container_low);
   colors[ImGuiCol_TitleBgActive] = material_color(role.surface_container_low);
   colors[ImGuiCol_TitleBgCollapsed] = material_color(role.surface);
   colors[ImGuiCol_MenuBarBg] = material_color(role.surface_container);
   colors[ImGuiCol_ScrollbarBg] = ImVec4(0, 0, 0, 0);
   colors[ImGuiCol_ScrollbarGrab] = material_color(role.outline);
   colors[ImGuiCol_ScrollbarGrabHovered] = secondary;
   colors[ImGuiCol_ScrollbarGrabActive] = accent;
   colors[ImGuiCol_CheckMark] = accent;
   colors[ImGuiCol_SliderGrab] = accent;
   colors[ImGuiCol_SliderGrabActive] = accent;
   colors[ImGuiCol_Button] = material_color(role.secondary_container);
   colors[ImGuiCol_ButtonHovered] = layer(role.secondary_container, kMSStateHover * 1.3f);
   colors[ImGuiCol_ButtonActive] = layer(role.secondary_container, kMSStatePressed * 1.3f);
   colors[ImGuiCol_Header] = material_color(role.secondary_container);
   colors[ImGuiCol_HeaderHovered] = layer(role.surface_container_high, kMSStateHover);
   colors[ImGuiCol_HeaderActive] = layer(role.surface_container_high, kMSStatePressed);
   colors[ImGuiCol_Separator] = material_color(role.outline_variant);
   colors[ImGuiCol_SeparatorHovered] = accent;
   colors[ImGuiCol_SeparatorActive] = accent;
   colors[ImGuiCol_ResizeGrip] = ImVec4(0, 0, 0, 0);
   colors[ImGuiCol_ResizeGripHovered] = accent;
   colors[ImGuiCol_ResizeGripActive] = accent;
   colors[ImGuiCol_Tab] = material_color(role.surface_container);
   colors[ImGuiCol_TabHovered] = material_color(role.secondary_container);
   colors[ImGuiCol_TabSelected] = material_color(role.secondary_container);
   colors[ImGuiCol_TabSelectedOverline] = accent;
   colors[ImGuiCol_TabDimmed] = material_color(role.surface_container_low);
   colors[ImGuiCol_TabDimmedSelected] = material_color(role.surface_container);
   colors[ImGuiCol_TabDimmedSelectedOverline] = accent;
   colors[ImGuiCol_PlotLines] = accent;
   colors[ImGuiCol_PlotLinesHovered] = material_color(role.tertiary);
   colors[ImGuiCol_PlotHistogram] = accent;
   colors[ImGuiCol_PlotHistogramHovered] = material_color(role.tertiary);
   colors[ImGuiCol_TextSelectedBg] = material_color(role.secondary_container);
   colors[ImGuiCol_TableHeaderBg] = material_color(role.surface_container_high);
   colors[ImGuiCol_TableBorderStrong] = material_color(role.outline_variant);
   colors[ImGuiCol_TableBorderLight] = material_color(role.outline_variant);
   colors[ImGuiCol_TableRowBg] = ImVec4(0, 0, 0, 0);
   colors[ImGuiCol_TableRowBgAlt] = material_color(role.surface_container);
   colors[ImGuiCol_TextLink] = accent;
   colors[ImGuiCol_InputTextCursor] = accent;
   colors[ImGuiCol_NavCursor] = accent;
   colors[ImGuiCol_DragDropTarget] = accent;
   colors[ImGuiCol_DockingPreview] = material_color(role.primary_container);
   colors[ImGuiCol_DockingEmptyBg] = material_color(role.surface);
   colors[ImGuiCol_ModalWindowDimBg] = ImVec4(0, 0, 0, 0.4f);
   colors[ImGuiCol_NavWindowingDimBg] = ImVec4(0, 0, 0, 0.25f);
   colors[ImGuiCol_NavWindowingHighlight] = secondary;
}

const Palette &palette() { return g_active_palette ? *g_active_palette : kDefaultPalette; }

ThemeScope::ThemeScope(const Prefs &prefs) : palette_(kDefaultPalette)
{
   const auto &role = material_scheme(prefs);
   const bool dark = prefs.tone != Tone::light;
   palette_.text = material_color(role.on_surface);
   palette_.text_disabled = material_color(role.on_surface_variant);
   palette_.accent = material_color(role.primary);
   palette_.success = dark ? ImVec4(0.373f, 0.878f, 0.651f, 1.0f) : ImVec4(0.07f, 0.5f, 0.27f, 1.0f);
   palette_.warning = dark ? ImVec4(0.949f, 0.761f, 0.361f, 1.0f) : ImVec4(0.62f, 0.38f, 0.0f, 1.0f);
   palette_.danger = dark ? ImVec4(1.0f, 0.490f, 0.490f, 1.0f) : material_color(role.error);
   previous_ = g_active_palette;
   g_active_palette = &palette_;
   ImVec4 colors[ImGuiCol_COUNT];
   theme_colors(prefs, colors);
   for (int i = 0; i < ImGuiCol_COUNT; ++i) ImGui::PushStyleColor(i, colors[i]);
   pushed_colors_ = ImGuiCol_COUNT;
   const float dp = ImGui::GetFontSize() / 16.0f;
   ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 22.0f * dp * prefs.rounding);
   ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);
   ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(12.0f * dp, 7.5f * dp));
   ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, 11.0f * dp * prefs.rounding);
   ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize, 0.0f);
   ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(8.0f * dp, 8.5f * dp));
   ImGui::PushStyleVar(ImGuiStyleVar_ItemInnerSpacing, ImVec2(6.0f * dp, 4.0f * dp));
   ImGui::PushStyleVar(ImGuiStyleVar_IndentSpacing, 18.0f * dp);
   ImGui::PushStyleVar(ImGuiStyleVar_ScrollbarSize, 4.5f * dp);
   ImGui::PushStyleVar(ImGuiStyleVar_ScrollbarRounding, 3.0f * dp);
   ImGui::PushStyleVar(ImGuiStyleVar_GrabMinSize, 14.0f * dp);
   ImGui::PushStyleVar(ImGuiStyleVar_GrabRounding, 14.0f * dp);
   ImGui::PushStyleVar(ImGuiStyleVar_PopupRounding, 14.0f * dp * prefs.rounding);
   ImGui::PushStyleVar(ImGuiStyleVar_PopupBorderSize, 1.0f);
   ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, 18.0f * dp * prefs.rounding);
   ImGui::PushStyleVar(ImGuiStyleVar_ChildBorderSize, 0.0f);
   pushed_vars_ = 16;
}

ThemeScope::~ThemeScope()
{
   ImGui::PopStyleVar(pushed_vars_);
   ImGui::PopStyleColor(pushed_colors_);
   g_active_palette = previous_;
}

bool material_button(const char *label, const ImVec2 &size)
{
   const ImVec2 pad = ImGui::GetStyle().FramePadding;
   const ImVec2 text_sz = ImGui::CalcTextSize(label, nullptr, true);
   const float w = size.x > 0.0f ? size.x : (text_sz.x + pad.x * 2.0f);
   const float h = size.y > 0.0f ? size.y : ImGui::GetFrameHeight();
   const ImVec2 origin = ImGui::GetCursorScreenPos();
   const ShellSurface surface = shell_current_surface();
   const float dp = ImGui::GetFontSize() / 16.0f;
   const float radius = std::clamp(11.0f * dp * surface.rounding, 0.0f, h * 0.5f);
   ImDrawList *draw = ImGui::GetWindowDrawList();
   const ImVec2 end(origin.x + w, origin.y + h);
   shell_gradient_fill(draw, origin, end, surface.button, radius, 0, true, 0.24f);
   const ImVec4 border = surface.dark ? ImVec4(1.0f, 1.0f, 1.0f, 0.08f)
                                      : ImVec4(surface.outline.x, surface.outline.y, surface.outline.z, 0.28f);
   draw->AddRect(origin, end, ImGui::GetColorU32(border), radius, 0, 1.0f);

   ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, radius);
   ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize, 0.0f);
   ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.0f, 0.0f, 0.0f, 0.0f));
   ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(surface.on_button.x, surface.on_button.y, surface.on_button.z, kMSStateHover));
   ImGui::PushStyleColor(ImGuiCol_ButtonActive, ImVec4(surface.on_button.x, surface.on_button.y, surface.on_button.z, kMSStatePressed));
   const bool pressed = ImGui::Button(label, ImVec2(w, h));
   ImGui::PopStyleColor(3);
   ImGui::PopStyleVar(2);
   return pressed;
}

}
