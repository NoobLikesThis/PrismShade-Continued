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

// The depth the effects sample has to be the client's own depth buffer, not a
// reconstruction: a regenerated surface turns every mesh into a slab.  ReShade
// already resolves that buffer for the textures it declares with the DEPTH
// semantic, so the view bound there this frame is read back and left alone.
// Only when no loaded effect declares DEPTH does this bind the overlay's own
// depth, and then it says so in the log.
struct RealDepthProbe {
   reshade::api::resource_view view{};
};

void consider_depth_texture(reshade::api::effect_runtime *runtime,
   reshade::api::effect_texture_variable variable, void *user_data)
{
   auto *probe = static_cast<RealDepthProbe *>(user_data);
   if (probe == nullptr || probe->view.handle != 0) return;
   char semantic[64]{};
   size_t size = sizeof(semantic);
   if (!runtime->get_annotation_string_from_texture_variable(variable, "semantic", semantic, &size)) return;
   if (_stricmp(semantic, "DEPTH") != 0) return;
   reshade::api::resource_view bound{};
   runtime->get_texture_binding(variable, &bound, nullptr);
   if (bound.handle != 0) probe->view = bound;
}

void bind_overlay_depth(reshade::api::effect_runtime *runtime, reshade::api::command_list *,
   reshade::api::resource_view, reshade::api::resource_view)
{
   static bool logged_real = false;
   static bool logged_bound = false;
   static bool logged_missing = false;

   // Real depth first, always.  Overwriting this is what produced blocky depth:
   // the effects then sampled a regenerated surface instead of the client's own.
   RealDepthProbe real;
   runtime->enumerate_texture_variables(nullptr, consider_depth_texture, &real);
   if (real.view.handle != 0) {
      if (!logged_real) {
         logged_real = true;
         reshade::log::message(reshade::log::level::info,
            "PrismShade: effects sample the client's own depth buffer; no reconstruction bound.");
      }
      return;
   }

   using DepthView = void *(__cdecl *)();
   static const DepthView depth_view = []() -> DepthView {
      HMODULE overlay = GetModuleHandleW(L"overlay.exe");
      if (overlay == nullptr) return nullptr;
      return reinterpret_cast<DepthView>(GetProcAddress(overlay, "PrismShadeOverlayDepthView"));
   }();
   void *view = depth_view == nullptr ? nullptr : depth_view();
   if (view == nullptr) {
      if (!logged_missing) {
         logged_missing = true;
         reshade::log::message(reshade::log::level::warning,
            "PrismShade: no DEPTH texture in the loaded effects and no overlay depth; effects keep ReShade's own selection.");
      }
      return;
   }
   if (!logged_bound) {
      logged_bound = true;
      reshade::log::message(reshade::log::level::info,
         "PrismShade: no effect declared DEPTH; bound the overlay depth as a stand-in.");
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
