#include "MSRuntimeEffects.h"

#include "../addon/MSMenuHost.h"
#include "../engine/MSEffectRuntime.h"

#include <cstdio>
#include <filesystem>
#include <memory>
#include <string>

namespace {

using MenuInitFn = bool (*)(const PrismShadeMenuHost *);
using MenuRenderFn = void (*)(ID3D11Texture2D *);
using MenuShutdownFn = void (*)();

struct Host {
   std::unique_ptr<MSEffectRuntime> runtime;
   HMODULE addon = nullptr;
   MenuInitFn menu_init = nullptr;
   MenuRenderFn menu_render = nullptr;
   MenuShutdownFn menu_shutdown = nullptr;
   std::wstring addon_directory;
   std::wstring config_path;
   bool started = false;
   // A failed initialize is latched: retrying it every frame just burns the
   // render thread and can never succeed without a device rebuild.
   bool failed = false;
   bool addon_ready = false;
   uint32_t width = 0;
   uint32_t height = 0;
   LARGE_INTEGER frequency = {};
   LARGE_INTEGER start = {};
   LARGE_INTEGER previous = {};
};

Host &host() {
   static Host instance;
   return instance;
}

std::filesystem::path game_directory() {
   wchar_t path[32768] = {};

   if (GetModuleFileNameW(nullptr, path, 32768) == 0) {
      return {};
   }

   return std::filesystem::path(path).parent_path();
}

std::filesystem::path pick_config(const std::filesystem::path &directory) {
   std::error_code code;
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
      return false;
   }

   host().addon = LoadLibraryW(path.wstring().c_str());

   if (host().addon == nullptr) {
      return false;
   }

   host().menu_init = reinterpret_cast<MenuInitFn>(GetProcAddress(host().addon, "PrismShadeMenuInit"));
   host().menu_render = reinterpret_cast<MenuRenderFn>(GetProcAddress(host().addon, "PrismShadeMenuRender"));
   host().menu_shutdown = reinterpret_cast<MenuShutdownFn>(
      GetProcAddress(host().addon, "PrismShadeMenuShutdown"));

   if (host().menu_init != nullptr && host().menu_render != nullptr && host().menu_shutdown != nullptr) {
      return true;
   }

   // An incomplete addon must not stay resident with no way to use it.
   FreeLibrary(host().addon);
   host().addon = nullptr;
   host().menu_init = nullptr;
   host().menu_render = nullptr;
   host().menu_shutdown = nullptr;
   return false;
}

void start(IDXGISwapChain *swapchain, ID3D11Device *device, ID3D11DeviceContext *context, uint32_t width,
           uint32_t height) {
   if (host().started || host().failed) {
      return;
   }

   std::filesystem::path directory = game_directory();
   std::filesystem::path config = pick_config(directory);
   host().runtime = std::make_unique<MSEffectRuntime>();
   std::string errors;

   if (!host().runtime->initialize(device, context, &errors)) {
      host().runtime.reset();
      host().failed = true;
      return;
   }

   if (!host().runtime->load_settings_ini(config, &errors)
       || host().runtime->settings().effect_search_paths.empty()) {
      MSEffectRuntimeSettings settings;
      settings.effect_search_paths.push_back(directory / "prismshade-shaders" / "Shaders");
      settings.texture_search_paths.push_back(directory / "prismshade-shaders" / "Textures");
      settings.preset_path = directory / "PrismClientPreset.ini";
      host().runtime->set_settings(settings);
   }

   host().runtime->load_effects(width, height, &errors);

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
   }

   QueryPerformanceFrequency(&host().frequency);
   QueryPerformanceCounter(&host().start);
   host().previous = host().start;
   host().width = width;
   host().height = height;
   host().started = true;

   wchar_t folder[MAX_PATH] = {};
   if (GetTempPathW(MAX_PATH, folder) != 0) {
      std::wstring path = std::wstring(folder) + L"prismshade-runtime-effects.txt";
      FILE *file = nullptr;
      _wfopen_s(&file, path.c_str(), L"a");
      if (file != nullptr) {
         std::fprintf(file, "started effects=%zu techniques=%zu\n", host().runtime->techniques().size(),
                      host().runtime->technique_count());
         std::fclose(file);
      }
   }
}

}  // namespace

namespace prismshade::windows {

void runtime_effects_present(IDXGISwapChain *swapchain, ID3D11Device *device, ID3D11DeviceContext *context,
                             ID3D11Texture2D *color, ID3D11Texture2D *depth, std::uint64_t frame) {
   if (swapchain == nullptr || device == nullptr || context == nullptr || color == nullptr) {
      return;
   }

   D3D11_TEXTURE2D_DESC description = {};
   color->GetDesc(&description);

   if (description.Width < 320 || description.Height < 180) {
      return;
   }

   if (host().failed) {
      return;
   }

   start(swapchain, device, context, description.Width, description.Height);

   if (!host().started) {
      return;
   }

   if (description.Width != host().width || description.Height != host().height) {
      std::string errors;
      host().runtime->load_effects(description.Width, description.Height, &errors);
      host().width = description.Width;
      host().height = description.Height;
   }

   LARGE_INTEGER now = {};
   QueryPerformanceCounter(&now);
   const double delta = host().frequency.QuadPart == 0 ? 0.0
      : static_cast<double>(now.QuadPart - host().previous.QuadPart) / host().frequency.QuadPart;
   const double seconds = host().frequency.QuadPart == 0 ? 0.0
      : static_cast<double>(now.QuadPart - host().start.QuadPart) / host().frequency.QuadPart;
   host().previous = now;

   host().runtime->render(color, depth, seconds, delta, frame);

   if (host().addon_ready) {
      host().menu_render(color);
   }
}

void runtime_effects_stop() {
   if (!host().started && !host().failed) {
      return;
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

   host().started = false;
   // An explicit stop is a fresh start: the next present may rebuild on a new
   // device instead of inheriting the old failure.
   host().failed = false;
}

}  // namespace prismshade::windows
