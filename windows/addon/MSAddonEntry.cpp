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

namespace prismshade::menu {
void on_effects_reloaded(reshade::api::effect_runtime *runtime);
}

namespace {

reshade::api::effect_runtime *g_effects_runtime = nullptr;
volatile LONG g_effects_runs = 0;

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

void draw_overlay(reshade::api::effect_runtime *runtime)
{
   prismshade::menu::draw_overlay(runtime);
}

void tell_overlay_driver_depth(bool expose);

bool on_open_overlay(reshade::api::effect_runtime *runtime, bool open, reshade::api::input_source source)
{
   // The menu opens over the running effect chain; it never changes the effect
   // state. Ansel's depth stays exposed independently of ReShade's state.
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

// The shared client's-own depth binding persists across frames; ReShade needs
// the update again only when the view changes or effects are reloaded.
struct SharedDepthBinding {
   reshade::api::effect_runtime *runtime = nullptr;
   reshade::api::resource_view view{};
   bool bound = false;
};
SharedDepthBinding shared_depth_binding;

void reset_shared_depth_binding(reshade::api::effect_runtime *)
{
   shared_depth_binding.runtime = nullptr;
   shared_depth_binding.view = reshade::api::resource_view{};
   shared_depth_binding.bound = false;
}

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
   InterlockedIncrement(&g_effects_runs);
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
         bool unchanged = shared_depth_binding.bound && shared_depth_binding.runtime == runtime
            && shared_depth_binding.view.handle == handle.handle;

         if (!unchanged) {
            runtime->update_texture_bindings("DEPTH", handle, handle);
            shared_depth_binding.runtime = runtime;
            shared_depth_binding.view = handle;
            shared_depth_binding.bound = true;
         }
         return;
      }
   }

   // No shared view this frame: the next shared binding must rebind.
   shared_depth_binding.runtime = nullptr;
   shared_depth_binding.view = reshade::api::resource_view{};
   shared_depth_binding.bound = false;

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

// The depth attachment stays exposed for the driver's post-processing (Ansel
// colour + depth) whether ReShade effects are on or off: the overlay shader
// writes its paired depth into that attachment before Present.
void tell_overlay_driver_depth(bool expose)
{
   const UINT message = RegisterWindowMessageW(prismshade::windows::OverlayMessage);
   if (message == 0) return;
   const HWND window = FindWindowW(prismshade::windows::RendererWindowClass, nullptr);
   if (window == nullptr) return;
   PostMessageW(window, message, prismshade::windows::OverlayDriverDepth, expose ? 1 : 0);
}

void on_effects_reloaded_state(reshade::api::effect_runtime *runtime)
{
   reset_shared_depth_binding(runtime);
}

void track_runtime_init(reshade::api::effect_runtime *runtime)
{
   g_effects_runtime = runtime;
   prismshade::menu::initialize_runtime(runtime);
}

void track_runtime_destroy(reshade::api::effect_runtime *runtime)
{
   if (g_effects_runtime == runtime) g_effects_runtime = nullptr;
   prismshade::menu::destroy_runtime(runtime);
}

// Called by overlay: render ReShade's effect chain once into the given
// native D3D11 render target views (null views with suppress != 0 suppress
// ReShade's automatic effect pass before the next Present while rendering
// nothing). Returns non-zero when the runtime handled the request.
extern "C" __declspec(dllexport) int PrismShadeAddonRenderEffects(void *rtv, void *rtv_srgb, int suppress)
{
   if (g_effects_runtime == nullptr) return 0;
   if (!suppress && !g_effects_runtime->get_effects_state()) return 0;
   reshade::api::command_queue *queue = g_effects_runtime->get_command_queue();
   if (queue == nullptr) return 0;
   reshade::api::command_list *commands = queue->get_immediate_command_list();
   if (commands == nullptr) return 0;
   reshade::api::resource_view target{};
   reshade::api::resource_view target_srgb{};
   if (!suppress) {
      target.handle = reinterpret_cast<std::uintptr_t>(rtv);
      target_srgb.handle = reinterpret_cast<std::uintptr_t>(rtv_srgb != nullptr ? rtv_srgb : rtv);
   }
   g_effects_runtime->render_effects(commands, target, target_srgb);
   if (!suppress && rtv != nullptr) queue->flush_immediate_command_list();
   return 1;
}

extern "C" __declspec(dllexport) int PrismShadeAddonEffectsEnabled()
{
   return g_effects_runtime != nullptr && g_effects_runtime->get_effects_state() ? 1 : 0;
}

extern "C" __declspec(dllexport) unsigned long long PrismShadeAddonEffectsRuns()
{
   return static_cast<unsigned long long>(InterlockedCompareExchange(&g_effects_runs, 0, 0));
}

bool on_set_effects_state(reshade::api::effect_runtime *runtime, bool enabled)
{
   return prismshade::menu::on_set_effects_state(runtime, enabled);
}

void on_init_effects_state(reshade::api::effect_runtime *runtime)
{
   if (runtime == nullptr) return;
   // ReShade effects stay on when the user's preset enables them, even with
   // NvCamera64 in the process; depth exposure is independent of that state and
   // stays on so Ansel always sees the paired scene depth.
   tell_overlay_driver_depth(true);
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
   reshade::register_event<reshade::addon_event::init_effect_runtime>(track_runtime_init);
   reshade::register_event<reshade::addon_event::init_effect_runtime>(on_init_effects_state);
   reshade::register_event<reshade::addon_event::destroy_effect_runtime>(track_runtime_destroy);
   reshade::register_event<reshade::addon_event::reshade_overlay>(draw_overlay);
   reshade::register_event<reshade::addon_event::reshade_begin_effects>(bind_overlay_depth);
   reshade::register_event<reshade::addon_event::reshade_reloaded_effects>(on_effects_reloaded_state);
   reshade::register_event<reshade::addon_event::reshade_reloaded_effects>(prismshade::menu::on_effects_reloaded);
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
   reshade::unregister_event<reshade::addon_event::reshade_reloaded_effects>(prismshade::menu::on_effects_reloaded);
   reshade::unregister_event<reshade::addon_event::reshade_reloaded_effects>(on_effects_reloaded_state);
   reshade::unregister_event<reshade::addon_event::reshade_overlay>(draw_overlay);
   reshade::unregister_event<reshade::addon_event::destroy_effect_runtime>(track_runtime_destroy);
   reshade::unregister_event<reshade::addon_event::init_effect_runtime>(on_init_effects_state);
   reshade::unregister_event<reshade::addon_event::init_effect_runtime>(track_runtime_init);
   prismshade::menu::shutdown();
   reshade::unregister_addon(addon_module, reshade_module);
}
