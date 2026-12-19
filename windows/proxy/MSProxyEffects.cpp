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
using MenuToggleFn = void (*)();
using MenuReleaseFn = void (*)();

struct Host {
   std::unique_ptr<MSEffectRuntime> runtime;
   IDXGISwapChain *swap = nullptr;
   HMODULE addon = nullptr;
   MenuInitFn menu_init = nullptr;
   MenuRenderFn menu_render = nullptr;
   MenuShutdownFn menu_shutdown = nullptr;
   MenuToggleFn menu_toggle = nullptr;
   MenuReleaseFn menu_release = nullptr;
   std::wstring addon_directory;
   std::wstring config_path;
   bool initialized = false;
   bool addon_ready = false;
   // The effect library compiles on its own thread: 641 shaders inline stopped the
   // overlay's frame loop long enough to read as a hang.
   std::thread loader;
   std::atomic<bool> effects_ready{false};
   std::atomic<bool> loader_running{false};
   bool loader_started = false;
   uint32_t width = 0;
   uint32_t height = 0;
   LARGE_INTEGER frequency = {};
   LARGE_INTEGER start = {};
   LARGE_INTEGER previous = {};
   std::FILE *log = nullptr;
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
   host().menu_toggle = reinterpret_cast<MenuToggleFn>(GetProcAddress(host().addon, "PrismShadeMenuToggle"));
   host().menu_release = reinterpret_cast<MenuReleaseFn>(GetProcAddress(host().addon, "PrismShadeMenuReleaseTargets"));

   if (host().menu_init == nullptr || host().menu_render == nullptr || host().menu_shutdown == nullptr) {
      log_line("addon: required exports missing");
      return false;
   }

   return true;
}

bool initialize(IDXGISwapChain *swapchain, ID3D11Device *device, ID3D11DeviceContext *context,
                uint32_t width, uint32_t height) {
   if (host().initialized) {
      return true;
   }
   // One line per stage: the freeze this is chasing happens before the runtime
   // writes anything, so the last line names the call that blocked.
   log_line("initialize: begin");

   std::filesystem::path directory = module_directory();
   log_line("initialize: directory");
   std::filesystem::path config = pick_config(directory);
   host().runtime = std::make_unique<MSEffectRuntime>();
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
            if (std::filesystem::is_directory(path)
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
   host().width = width;
   host().height = height;

   host().addon_directory = directory.wstring();
   host().config_path = config.wstring();

   DXGI_SWAP_CHAIN_DESC description = {};
   HWND window = nullptr;

   if (SUCCEEDED(swapchain->GetDesc(&description))) {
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
   host().previous = host().start;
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

// The game renders in another process, so the depth the client publishes is not
// in this device's context: the overlay owns it and exports the view it opened on
// its own device. Reading that export is what puts real scene depth under the
// engine's DEPTH semantic instead of an empty slot.
ID3D11Texture2D *overlay_depth_texture() {
   using ViewFn = ID3D11ShaderResourceView *(*)();
   using SharedFn = int (*)();
   static ViewFn view = [] {
      const HMODULE self = GetModuleHandleW(nullptr);
      return self == nullptr ? nullptr
         : reinterpret_cast<ViewFn>(reinterpret_cast<void *>(
              GetProcAddress(self, "PrismShadeOverlayDepthView")));
   }();
   // The view is only valid while the overlay says it holds the client's own
   // shared surface. Taking it unconditionally was the 0xc0000005 in the preview
   // path, where no shared depth exists and the export has nothing to hand out.
   static SharedFn shared = [] {
      const HMODULE self = GetModuleHandleW(nullptr);
      return self == nullptr ? nullptr
         : reinterpret_cast<SharedFn>(reinterpret_cast<void *>(
              GetProcAddress(self, "PrismShadeOverlayDepthShared")));
   }();
   if (view == nullptr) {
      return nullptr;
   }
   if (shared != nullptr && shared() == 0) {
      return nullptr;
   }
   ID3D11ShaderResourceView *shader_view = view();
   if (shader_view == nullptr) {
      return nullptr;
   }
   ID3D11Resource *resource = nullptr;
   shader_view->GetResource(&resource);
   if (resource == nullptr) {
      return nullptr;
   }
   ID3D11Texture2D *texture = nullptr;
   const HRESULT cast = resource->QueryInterface(__uuidof(ID3D11Texture2D),
      reinterpret_cast<void **>(&texture));
   resource->Release();
   return SUCCEEDED(cast) ? texture : nullptr;
}

bool start_loader(uint32_t width, uint32_t height) {
   if (host().runtime == nullptr) {
      return false;
   }
   if (host().loader.joinable()) {
      host().loader.join();
   }
   host().width = width;
   host().height = height;
   host().effects_ready.store(false, std::memory_order_release);
   host().loader_running.store(true, std::memory_order_release);
   host().loader_started = true;
   host().runtime->reload();
   try {
      host().loader = std::thread([width, height] {
         std::string errors;
         bool loaded = false;
         try {
            log_line("engine: compiling effects");
            loaded = host().runtime != nullptr && host().runtime->load_effects(width, height, &errors);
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

bool proxy_effects_init(IDXGISwapChain *swapchain, ID3D11Device *device, ID3D11DeviceContext *context) {
   if (swapchain == nullptr || device == nullptr || context == nullptr) {
      return false;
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
                              description.BufferDesc.Height);
   if (!ok) {
      if (!wasInitialized) {
         host().runtime.reset();
         host().swap = nullptr;
      }
      return false;
   }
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
   bool effectsReady = host().effects_ready.load(std::memory_order_acquire);
   if (!host().loader_started) {
      host().runtime->take_reload_request();
      start_loader(description.BufferDesc.Width, description.BufferDesc.Height);
      effectsReady = false;
   } else if (!host().loader_running.load(std::memory_order_acquire)) {
      const bool reload = host().runtime->take_reload_request();
      const bool resized = description.BufferDesc.Width != host().width
         || description.BufferDesc.Height != host().height;
      if (reload || resized) {
         start_loader(description.BufferDesc.Width, description.BufferDesc.Height);
         effectsReady = false;
      }
   }

   ComPtr<ID3D11Texture2D> backbuffer;

   if (FAILED(swapchain->GetBuffer(0, __uuidof(ID3D11Texture2D),
                                   reinterpret_cast<void **>(backbuffer.GetAddressOf())))) {
      return;
   }

   LARGE_INTEGER now = {};
   QueryPerformanceCounter(&now);
   const double delta = host().frequency.QuadPart == 0 ? 0.0
      : static_cast<double>(now.QuadPart - host().previous.QuadPart) / host().frequency.QuadPart;
   const double seconds = host().frequency.QuadPart == 0 ? 0.0
      : static_cast<double>(now.QuadPart - host().start.QuadPart) / host().frequency.QuadPart;
   host().previous = now;

   // The overlay hands the engine the depth it holds - the client's shared surface
   // when there is one. Asking the overlay for it again through its export walked a
   // view the overlay had already released: read of 0x20, crash in this module.
   ID3D11Texture2D *scene = depth;

   if (effectsReady) {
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

   bool effectsReady = host().effects_ready.load(std::memory_order_acquire);
   if (!host().loader_started) {
      host().runtime->take_reload_request();
      start_loader(description.Width, description.Height);
      effectsReady = false;
   } else if (!host().loader_running.load(std::memory_order_acquire)) {
      const bool reload = host().runtime->take_reload_request();
      const bool resized = description.Width != host().width
         || description.Height != host().height;
      if (reload || resized) {
         start_loader(description.Width, description.Height);
         effectsReady = false;
      }
   }

   LARGE_INTEGER now = {};
   QueryPerformanceCounter(&now);
   const double delta = host().frequency.QuadPart == 0 ? 0.0
      : static_cast<double>(now.QuadPart - host().previous.QuadPart) / host().frequency.QuadPart;
   const double seconds = host().frequency.QuadPart == 0 ? 0.0
      : static_cast<double>(now.QuadPart - host().start.QuadPart) / host().frequency.QuadPart;
   host().previous = now;

   if (effectsReady) {
      host().runtime->render(target, depth, seconds, delta, frame);
   }

   log_depth_state(depth);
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
      host().loader.join();
   }
   host().effects_ready.store(false, std::memory_order_release);
   host().loader_running.store(false, std::memory_order_release);
   host().loader_started = false;

   if (host().addon_ready && host().menu_shutdown != nullptr) {
      host().menu_shutdown();
   }

   host().addon_ready = false;
   host().runtime.reset();

   if (host().addon != nullptr) {
      FreeLibrary(host().addon);
      host().addon = nullptr;
   }

   host().swap = nullptr;
   host().initialized = false;
   log_line("engine: stopped");
}

}  // namespace prismshade::windows
