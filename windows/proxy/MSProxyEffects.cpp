#include "MSProxyEffects.h"

#include "../addon/MSMenuHost.h"
#include "../engine/MSEffectRuntime.h"

#include <wrl/client.h>

#include <cstdio>
#include <cstring>
#include <filesystem>
#include <memory>
#include <atomic>
#include <thread>
#include <string>
#include <algorithm>
#include <vector>

using Microsoft::WRL::ComPtr;

namespace {

using MenuInitFn = bool (*)(const PrismShadeMenuHost *);
using MenuRenderFn = void (*)(ID3D11Texture2D *);
using MenuShutdownFn = void (*)();
using MenuReleaseFn = void (*)();
using MenuUnderUiFn = bool (*)();

struct Host {
   // Shared: a compile detached at shutdown keeps its own reference so the
   // runtime cannot be destroyed underneath it.
   std::shared_ptr<MSEffectRuntime> runtime;
   IDXGISwapChain *swap = nullptr;
   // The device and context the runtime and menu were built on, so a second
   // init on another device can rebuild instead of keeping the old one.
   ID3D11Device *device = nullptr;
   ID3D11DeviceContext *context = nullptr;
   HMODULE addon = nullptr;
   MenuInitFn menu_init = nullptr;
   MenuRenderFn menu_render = nullptr;
   MenuShutdownFn menu_shutdown = nullptr;
   MenuReleaseFn menu_release = nullptr;
   // Optional: older add-ons do not export the under-UI preference getter.
   MenuUnderUiFn menu_under_ui = nullptr;
   MenuUnderUiFn menu_steady_effects = nullptr;
   MenuUnderUiFn menu_real_depth = nullptr;
   MenuUnderUiFn menu_follow_game_camera = nullptr;
   MenuUnderUiFn menu_has_content = nullptr;
   // Set by the overlay only when the stub has acknowledged a graded scene
   // frame; the over-UI chain runs until then.  Written and read from different
   // entry points, so it is atomic.
   std::atomic<bool> under_ui_active{false};
   std::wstring addon_directory;
   std::wstring config_path;
   bool initialized = false;
   bool addon_ready = false;
   // The effect library compiles on its own thread: 641 shaders inline stopped the
   // overlay's frame loop long enough to read as a hang.
   std::thread loader;
   std::atomic<bool> effects_ready{false};
   std::atomic<bool> loader_running{false};
   // Only the worker holding the current generation may publish its result: a
   // loader detached at shutdown can finish after a later session started.
   std::atomic<std::uint64_t> loader_generation{0};
   bool loader_started = false;
   uint32_t width = 0;
   uint32_t height = 0;
   LARGE_INTEGER frequency = {};
   LARGE_INTEGER start = {};
   // One per entry point: the under-UI scene service and Present can run in
   // the same pass, and a shared counter gave the second call a zero delta.
   LARGE_INTEGER previous_present = {};
   LARGE_INTEGER previous_render_to = {};
   LARGE_INTEGER previous_render_scene = {};
};

Host &host() {
   static Host instance;
   return instance;
}

std::filesystem::path module_directory() {
   HMODULE module = nullptr;

   if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS
                              | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           reinterpret_cast<LPCWSTR>(&prismshade::windows::proxy_effects_present), &module)
       || module == nullptr) {
      return {};
   }

   wchar_t path[32768] = {};

   if (GetModuleFileNameW(module, path, 32768) == 0) {
      return {};
   }

   return std::filesystem::path(path).parent_path();
}

void log_line(const char *text) {
   wchar_t folder[MAX_PATH] = {};
   if (GetTempPathW(MAX_PATH, folder) == 0) {
      return;
   }
   // Opened per line and closed again: a handle held for the session locks the
   // file against every read, which is why these logs could not be watched live.
   FILE *file = nullptr;
   const std::wstring path = std::wstring(folder) + L"prismshade-engine.txt";
   if (_wfopen_s(&file, path.c_str(), L"a") != 0 || file == nullptr) {
      return;
   }
   std::fprintf(file, "%s\n", text);
   std::fclose(file);
}

std::filesystem::path pick_config(const std::filesystem::path &directory) {   std::error_code code;
   std::filesystem::path beside = directory / "PrismShadeEngine.ini";

   if (std::filesystem::exists(beside, code)) {
      return beside;
   }

   wchar_t local[MAX_PATH] = {};

   if (GetEnvironmentVariableW(L"LOCALAPPDATA", local, MAX_PATH) != 0) {
      std::filesystem::path fallback = std::filesystem::path(local) / "PrismShade" / "PrismShadeEngine.ini";

      if (std::filesystem::exists(fallback, code)) {
         return fallback;
      }
   }

   return beside;
}

bool load_addon(const std::filesystem::path &directory) {
   std::filesystem::path path = directory / "PrismShade.addon";
   std::error_code code;

   if (!std::filesystem::exists(path, code)) {
      log_line("addon: PrismShade.addon not found");
      return false;
   }

   host().addon = LoadLibraryW(path.wstring().c_str());

   if (host().addon == nullptr) {
      log_line("addon: LoadLibrary failed");
      return false;
   }

   host().menu_init = reinterpret_cast<MenuInitFn>(GetProcAddress(host().addon, "PrismShadeMenuInit"));
   host().menu_render = reinterpret_cast<MenuRenderFn>(GetProcAddress(host().addon, "PrismShadeMenuRender"));
   host().menu_shutdown = reinterpret_cast<MenuShutdownFn>(GetProcAddress(host().addon, "PrismShadeMenuShutdown"));
   host().menu_release = reinterpret_cast<MenuReleaseFn>(GetProcAddress(host().addon, "PrismShadeMenuReleaseTargets"));
   host().menu_under_ui = reinterpret_cast<MenuUnderUiFn>(
      GetProcAddress(host().addon, "PrismShadeMenuUnderUiEnabled"));
   host().menu_steady_effects = reinterpret_cast<MenuUnderUiFn>(
      GetProcAddress(host().addon, "PrismShadeMenuSteadyEffectsEnabled"));
   host().menu_real_depth = reinterpret_cast<MenuUnderUiFn>(
      GetProcAddress(host().addon, "PrismShadeMenuRealDepthEnabled"));
   host().menu_follow_game_camera = reinterpret_cast<MenuUnderUiFn>(
      GetProcAddress(host().addon, "PrismShadeMenuFollowGameCameraEnabled"));
   host().menu_has_content = reinterpret_cast<MenuUnderUiFn>(
      GetProcAddress(host().addon, "PrismShadeMenuHasContent"));

   if (host().menu_init == nullptr || host().menu_render == nullptr || host().menu_shutdown == nullptr) {
      log_line("addon: required exports missing");
      FreeLibrary(host().addon);
      host().addon = nullptr;
      host().menu_init = nullptr;
      host().menu_render = nullptr;
      host().menu_shutdown = nullptr;
      host().menu_release = nullptr;
      host().menu_under_ui = nullptr;
      host().menu_steady_effects = nullptr;
      host().menu_real_depth = nullptr;
      host().menu_follow_game_camera = nullptr;
      host().menu_has_content = nullptr;
      return false;
   }

   return true;
}

bool initialize(IDXGISwapChain *swapchain, ID3D11Device *device, ID3D11DeviceContext *context,
                uint32_t width, uint32_t height, HWND windowOverride = nullptr) {
   if (host().initialized) {
      return true;
   }
   // One line per stage: the freeze this is chasing happens before the runtime
   // writes anything, so the last line names the call that blocked.
   log_line("initialize: begin");

   std::filesystem::path directory = module_directory();
   log_line("initialize: directory");
   std::filesystem::path config = pick_config(directory);
   host().runtime = std::make_shared<MSEffectRuntime>();
   std::string errors;

   log_line("initialize: runtime");
   if (!host().runtime->initialize(device, context, &errors)) {
      log_line(("engine: initialize failed: " + errors).c_str());
      return false;
   }

   if (!host().runtime->load_settings_ini(config, &errors) || host().runtime->settings().effect_search_paths.empty()) {
      MSEffectRuntimeSettings settings;
      settings.effect_search_paths.push_back(directory / "prismshade-shaders" / "Shaders");
      settings.texture_search_paths.push_back(directory / "prismshade-shaders" / "Textures");
      settings.preset_path = directory / "PrismClientPreset.ini";
      settings.definitions = {
         {"RESHADE_DEPTH_INPUT_IS_REVERSED", "1"},
         {"RESHADE_DEPTH_INPUT_IS_UPSIDE_DOWN", "0"},
         {"RESHADE_DEPTH_INPUT_IS_LOGARITHMIC", "0"},
      };
      host().runtime->set_settings(settings);
   } else {
      MSEffectRuntimeSettings settings = host().runtime->settings();

      if (settings.texture_search_paths.empty()) {
         settings.texture_search_paths.push_back(directory / "prismshade-shaders" / "Textures");
         host().runtime->set_settings(settings);
      }
   }

   // The kit ships no effect library: the launcher keeps it in the profile, and a
   // kit whose ini names only a folder that does not exist loads nothing. Both the
   // kit's own folder and the profile are searched, so a full distribution and a
   // portable one behave the same.
   {
      wchar_t local[MAX_PATH] = {};
      if (GetEnvironmentVariableW(L"LOCALAPPDATA", local, MAX_PATH) != 0) {
         MSEffectRuntimeSettings settings = host().runtime->settings();
         const std::filesystem::path profile = std::filesystem::path(local)
            / L"PrismShade" / L"user-effects";
         const auto add = [](const std::filesystem::path &path, std::vector<std::filesystem::path> &into) {
            std::error_code ec;
            if (std::filesystem::is_directory(path, ec) && !ec
                && std::find(into.begin(), into.end(), path) == into.end()) {
               into.push_back(path);
            }
         };
         add(profile / "Shaders", settings.effect_search_paths);
         add(profile / "Textures", settings.texture_search_paths);
         host().runtime->set_settings(settings);
      }
   }

   // The engine compiles its library on a worker and keeps presenting. Until
   // the thread finishes, the draw entry renders nothing and the overlay keeps
   // drawing the captured frame.
   // Effects are compiled by the worker after the menu is up. Compiling here is
   // what held the overlay's first frame for minutes with nothing on screen.
   host().addon_directory = directory.wstring();
   host().config_path = config.wstring();

   DXGI_SWAP_CHAIN_DESC description = {};
   HWND window = windowOverride;

   if (swapchain != nullptr && SUCCEEDED(swapchain->GetDesc(&description))) {
      window = description.OutputWindow;
   }

   const bool addonLoaded = load_addon(directory);
   log_line(addonLoaded ? "addon: loaded" : "addon: not loaded");
   if (addonLoaded) {
      PrismShadeMenuHost menu_host;
      menu_host.window = window;
      menu_host.device = device;
      menu_host.context = context;
      menu_host.runtime = host().runtime.get();
      menu_host.addon_directory = host().addon_directory.c_str();
      menu_host.config_path = host().config_path.c_str();

      host().addon_ready = host().menu_init(&menu_host);
      log_line(host().addon_ready ? "menu: init ok" : "menu: init failed");

      if (!host().addon_ready) {
         log_line("addon: initialization returned false");
      }
   }

   QueryPerformanceFrequency(&host().frequency);
   QueryPerformanceCounter(&host().start);
   host().previous_present = host().start;
   host().previous_render_to = host().start;
   host().previous_render_scene = host().start;
   host().width = width;
   host().height = height;
   host().initialized = true;

   log_line("engine: started");
   return true;
}

void log_depth_state(ID3D11Texture2D *scene) {
   static int loggedDepth = -1;
   const int depthState = scene != nullptr ? 1 : 0;
   if (depthState != loggedDepth) {
      loggedDepth = depthState;
      log_line(depthState ? "depth: scene depth bound to the engine"
                          : "depth: no scene depth yet; waiting on the producer");
   }
}

}  // namespace

namespace prismshade::windows {

bool start_loader(uint32_t width, uint32_t height) {
   if (host().runtime == nullptr) {
      return false;
   }
   if (host().loader.joinable()) {
      // Never wait for a compile on the frame thread: the worker exists so the
      // overlay keeps presenting while the library builds.  A finished worker
      // is joined here; a running one is retried next frame.
      if (host().loader_running.load(std::memory_order_acquire)) {
         return false;
      }
      host().loader.join();
   }
   host().width = width;
   host().height = height;
   host().effects_ready.store(false, std::memory_order_release);
   host().loader_running.store(true, std::memory_order_release);
   host().loader_started = true;
   host().runtime->reload();
   const std::uint64_t generation = host().loader_generation.fetch_add(1, std::memory_order_acq_rel) + 1;
   // The worker owns a reference of its own: shutdown may detach it and drop
   // the host's, and the compile still has to finish on a live runtime.
   const std::shared_ptr<MSEffectRuntime> runtime = host().runtime;
   try {
      host().loader = std::thread([runtime, width, height, generation] {
         std::string errors;
         bool loaded = false;
         try {
            log_line("engine: compiling effects");
            loaded = runtime != nullptr && runtime->load_effects(width, height, &errors);
            if (loaded) {
               log_line("engine: effects ready");
            } else {
               log_line(("engine: effect load failed: " + errors).c_str());
            }
         } catch (const std::exception &error) {
            log_line((std::string("engine: compile threw: ") + error.what()).c_str());
         } catch (...) {
            log_line("engine: compile threw");
         }
         // Present must see a finished worker whenever effects_ready is true,
         // otherwise a pending reload or resize is skipped for a stale render.
         if (generation != host().loader_generation.load(std::memory_order_acquire)) {
            return;
         }
         host().loader_running.store(false, std::memory_order_release);
         if (loaded) {
            host().effects_ready.store(true, std::memory_order_release);
         }
      });
   } catch (const std::exception &error) {
      log_line((std::string("engine: loader start threw: ") + error.what()).c_str());
      host().loader_running.store(false, std::memory_order_release);
      return false;
   }
   return true;
}

bool prepare_effects(uint32_t width, uint32_t height) {
   bool ready = host().effects_ready.load(std::memory_order_acquire);
   if (!host().loader_started) {
      host().runtime->take_reload_request();
      start_loader(width, height);
      return false;
   }
   if (!host().loader_running.load(std::memory_order_acquire)) {
      const bool reload = host().runtime->take_reload_request();
      const bool resized = width != host().width || height != host().height;
      if (reload || resized) {
         start_loader(width, height);
         return false;
      }
   }
   return ready;
}

void frame_times(LARGE_INTEGER &previous, double &seconds, double &delta) {
   LARGE_INTEGER now = {};
   QueryPerformanceCounter(&now);
   delta = host().frequency.QuadPart == 0 ? 0.0
      : static_cast<double>(now.QuadPart - previous.QuadPart) / host().frequency.QuadPart;
   seconds = host().frequency.QuadPart == 0 ? 0.0
      : static_cast<double>(now.QuadPart - host().start.QuadPart) / host().frequency.QuadPart;
   previous = now;
}

bool proxy_effects_init(IDXGISwapChain *swapchain, ID3D11Device *device, ID3D11DeviceContext *context) {
   if (swapchain == nullptr || device == nullptr || context == nullptr) {
      return false;
   }
   // A second init on another device, context or chain cannot be served by the
   // runtime and menu built on the old one: rebuild rather than keep the old
   // device and draw into the new back buffer with it.
   if (host().initialized
       && (host().device != device || host().context != context || host().swap != swapchain)) {
      proxy_effects_shutdown();
   }
   host().swap = swapchain;
   DXGI_SWAP_CHAIN_DESC description = {};
   if (FAILED(swapchain->GetDesc(&description))) {
      return false;
   }
   // Synchronous, and cheap now that the library is not compiled here: the menu
   // is up on the first frame. The compile runs afterwards on its own thread.
   const bool wasInitialized = host().initialized;
   const bool ok = initialize(swapchain, device, context, description.BufferDesc.Width,
                              description.BufferDesc.Height, nullptr);
   if (!ok) {
      if (!wasInitialized) {
         host().runtime.reset();
         host().swap = nullptr;
      }
      return false;
   }
   host().device = device;
   host().context = context;
   if (!wasInitialized) {
      host().effects_ready.store(false, std::memory_order_release);
      host().loader_running.store(false, std::memory_order_release);
      host().loader_started = false;
   }
   return ok;
}

bool proxy_effects_init_window(HWND window, ID3D11Device *device, ID3D11DeviceContext *context,
                               uint32_t width, uint32_t height) {
   if (window == nullptr || device == nullptr || context == nullptr || width == 0 || height == 0) {
      return false;
   }
   if (host().initialized
       && (host().device != device || host().context != context || host().swap != nullptr)) {
      proxy_effects_shutdown();
   }
   host().swap = nullptr;
   const bool wasInitialized = host().initialized;
   const bool ok = initialize(nullptr, device, context, width, height, window);
   if (!ok) {
      if (!wasInitialized) {
         host().runtime.reset();
         host().swap = nullptr;
      }
      return false;
   }
   host().device = device;
   host().context = context;
   if (!wasInitialized) {
      host().effects_ready.store(false, std::memory_order_release);
      host().loader_running.store(false, std::memory_order_release);
      host().loader_started = false;
   }
   return ok;
}
void proxy_effects_present(IDXGISwapChain *swapchain, ID3D11Device *device, ID3D11DeviceContext *context,
                           ID3D11Texture2D *depth, std::uint64_t frame) {
   if (swapchain == nullptr || device == nullptr || context == nullptr) {
      return;
   }

   DXGI_SWAP_CHAIN_DESC description = {};

   if (FAILED(swapchain->GetDesc(&description))) {
      return;
   }

   if (description.BufferDesc.Width < 320 || description.BufferDesc.Height < 180) {
      return;
   }

   // The menu is up as soon as init returns; effects join it when the compile
   // thread finishes. Never wait on the compile here - that is the frame the
   // overlay used to lose. While the worker compiles, do not touch the runtime
   // from this thread: its effect vectors are still being built.
   if (!host().initialized || host().runtime == nullptr) {
      return;
   }
   const bool effectsReady = prepare_effects(description.BufferDesc.Width, description.BufferDesc.Height);

   ComPtr<ID3D11Texture2D> backbuffer;

   if (FAILED(swapchain->GetBuffer(0, __uuidof(ID3D11Texture2D),
                                   reinterpret_cast<void **>(backbuffer.GetAddressOf())))) {
      return;
   }

   double seconds = 0.0;
   double delta = 0.0;
   frame_times(host().previous_present, seconds, delta);

   // The overlay hands the engine the depth it holds - the client's shared surface
   // when there is one. Asking the overlay for it again through its export walked a
   // view the overlay had already released: read of 0x20, crash in this module.
   ID3D11Texture2D *scene = depth;

   if (effectsReady && !host().under_ui_active) {
      host().runtime->set_steady_effects(proxy_effects_steady_effects());
      host().runtime->set_real_depth(proxy_effects_real_depth());
      host().runtime->set_measured_fov(proxy_effects_follow_game_camera() || proxy_effects_uses_motion());
      host().runtime->render(backbuffer.Get(), scene, seconds, delta, frame);
   }

   log_depth_state(scene);

   // Home is registered through RegisterHotKey by the menu host. Do not poll
   // the same key here: two toggles per press cancel each other out.
   if (host().addon_ready) {
      host().menu_render(backbuffer.Get());
      static int menuFrames = 0;
      if (menuFrames++ == 30) {
         log_line("menu: drawing");
      }
   }
}

void proxy_effects_render_to(ID3D11Texture2D *target, ID3D11Texture2D *depth, std::uint64_t frame) {
   if (target == nullptr || !host().initialized || host().runtime == nullptr) {
      return;
   }

   D3D11_TEXTURE2D_DESC description = {};
   target->GetDesc(&description);
   if (description.Width < 320 || description.Height < 180) {
      return;
   }

   const bool effectsReady = prepare_effects(description.Width, description.Height);
   double seconds = 0.0;
   double delta = 0.0;
   frame_times(host().previous_render_to, seconds, delta);

   if (effectsReady && !host().under_ui_active) {
      host().runtime->set_steady_effects(proxy_effects_steady_effects());
      host().runtime->set_real_depth(proxy_effects_real_depth());
      host().runtime->set_measured_fov(proxy_effects_follow_game_camera() || proxy_effects_uses_motion());
      host().runtime->render(target, depth, seconds, delta, frame);
   }

   log_depth_state(depth);
}

int proxy_effects_render_scene(void *colour, void *depth, void *motion, std::uint64_t frame) {
   if (!host().initialized || host().runtime == nullptr || colour == nullptr
       || !host().effects_ready.load(std::memory_order_acquire)) {
      return 0;
   }

   // The runtime grades only a target of the size its library was loaded for
   // and returns silently otherwise.  Refusing here keeps the handshake honest:
   // no grade, so no done word pretending one happened.
   D3D11_TEXTURE2D_DESC sceneDesc = {};
   static_cast<ID3D11Texture2D *>(colour)->GetDesc(&sceneDesc);
   if (sceneDesc.Width < 320 || sceneDesc.Height < 180) {
      return 0;
   }
   if (sceneDesc.Width != host().width || sceneDesc.Height != host().height) {
      // Allow live resolution switches (e.g. Performance mode half-res toggle
      // or window resize) to resize the effect runtime cleanly on demand.
      if (!prepare_effects(sceneDesc.Width, sceneDesc.Height)) {
         return 0;
      }
   }

   double seconds = 0.0;
   double delta = 0.0;
   frame_times(host().previous_render_scene, seconds, delta);
   // The under-UI scene service reaches render through here, so the camera and
   // depth switches are applied on this path too, not only at Present.
   host().runtime->set_steady_effects(proxy_effects_steady_effects());
   host().runtime->set_real_depth(proxy_effects_real_depth());
   host().runtime->set_measured_fov(proxy_effects_follow_game_camera() || proxy_effects_uses_motion());
   // Under-UI grades the client's pre-UI composite (display format) after the
   // client's own post chain; only a linear scene target still needs the lift.
   // This is the only place the runtime is told to convert, so the over-UI
   // paths never see it.
   const bool linearScene = sceneDesc.Format == DXGI_FORMAT_R10G10B10A2_UNORM;
   host().runtime->set_scene_colour_linear(linearScene);
   static bool loggedSceneFormat = false;
   if (!loggedSceneFormat) {
      loggedSceneFormat = true;
      log_line(("scene: colour-format=" + std::to_string(static_cast<unsigned>(sceneDesc.Format))
         + (linearScene ? " under-ui-linear=1" : " under-ui-linear=0")).c_str());
   }
   host().runtime->render(static_cast<ID3D11Texture2D *>(colour),
      static_cast<ID3D11Texture2D *>(depth), seconds, delta, frame,
      static_cast<ID3D11Texture2D *>(motion));
   return static_cast<int>(host().runtime->techniques_rendered_last_frame());
}

bool proxy_effects_uses_depth() {
   if (!host().initialized || host().runtime == nullptr) {
      return false;
   }
   if (!host().effects_ready.load(std::memory_order_acquire)) {
      return false;
   }
   return host().runtime->uses_depth();
}

bool proxy_effects_uses_motion() {
   if (!host().initialized || host().runtime == nullptr) {
      return false;
   }
   if (!host().effects_ready.load(std::memory_order_acquire)) {
      return false;
   }
   return host().runtime->uses_motion();
}

std::uint32_t proxy_effects_uses_raytrace_mask() {
   if (!host().initialized || host().runtime == nullptr) {
      return 0u;
   }
   if (!host().effects_ready.load(std::memory_order_acquire)) {
      return 0u;
   }
   return host().runtime->uses_raytrace_mask();
}

bool proxy_effects_uses_raytrace() {
   return proxy_effects_uses_raytrace_mask() != 0u;
}

bool proxy_effects_under_ui() {
   Host &state = host();
   if (!state.addon_ready || state.menu_under_ui == nullptr) {
      return false;
   }
   try {
      return state.menu_under_ui();
   } catch (...) {
      return false;
   }
}

namespace {

// One add-on preference getter. A missing export keeps `fallback`, so an older
// add-on behaves exactly as it did before the switch existed.
bool addon_preference(MenuUnderUiFn getter, bool fallback) {
   if (!host().addon_ready || getter == nullptr) {
      return fallback;
   }
   try {
      return getter();
   } catch (...) {
      return fallback;
   }
}

}  // namespace

bool proxy_effects_steady_effects() {
   return addon_preference(host().menu_steady_effects, false);
}

bool proxy_effects_real_depth() {
   return addon_preference(host().menu_real_depth, false);
}

bool proxy_effects_follow_game_camera() {
   return addon_preference(host().menu_follow_game_camera, true);
}

void proxy_effects_menu(ID3D11Texture2D *backbuffer) {
   if (!host().addon_ready || host().menu_render == nullptr) {
      return;
   }
   ComPtr<ID3D11Texture2D> target;
   if (backbuffer == nullptr) {
      if (host().swap == nullptr
          || FAILED(host().swap->GetBuffer(0, __uuidof(ID3D11Texture2D),
                reinterpret_cast<void **>(target.GetAddressOf())))) {
         log_line("menu: no back buffer");
         return;
      }
      backbuffer = target.Get();
   }
   host().menu_render(backbuffer);
   static bool loggedDrawn = false;
   if (!loggedDrawn) {
      loggedDrawn = true;
      log_line("menu: drawn");
   }
}

void proxy_effects_release_targets() {
   // The menu host also caches an RTV of back-buffer 0; a live back-buffer view
   // makes the swap chain's ResizeBuffers fail with DXGI_ERROR_INVALID_CALL.
   if (host().addon_ready && host().menu_release != nullptr) {
      host().menu_release();
   }
   if (host().runtime != nullptr) {
      host().runtime->release_frame_targets();
   }
}

void proxy_effects_shutdown() {
   if (!host().initialized) {
      return;
   }

   if (host().loader.joinable()) {
      // Cooperatively cancel any active compile and join cleanly before
      // shutting down the runtime or allowing the caller to destroy D3D11
      // objects — detaching left the worker dereferencing freed D3D11 state.
      host().loader_generation.fetch_add(1, std::memory_order_acq_rel);
      if (host().runtime != nullptr) {
         host().runtime->cancel_load();
      }
      host().loader.join();
   }
   host().effects_ready.store(false, std::memory_order_release);
   host().loader_running.store(false, std::memory_order_release);
   host().loader_started = false;

   if (host().addon_ready && host().menu_shutdown != nullptr) {
      host().menu_shutdown();
   }

   host().addon_ready = false;
   if (host().runtime != nullptr) {
      host().runtime->shutdown();
      host().runtime.reset();
   }

   if (host().addon != nullptr) {
      FreeLibrary(host().addon);
      host().addon = nullptr;
   }

   host().menu_init = nullptr;
   host().menu_render = nullptr;
   host().menu_shutdown = nullptr;
   host().menu_release = nullptr;
   host().menu_under_ui = nullptr;
   host().menu_steady_effects = nullptr;
   host().menu_real_depth = nullptr;
   host().menu_follow_game_camera = nullptr;
   host().menu_has_content = nullptr;
   host().swap = nullptr;
   host().device = nullptr;
   host().context = nullptr;
   // A re-init after an adapter change must start from the same state as a
   // first one: a stale under-UI flag would suppress the over-UI chain.
   host().under_ui_active.store(false, std::memory_order_relaxed);
   host().addon_directory.clear();
   host().config_path.clear();
   host().width = 0;
   host().height = 0;
   host().initialized = false;
   log_line("engine: stopped");
}

// Read by the overlay through the engine module it already loads: the add-on
// owns the persisted under-UI preference, the client stub receives the switch
// through its bridge page.
extern "C" __declspec(dllexport) int PrismShadeUnderUiEnabled() {
   return proxy_effects_under_ui() ? 1 : 0;
}

extern "C" __declspec(dllexport) int PrismShadeHasMenuContent() {
   return addon_preference(host().menu_has_content, true) ? 1 : 0;
}

// The preset the overlay engine is currently running, copied as UTF-16 for the
// in-client scene module so it compiles the same effects under the UI.
extern "C" __declspec(dllexport) int PrismShadeActivePresetPath(wchar_t *buffer, int capacity) {
   if (buffer == nullptr || capacity <= 0 || !host().initialized || host().runtime == nullptr) {
      return 0;
   }
   const std::wstring text = host().runtime->preset_path().wstring();
   const int length = static_cast<int>(text.size() < static_cast<std::size_t>(capacity - 1)
      ? text.size() : static_cast<std::size_t>(capacity - 1));
   for (int index = 0; index < length; ++index) {
      buffer[index] = text[static_cast<std::size_t>(index)];
   }
   buffer[length] = L'\0';
   return length;
}

extern "C" __declspec(dllexport) int PrismShadeRenderScene(void *colour, void *depth,
   unsigned long long frame) {
   return proxy_effects_render_scene(colour, depth, nullptr, frame);
}

// Extended scene entry: same grade with the host camera motion vector texture
// bound to the MOTION semantic for temporal ray tracing/accumulation.
extern "C" __declspec(dllexport) int PrismShadeRenderSceneEx(void *colour, void *depth,
   void *motion, unsigned long long frame) {
   return proxy_effects_render_scene(colour, depth, motion, frame);
}

// The scene target's size is part of ready: the runtime grades only a target
// of the size its library was loaded for, so a request of any other size would
// be a silent no-op behind a ready word.
extern "C" __declspec(dllexport) int PrismShadeSceneReady(int width, int height) {
   if (!host().initialized || host().runtime == nullptr
       || !host().effects_ready.load(std::memory_order_acquire)) {
      return 0;
   }
   if (width <= 0 || height <= 0 || host().width == 0 || host().height == 0) {
      return 0;
   }
   return static_cast<std::uint32_t>(width) == host().width
      && static_cast<std::uint32_t>(height) == host().height ? 1 : 0;
}

// The overlay sets this only after the client stub acknowledged a graded scene
// frame, so the over-UI chain stays as the fallback until the under-UI scene
// service is actually working.
extern "C" __declspec(dllexport) void PrismShadeSetUnderUiActive(int active) {
   host().under_ui_active.store(active != 0, std::memory_order_relaxed);
}

// Whether anything in the engine wants the measured game camera: following the
// camera for FOV, steady effects that reproject with it, or a motion-vector
// consumer such as hardware ray tracing.
extern "C" __declspec(dllexport) int PrismShadeCameraWanted() {
   return proxy_effects_follow_game_camera() || proxy_effects_steady_effects()
      || proxy_effects_uses_motion() || proxy_effects_uses_raytrace() ? 1 : 0;
}

// Whether an enabled technique samples the MOTION semantic.  The overlay reads
// this to decide whether to run the hardware DXR pass for a scene frame.
extern "C" __declspec(dllexport) int PrismShadeUsesMotion() {
   return proxy_effects_uses_motion() ? 1 : 0;
}

// Bitmask of Hardware DXR layers consumed by currently enabled installed FX:
//   bit 0 (1): RAYTRACE (specular reflections: qUINT_ssr, BaBa_SSR, iMMERSE RTGI Specular, DH_UBER_RT, etc.)
//   bit 1 (2): RAYTRACE_GI (diffuse GI + AO: iMMERSE RTGI Diffuse, BaBa_GI, RadiantGI, Quark GI, etc.)
extern "C" __declspec(dllexport) int PrismShadeUsesRayTraceMask() {
   return static_cast<int>(proxy_effects_uses_raytrace_mask());
}

// Legacy boolean alias for PrismShadeUsesRayTraceMask() != 0.
extern "C" __declspec(dllexport) int PrismShadeUsesRayTrace() {
   return proxy_effects_uses_raytrace() ? 1 : 0;
}

// Binds the overlay's Hardware DXR premultiplied reflection layer to the
// RAYTRACE semantic for the upcoming effect chain render (or null when off).
extern "C" __declspec(dllexport) void PrismShadeSetRayTraceTexture(void *texture) {
   if (!host().initialized || host().runtime == nullptr) {
      return;
   }
   host().runtime->set_raytrace_texture(static_cast<ID3D11Texture2D *>(texture));
}

// Binds the overlay's Hardware DXR diffuse GI (RGB) + contact AO (A) layer to
// the RAYTRACE_GI semantic for the upcoming effect chain render (or null when off).
extern "C" __declspec(dllexport) void PrismShadeSetRayTraceGiTexture(void *texture) {
   if (!host().initialized || host().runtime == nullptr) {
      return;
   }
   host().runtime->set_raytrace_gi_texture(static_cast<ID3D11Texture2D *>(texture));
}

// The overlay's measured camera, handed to the runtime. valid=0 clears it and
// the float block may be null.
extern "C" __declspec(dllexport) void PrismShadeSetFrameCamera(const float *world_to_view12,
   float projection_x, float projection_y, float near_plane, float vertical_fov_radians,
   float aspect, int valid) {
   if (!host().initialized || host().runtime == nullptr) {
      return;
   }
   MSEffectCamera camera{};
   camera.valid = valid != 0 && world_to_view12 != nullptr;
   if (world_to_view12 != nullptr) {
      for (int index = 0; index < 12; ++index) {
         camera.world_to_view[index] = world_to_view12[index];
      }
   }
   camera.projection_x = projection_x;
   camera.projection_y = projection_y;
   camera.near_plane = near_plane;
   camera.vertical_fov_radians = vertical_fov_radians;
   camera.aspect = aspect;
   host().runtime->set_frame_camera(camera);
}

}  // namespace prismshade::windows
