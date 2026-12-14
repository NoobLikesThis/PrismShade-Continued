#include <cstddef>
#include <cstdint>
#include <filesystem>

#include "MSMenu.h"
#include "MSReShadeImGuiAbi.h"
#include "MSWindowsHost.h"
#include "../proxy/MSProxyDepth.h"
#include "MSDepthVerify.h"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <d3d11.h>
#include <tlhelp32.h>

// What ReShade shows for the add-on on its Add-ons page.
extern "C" {
__declspec(dllexport) const char *NAME = "PrismShade";
__declspec(dllexport) const char *DESCRIPTION =
   "The PrismShade menu: the effects the preset uses, their settings and the preset picker, in one window.";
__declspec(dllexport) const char *WEBSITE = "https://github.com/prism-shader/Windows-prism-shade";
}

namespace {

// The overlay's depth handoff. The add-on and the overlay are the same process,
// so this name is what the host module is found by, whatever the file is called.
constexpr char kOverlayDepthExport[] = "PrismShadeOverlayDepthView";
constexpr char kOverlayDepthSharedExport[] = "PrismShadeOverlayDepthShared";

bool carries_depth_export(HMODULE module)
{
   return module != nullptr && GetProcAddress(module, kOverlayDepthExport) != nullptr;
}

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

namespace {
// Session flag + the stub's own-UI entry, both read from disk because the mapped
// image cannot be enumerated from here. Cached: two file reads a second at most.
std::wstring own_ui_directory()
{
   wchar_t path[MAX_PATH]{};
   HMODULE self = nullptr;
   if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS
          | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
          reinterpret_cast<LPCWSTR>(&own_ui_directory), &self) == FALSE) return {};
   if (GetModuleFileNameW(self, path, MAX_PATH) == 0) return {};
   if (wchar_t *slash = wcsrchr(path, L'\\')) *slash = 0;
   return path;
}

bool session_own_ui()
{
   static bool cached = false;
   static ULONGLONG read_at = 0;
   const ULONGLONG now = GetTickCount64();
   if (now - read_at < 1000) return cached;
   read_at = now;
   cached = false;
   const std::wstring folder = own_ui_directory();
   if (folder.empty()) return false;
   const std::wstring file = folder + L"\\Session.ini";
   HANDLE handle = CreateFileW(file.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
      nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
   if (handle == INVALID_HANDLE_VALUE) return false;
   char text[512]{};
   DWORD got = 0;
   const BOOL ok = ReadFile(handle, text, sizeof(text) - 1, &got, nullptr);
   CloseHandle(handle);
   cached = ok && strstr(text, "ui=own") != nullptr;
   return cached;
}

using OwnUiEntry = int (*)(int);

OwnUiEntry own_ui_entry()
{
   static OwnUiEntry cached = nullptr;
   static ULONGLONG read_at = 0;
   const ULONGLONG now = GetTickCount64();
   if (now - read_at < 2000) return cached;
   read_at = now;
   cached = nullptr;
   wchar_t base[MAX_PATH]{};
   if (GetEnvironmentVariableW(L"LOCALAPPDATA", base, MAX_PATH) == 0) return nullptr;
   wchar_t file[MAX_PATH]{};
   swprintf_s(file, L"%s\\PrismShade\\ownui.txt", base);
   HANDLE handle = CreateFileW(file, GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
      FILE_ATTRIBUTE_NORMAL, nullptr);
   if (handle == INVALID_HANDLE_VALUE) return nullptr;
   char text[64]{};
   DWORD got = 0;
   const BOOL ok = ReadFile(handle, text, sizeof(text) - 1, &got, nullptr);
   CloseHandle(handle);
   if (ok == FALSE) return nullptr;
   // The file is "<pid> <hex address>" and only this process's stub counts; a file
   // left by an earlier session has a different pid and a dead address.
   unsigned long pid = 0;
   unsigned long long address = 0;
   if (sscanf_s(text, "%lu %llx", &pid, &address) != 2
       || pid != static_cast<unsigned long>(GetCurrentProcessId()) || address == 0) return nullptr;
   cached = reinterpret_cast<OwnUiEntry>(static_cast<std::uintptr_t>(address));
   return cached;
}
}
void draw_overlay(reshade::api::effect_runtime *runtime)
{
   // Own UI: the stub paints the menu with its own shaders on the client's device,
   // and ImGui's menu is not drawn at all. This is the switch the whole change
   // hangs on, so it logs what it did.
   if (session_own_ui()) {
      static ULONGLONG logged_at = 0;
      const OwnUiEntry entry = own_ui_entry();
      const int painted = entry != nullptr ? entry(0) : 0;
      if (GetTickCount64() - logged_at >= 1000) {
         logged_at = GetTickCount64();
         char line[160]{};
         _snprintf_s(line, sizeof(line), _TRUNCATE, "OWNUI layer=own tab=effects painted=%d entry=%p",
            painted, reinterpret_cast<void *>(entry));
         reshade::log::message(reshade::log::level::info, line);
      }
      return;
   }
   prismshade::menu::draw_overlay(runtime);
}

void tell_overlay_driver_depth(bool expose);

bool on_open_overlay(reshade::api::effect_runtime *runtime, bool open, reshade::api::input_source source)
{
   const bool result = prismshade::menu::on_open_overlay(runtime, open, source);
   // Opening our overlay used to hand the frame back to ReShade: the preset that
   // loads with the page turns effects on, which withholds the depth attachment
   // Ansel's filters were sampling. While NvCamera64 is armed, an overlay open
   // keeps ReShade off and the attachment exposed; the menu's Effects switch is
   // still the explicit override.
   if (open && runtime != nullptr && GetModuleHandleW(L"NvCamera64.dll") != nullptr) {
      if (runtime->get_effects_state()) {
         runtime->set_effects_state(false);
      }
      tell_overlay_driver_depth(true);
   }
   return result;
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

// Named lookups first: the shipped effect library's depth textures are known by
// name, and a direct find does not depend on the enumeration callback running
// for every loaded effect.  Enumeration is the fallback for a renamed effect.
reshade::api::resource_view named_depth(reshade::api::effect_runtime *runtime)
{
   static const char *const effects[] = {"DisplayDepth.fx", "SuperDepth3D.fx", "Depth_Cues.fx"};
   static const char *const variables[] = {"DepthBuffer", "DEPTH", "Depth"};
   for (const char *effect : effects) {
      for (const char *variable : variables) {
         const auto handle = runtime->find_texture_variable(effect, variable);
         if (handle.handle == 0) continue;
         reshade::api::resource_view bound{};
         runtime->get_texture_binding(handle, &bound, nullptr);
         if (bound.handle != 0) return bound;
      }
   }
   return {};
}

// Publishes the client's own depth for the external host.  When ReShade is the
// client's dxgi.dll, this add-on runs inside the client and the surface it
// samples is already resolved there, so the whole in-client footprint is a
// texture copy: no mapped image, no remote thread, no code patch, no
// method-table write.  Gated to the game process so the overlay's own ReShade
// never pays for the copy, and rate-limited because the host reads at frame
// pace and a copy per effect pass would be waste.
constexpr unsigned long long kPublishIntervalMs = 50;

void publish_real_depth(reshade::api::effect_runtime *runtime, reshade::api::resource_view view)
{
   // The client's own library is the reliable marker: the exe name varies with
   // bootstrappers and renames, the library is always beside and inside it.
   // eurotrucks2.exe is deliberately NOT a marker - that name belongs to the
   // overlay, not to the game, so matching it here would let the add-on publish
   // from the wrong process.
   static const bool in_client = GetModuleHandleW(L"RobloxPlayerBeta.exe") != nullptr
      || GetModuleHandleW(L"RobloxPlayerBeta.dll") != nullptr;
   if (!in_client || view.handle == 0) return;

   static unsigned long long last = 0;
   const unsigned long long now = GetTickCount64();
   if (last != 0 && now - last < kPublishIntervalMs) return;

   reshade::api::device *device = runtime->get_device();
   if (device == nullptr) return;
   reshade::api::command_queue *queue = runtime->get_command_queue();
   if (queue == nullptr) return;
   const reshade::api::resource surface = device->get_resource_from_view(view);
   if (surface.handle == 0) return;

   auto *native_device = reinterpret_cast<ID3D11Device *>(device->get_native());
   auto *native_commands = reinterpret_cast<ID3D11DeviceContext *>(queue->get_native());
   auto *native_surface = reinterpret_cast<ID3D11Texture2D *>(surface.handle);
   if (native_device == nullptr || native_commands == nullptr || native_surface == nullptr) return;

   // Nothing is published until the surface passes the scene test: a cleared
   // depth buffer is finite, well-formed and useless, and the host cannot tell
   // it apart from a real one once it is in the shared section.
   if (!prismshade::windows::verify_scene_depth(native_device, native_commands, native_surface)) {
      static bool logged_empty = false;
      if (!logged_empty) {
         logged_empty = true;
         reshade::log::message(reshade::log::level::info,
            "PrismShade: depth surface chosen but no scene depth in it yet; not publishing.");
      }
      return;
   }

   static unsigned long long frame = 0;
   if (prismshade::windows::proxy_depth_capture(native_device, native_commands, native_surface, ++frame)) {
      last = now;
   }
}

void bind_overlay_depth(reshade::api::effect_runtime *runtime, reshade::api::command_list *,
   reshade::api::resource_view, reshade::api::resource_view)
{
   static bool logged_real = false;
   static bool logged_bound = false;
   static bool logged_missing = false;
   static bool logged_shared = false;

   struct HostDepth {
      void *(__cdecl *view)() = nullptr;
      int (__cdecl *shared)() = nullptr;
   };

   // The overlay hosts this add-on, and its file name is a build option:
   // eurotrucks2.exe is what the NVIDIA app resolves a profile for, while an
   // older kit shipped overlay.exe. Resolve the host by the export it carries -
   // its main module first, then every loaded module - so neither name is
   // load-bearing and a rename cannot silently drop the handoff.
   static const HostDepth host = []() -> HostDepth {
      HostDepth found{};
      HMODULE module = GetModuleHandleW(nullptr);
      if (!carries_depth_export(module)) {
         module = nullptr;
         HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPMODULE, GetCurrentProcessId());
         if (snapshot != INVALID_HANDLE_VALUE) {
            MODULEENTRY32W entry{};
            entry.dwSize = sizeof(entry);
            for (BOOL more = Module32FirstW(snapshot, &entry); more; more = Module32NextW(snapshot, &entry)) {
               if (carries_depth_export(entry.hModule)) {
                  module = entry.hModule;
                  break;
               }
            }
            CloseHandle(snapshot);
         }
      }
      if (module == nullptr) return found;
      found.view = reinterpret_cast<void *(__cdecl *)()>(GetProcAddress(module, kOverlayDepthExport));
      found.shared = reinterpret_cast<int (__cdecl *)()>(GetProcAddress(module, kOverlayDepthSharedExport));
      return found;
   }();

   // The client's own surface, when the overlay has one, is the real depth: it is the
   // game's buffer, not a reconstruction and not ReShade's copy. Binding it first is
   // what makes depth effects work on a machine where generic depth resolves a stale
   // texture - the difference seen on the L4 VM.
   if (host.shared != nullptr && host.view != nullptr && host.shared() != 0) {
      void *view = host.view();
      if (view != nullptr) {
         if (!logged_shared) {
            logged_shared = true;
            reshade::log::message(reshade::log::level::info,
               "PrismShade: bound the client's own shared depth to DEPTH.");
         }
         const reshade::api::resource_view handle{reinterpret_cast<std::uintptr_t>(view)};
         runtime->update_texture_bindings("DEPTH", handle, handle);
         return;
      }
   }

   // Otherwise real depth first. Overwriting a resolved texture produced blocky
   // depth when the overlay had only a regenerated surface to offer.
   reshade::api::resource_view real = named_depth(runtime);
   if (real.handle == 0) {
      RealDepthProbe enumerated;
      runtime->enumerate_texture_variables(nullptr, consider_depth_texture, &enumerated);
      real = enumerated.view;
   }
   if (real.handle != 0) {
      publish_real_depth(runtime, real);
      if (!logged_real) {
         logged_real = true;
         reshade::log::message(reshade::log::level::info,
            "PrismShade: effects sample the client's own depth buffer; no reconstruction bound.");
      }
      return;
   }

   void *view = host.view == nullptr ? nullptr : host.view();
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

// Tells the overlay whether the frame's depth attachment may be left bound for
// the driver's post-processing. ReShade's effects and the driver's filter module
// are both full-screen chains hooked to this swapchain; running both pays twice.
void tell_overlay_driver_depth(bool expose)
{
   const UINT message = RegisterWindowMessageW(prismshade::windows::OverlayMessage);
   if (message == 0) return;
   const HWND window = FindWindowW(prismshade::windows::RendererWindowClass, nullptr);
   if (window == nullptr) return;
   PostMessageW(window, message, prismshade::windows::OverlayDriverDepth, expose ? 1 : 0);
}

bool on_set_effects_state(reshade::api::effect_runtime *runtime, bool enabled)
{
   const bool result = prismshade::menu::on_set_effects_state(runtime, enabled);
   // While our page is on screen, a preset turning effects on must not withhold
   // Ansel's depth. Event-driven: only state changes send a message, so there is
   // no per-frame fight and no frame cost.
   const bool nvcamera = GetModuleHandleW(L"NvCamera64.dll") != nullptr;
   const bool our_page = prismshade::menu::ui_open();
   tell_overlay_driver_depth((nvcamera && our_page) || !enabled);
   return result;
}

// NVIDIA's filter module and ReShade are two full-screen effect chains hooked to
// the same swapchain. Running both costs both, but switching ReShade off by
// itself reads as "my effects are gone" on every launch, so the two are kept
// exclusive without deciding for the person: whichever state Effects is in wins,
// and the overlay is told which one that is.
void on_init_effects_state(reshade::api::effect_runtime *runtime)
{
   static bool told = false;
   if (told || runtime == nullptr) return;
   told = true;
   // NvCamera64 is injected into this process when the driver has Ansel armed for
   // it. Its filters and ReShade are both full-screen chains on this swapchain, so
   // ReShade starts off and the overlay keeps its depth attachment bound: that
   // attachment carries our shared scene depth, which is the depth Ansel's filters
   // sample. The menu's Effects switch turns ReShade back on and withholds it.
   if (GetModuleHandleW(L"NvCamera64.dll") != nullptr && runtime->get_effects_state()) {
      runtime->set_effects_state(false);
      reshade::log::message(reshade::log::level::info,
         "PrismShade: NvCamera64 is in this process, so ReShade effects start off and the "
         "frame's depth attachment is exposed to the driver's filters.");
   }
   tell_overlay_driver_depth(!runtime->get_effects_state());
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
   reshade::register_event<reshade::addon_event::init_effect_runtime>(on_init_effects_state);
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
   reshade::unregister_event<reshade::addon_event::init_effect_runtime>(on_init_effects_state);
   reshade::unregister_event<reshade::addon_event::init_effect_runtime>(prismshade::menu::initialize_runtime);
   prismshade::menu::shutdown();
   reshade::unregister_addon(addon_module, reshade_module);
}
