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

struct Host {
   std::unique_ptr<MSEffectRuntime> runtime;
   HMODULE addon = nullptr;
   MenuInitFn menu_init = nullptr;
   MenuRenderFn menu_render = nullptr;
   MenuShutdownFn menu_shutdown = nullptr;
   MenuToggleFn menu_toggle = nullptr;
   std::wstring addon_directory;
   std::wstring config_path;
   bool initialized = false;
   bool addon_ready = false;
   // The effect library compiles on its own thread: 641 shaders inline stopped the
   // overlay's frame loop long enough to read as a hang.
   std::thread loader;
   std::atomic<bool> effects_ready{false};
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
   if (host().log == nullptr) {
      wchar_t folder[MAX_PATH] = {};

      if (GetTempPathW(MAX_PATH, folder) != 0) {
         const std::wstring path = std::wstring(folder) + L"prismshade-engine.txt";
         _wfopen_s(&host().log, path.c_str(), L"a");
      }
   }

   if (host().log != nullptr) {
      std::fprintf(host().log, "%s\n", text);
      std::fflush(host().log);
   }
}

std::filesystem::path pick_config(const std::filesystem::path &directory) {
   std::error_code code;
   std::filesystem::path beside = directory / "ReShade.ini";

   if (std::filesystem::exists(beside, code)) {
      return beside;
   }

   wchar_t local[MAX_PATH] = {};

   if (GetEnvironmentVariableW(L"LOCALAPPDATA", local, MAX_PATH) != 0) {
      std::filesystem::path fallback = std::filesystem::path(local) / "PrismShade" / "ReShade.ini";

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
      settings.effect_search_paths.push_back(directory / "reshade-shaders" / "Shaders");
      settings.texture_search_paths.push_back(directory / "reshade-shaders" / "Textures");
      settings.preset_path = directory / "PrismClientPreset.ini";
      host().runtime->set_settings(settings);
   } else {
      MSEffectRuntimeSettings settings = host().runtime->settings();

      if (settings.texture_search_paths.empty()) {
         settings.texture_search_paths.push_back(directory / "reshade-shaders" / "Textures");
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

   // ReShade compiles its library on a worker and keeps presenting; this does the
   // same. Until the thread finishes, the draw entry renders nothing and the
   // overlay keeps drawing the captured frame.
   if (!host().runtime->load_effects(width, height, &errors)) {
      log_line(("engine: effect load failed: " + errors).c_str());
   } else if (!errors.empty()) {
      log_line(errors.c_str());
   }

   host().addon_directory = directory.wstring();
   host().config_path = config.wstring();

   DXGI_SWAP_CHAIN_DESC description = {};
   HWND window = nullptr;

   if (SUCCEEDED(swapchain->GetDesc(&description))) {
      window = description.OutputWindow;
   }

   if (load_addon(directory)) {
      PrismShadeMenuHost menu_host;
      menu_host.window = window;
      menu_host.device = device;
      menu_host.context = context;
      menu_host.runtime = host().runtime.get();
      menu_host.addon_directory = host().addon_directory.c_str();
      menu_host.config_path = host().config_path.c_str();

      host().addon_ready = host().menu_init(&menu_host);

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

}  // namespace

namespace prismshade::windows {

// The game renders in another process, so the depth the client publishes is not
// in this device's context: the overlay owns it and exports the view it opened on
// its own device. Reading that export is what puts real scene depth under the
// engine's DEPTH semantic instead of an empty slot.
ID3D11Texture2D *overlay_depth_texture() {
   using ViewFn = ID3D11ShaderResourceView *(*)();
   static ViewFn view = [] {
      const HMODULE self = GetModuleHandleW(nullptr);
      return self == nullptr ? nullptr
         : reinterpret_cast<ViewFn>(reinterpret_cast<void *>(
              GetProcAddress(self, "PrismShadeOverlayDepthView")));
   }();
   if (view == nullptr) {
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

bool proxy_effects_init(IDXGISwapChain *swapchain, ID3D11Device *device, ID3D11DeviceContext *context) {
   if (swapchain == nullptr || device == nullptr || context == nullptr) {
      return false;
   }
   DXGI_SWAP_CHAIN_DESC description = {};
   if (FAILED(swapchain->GetDesc(&description))) {
      return false;
   }
   // The whole initialise - runtime, menu, and the effect library - runs on this
   // worker, as ReShade's does. Nothing the engine does can then hold the overlay's
   // frame loop; the draw entry waits on the flag.
   host().effects_ready.store(false);
   host().loader = std::thread([swapchain, device, context,
                                width = description.BufferDesc.Width,
                                height = description.BufferDesc.Height] {
      // An exception escaping this thread is std::terminate, and terminate inside
      // the overlay reads as a crash in VCRUNTIME with no name on it. Catch here
      // and the message says which call threw.
      bool ok = false;
      try {
         ok = initialize(swapchain, device, context, width, height);
      } catch (const std::exception &error) {
         log_line((std::string("engine: init threw: ") + error.what()).c_str());
      } catch (...) {
         log_line("engine: init threw an unknown exception");
      }
      log_line(ok ? "engine: init worker done" : "engine: init worker failed");
      host().effects_ready.store(ok);
   });
   return true;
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

   // The worker owns initialisation. The render thread must not call it too: two
   // threads in the same runtime was the 0xFFFFFFFF dereference this run caught.
   if (!host().effects_ready.load()) {
      return;
   }
   const bool effectsReady = true;

   if (description.BufferDesc.Width != host().width || description.BufferDesc.Height != host().height) {
      std::string errors;
      host().runtime->load_effects(description.BufferDesc.Width, description.BufferDesc.Height, &errors);
      host().width = description.BufferDesc.Width;
      host().height = description.BufferDesc.Height;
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

   // A game process supplies the depth its own context bound; the overlay process
   // has none of its own, so it borrows the client's through the overlay export.
   ComPtr<ID3D11Texture2D> borrowed;
   ID3D11Texture2D *scene = depth;
   if (scene == nullptr) {
      borrowed.Attach(overlay_depth_texture());
      scene = borrowed.Get();
   }

   if (effectsReady) {
      host().runtime->render(backbuffer.Get(), scene, seconds, delta, frame);
   }

   static int loggedDepth = -1;
   const int depthState = scene != nullptr ? 1 : 0;
   if (depthState != loggedDepth) {
      loggedDepth = depthState;
      log_line(depthState ? "depth: scene depth bound to the engine"
                          : "depth: no scene depth yet; waiting on the producer");
   }

   // Home opens and closes the menu. Global key state, so it works whether the
   // game or our window holds the focus; ReShade used to read it for us.
   if (host().menu_toggle != nullptr) {
      static bool homeDown = false;
      const bool down = (GetAsyncKeyState(VK_HOME) & 0x8000) != 0;
      if (down && !homeDown) {
         host().menu_toggle();
         log_line("menu: Home");
      }
      homeDown = down;
   }

   if (host().addon_ready) {
      host().menu_render(backbuffer.Get());
   }
}

void proxy_effects_shutdown() {
   if (!host().initialized) {
      return;
   }

   if (host().loader.joinable()) {
      host().loader.join();
   }

   if (host().addon_ready && host().menu_shutdown != nullptr) {
      host().menu_shutdown();
   }

   host().addon_ready = false;
   host().runtime.reset();

   if (host().addon != nullptr) {
      FreeLibrary(host().addon);
      host().addon = nullptr;
   }

   host().initialized = false;
   log_line("engine: stopped");
}

}  // namespace prismshade::windows
