#include <cstddef>
#include <cstdint>
#include <filesystem>

#include "MSMenu.h"
#include "MSReShadeImGuiAbi.h"

// What ReShade shows for the add-on on its Add-ons page.
extern "C" {
__declspec(dllexport) const char *NAME = "PrismShade";
__declspec(dllexport) const char *DESCRIPTION =
   "The PrismShade menu: the effects the preset uses, their settings and the preset picker, in one window.";
__declspec(dllexport) const char *WEBSITE = "https://github.com/prism-shader/Windows-prism-shade";
}

namespace {

// ReShade only says "initialization was not successful", so each step records
// itself before it runs; the trace is deleted once the cause is known.
void trace(const char *stage)
{
   wchar_t folder[MAX_PATH]{};
   if (GetTempPathW(MAX_PATH, folder) == 0) return;
   const std::wstring file = std::wstring(folder) + L"prismshade-addon-init.txt";
   HANDLE handle = CreateFileW(file.c_str(), FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
      OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
   if (handle == INVALID_HANDLE_VALUE) return;
   DWORD written = 0;
   WriteFile(handle, stage, static_cast<DWORD>(std::strlen(stage)), &written, nullptr);
   WriteFile(handle, "\r\n", 2, &written, nullptr);
   CloseHandle(handle);
}

constexpr const char *kSwitchTabTitle = "Simple view";
constexpr const char *kFontPath = "C:\\Windows\\Fonts\\segoeui.ttf";
constexpr const char *kFontSize = "15";
constexpr const char *kTutorialDone = "4";

void draw_switch_tab(reshade::api::effect_runtime *runtime)
{
   prismshade::menu::draw_switch_tab(runtime);
}

void draw_overlay(reshade::api::effect_runtime *runtime)
{
   prismshade::menu::draw_overlay(runtime);
}

bool on_open_overlay(reshade::api::effect_runtime *runtime, bool open, reshade::api::input_source source)
{
   return prismshade::menu::on_open_overlay(runtime, open, source);
}

// The overlay writes real depth into its own D32 target, but ReShade's Generic
// Depth add-on has to guess which draw in the process carried the game's depth,
// and a game that never exposes a usable depth-stencil leaves that guess empty.
// This binds the buffer the overlay just filled to the DEPTH semantic itself, so
// any effect declaring a depth texture samples real scene depth, in every game,
// with no guess in the path. It runs immediately before the effects render, so
// it wins over whatever Generic Depth selected this frame.
void bind_overlay_depth(reshade::api::effect_runtime *runtime, reshade::api::command_list *,
   reshade::api::resource_view, reshade::api::resource_view)
{
   using DepthView = void *(__cdecl *)();
   static const DepthView depth_view = []() -> DepthView {
      HMODULE overlay = GetModuleHandleW(L"overlay.exe");
      if (overlay == nullptr) return nullptr;
      return reinterpret_cast<DepthView>(GetProcAddress(overlay, "PrismShadeOverlayDepthView"));
   }();
   static bool logged_bound = false;
   void *view = depth_view == nullptr ? nullptr : depth_view();
   if (view == nullptr) {
      // Once only: a missing export means this build of ReShade is running
      // outside the overlay, and the log should say so instead of leaving it to
      // a frame that silently has no depth.
      static bool logged_missing = false;
      if (!logged_missing) {
         logged_missing = true;
         reshade::log::message(reshade::log::level::warning,
            "PrismShade: overlay depth unavailable; effects fall back to ReShade's own depth selection.");
      }
      return;
   }
   if (!logged_bound) {
      logged_bound = true;
      reshade::log::message(reshade::log::level::info, "PrismShade: overlay depth bound to the DEPTH semantic.");
   }
   const reshade::api::resource_view handle{reinterpret_cast<std::uintptr_t>(view)};
   runtime->update_texture_bindings("DEPTH", handle, handle);
}

bool on_set_effects_state(reshade::api::effect_runtime *runtime, bool enabled)
{
   return prismshade::menu::on_set_effects_state(runtime, enabled);
}

std::filesystem::path module_directory(HMODULE module)
{
   wchar_t path[32768]{};
   const DWORD length = GetModuleFileNameW(module, path, 32768);
   bool resolved = length != 0 && length < 32768;

   return resolved ? std::filesystem::path(path).parent_path() : std::filesystem::path{};
}

bool config_names(const char *section, const char *key)
{
   std::size_t size = 0;

   return reshade::get_config_value(nullptr, section, key, nullptr, &size);
}

// ReShade reads its configuration when the effect runtime starts, after the
// add-on loaded, so a value set here applies to this run. Each is set only
// when the configuration names none, so a value the tester chose stays.
// ReShade prefixes the add-on's log lines with its name.
void apply_reshade_defaults()
{
   // The library must include effects outside the current preset.
   reshade::set_config_value(nullptr, "GENERAL", "SkipLoadingDisabledEffects", "0");
   // ReShade draws its English interface with ImGui's bitmap font, which
   // scales as blurred pixels. Segoe UI is the Windows face of the system
   // font the macOS overlay uses.
   bool font_wanted = !config_names("STYLE", "Font") && std::filesystem::exists(kFontPath);

   if (font_wanted) {
      reshade::set_config_value(nullptr, "STYLE", "Font", kFontPath);

      if (!config_names("STYLE", "FontSize")) {
         reshade::set_config_value(nullptr, "STYLE", "FontSize", kFontSize);
      }

      reshade::log::message(reshade::log::level::info, "ReShade.ini named no font; set Segoe UI 15.");
   }

   // Until its tutorial has run, ReShade keeps a banner on screen that names
   // the overlay key as the way to start it, and the key opens the simple
   // view instead.
   if (!config_names("OVERLAY", "TutorialProgress")) {
      reshade::set_config_value(nullptr, "OVERLAY", "TutorialProgress", kTutorialDone);
      reshade::log::message(reshade::log::level::info, "Marked ReShade's tutorial as done; the overlay key opens the simple view.");
   }
}

}

// ReShade calls this after loading the .addon file; it is the place for the
// file work DllMain may not do. Returning false makes ReShade unload the add-on
// and log that initialization failed.
extern "C" __declspec(dllexport) bool AddonInit(HMODULE addon_module, HMODULE reshade_module)
{
   trace("enter");
   if (!reshade::register_addon(addon_module, reshade_module)) {
      trace("register_addon failed");
      return false;
   }
   trace("register_addon ok");

   if (!prismshade::menu::bind_reshade_imgui_abi()) {
      reshade::log::message(reshade::log::level::error, "ImGui ABI initialization failed: required vector-return functions are missing.");
      reshade::unregister_addon(addon_module, reshade_module);
      return false;
   }

   trace("imgui abi ok");
   prismshade::menu::initialize(module_directory(addon_module));
   trace("menu initialized");
   apply_reshade_defaults();
   trace("defaults applied");
   reshade::register_event<reshade::addon_event::init_effect_runtime>(prismshade::menu::initialize_runtime);
   reshade::register_event<reshade::addon_event::destroy_effect_runtime>(prismshade::menu::destroy_runtime);
   reshade::register_event<reshade::addon_event::reshade_overlay>(draw_overlay);
   reshade::register_event<reshade::addon_event::reshade_begin_effects>(bind_overlay_depth);
   reshade::register_event<reshade::addon_event::reshade_open_overlay>(on_open_overlay);
   reshade::register_event<reshade::addon_event::reshade_set_effects_state>(on_set_effects_state);
   reshade::register_overlay(kSwitchTabTitle, draw_switch_tab);
   reshade::log::message(reshade::log::level::info, "PrismShade menu registered; the overlay key opens its simple view, and the Simple view tab in ReShade's window returns to it.");

   return true;
}

extern "C" __declspec(dllexport) void AddonUninit(HMODULE addon_module, HMODULE reshade_module)
{
   reshade::unregister_overlay(kSwitchTabTitle, draw_switch_tab);
   reshade::unregister_event<reshade::addon_event::reshade_set_effects_state>(on_set_effects_state);
   reshade::unregister_event<reshade::addon_event::reshade_open_overlay>(on_open_overlay);
   reshade::unregister_event<reshade::addon_event::reshade_begin_effects>(bind_overlay_depth);
   reshade::unregister_event<reshade::addon_event::reshade_overlay>(draw_overlay);
   reshade::unregister_event<reshade::addon_event::destroy_effect_runtime>(prismshade::menu::destroy_runtime);
   reshade::unregister_event<reshade::addon_event::init_effect_runtime>(prismshade::menu::initialize_runtime);
   prismshade::menu::shutdown();
   reshade::unregister_addon(addon_module, reshade_module);
}
