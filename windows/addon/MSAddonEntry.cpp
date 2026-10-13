#include <filesystem>

#include "MSMenu.h"

// What ReShade shows for the add-on on its Add-ons page.
extern "C" {
__declspec(dllexport) const char *NAME = "PrismShade";
__declspec(dllexport) const char *DESCRIPTION =
   "The PrismShade menu: the effects the preset uses, their settings and the preset picker, in one window.";
__declspec(dllexport) const char *WEBSITE = "https://github.com/prism-shader/Windows-prism-shade";
}

namespace {

constexpr const char *kOverlayTitle = "PrismShade";

void draw_overlay(reshade::api::effect_runtime *runtime)
{
   prismshade::menu::draw(runtime);
}

std::filesystem::path module_directory(HMODULE module)
{
   wchar_t path[32768]{};
   const DWORD length = GetModuleFileNameW(module, path, 32768);
   bool resolved = length != 0 && length < 32768;

   return resolved ? std::filesystem::path(path).parent_path() : std::filesystem::path{};
}

}

// ReShade calls this after loading the .addon file; it is the place for the
// file work DllMain may not do. Returning false makes ReShade unload the add-on
// and log that initialization failed.
extern "C" __declspec(dllexport) bool AddonInit(HMODULE addon_module, HMODULE reshade_module)
{
   if (!reshade::register_addon(addon_module, reshade_module)) {
      return false;
   }

   prismshade::menu::initialize(module_directory(addon_module));
   reshade::register_overlay(kOverlayTitle, draw_overlay);
   reshade::log::message(reshade::log::level::info, "PrismShade menu registered; its window opens with ReShade's overlay.");

   return true;
}

extern "C" __declspec(dllexport) void AddonUninit(HMODULE addon_module, HMODULE reshade_module)
{
   reshade::unregister_overlay(kOverlayTitle, draw_overlay);
   prismshade::menu::shutdown();
   reshade::unregister_addon(addon_module, reshade_module);
}
