// Offscreen smoke test for the ported menu: loads PrismShade.addon, hosts it
// against a real D3D11 device, opens the simple view and reads back pixels from
// an offscreen target. It proves the add-on draws through the own engine host.

#include "MSMenuHost.h"
#include "MSEffectRuntime.h"

#include <wrl/client.h>

#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include <windows.h>
#include <d3d11.h>

using Microsoft::WRL::ComPtr;

namespace {

constexpr uint32_t kWidth = 1280;
constexpr uint32_t kHeight = 720;

LRESULT CALLBACK test_window_proc(HWND window, UINT message, WPARAM wparam, LPARAM lparam) {
   return DefWindowProcW(window, message, wparam, lparam);
}

bool create_device(ComPtr<ID3D11Device> &device, ComPtr<ID3D11DeviceContext> &context) {
   D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_0};
   D3D_FEATURE_LEVEL level = D3D_FEATURE_LEVEL_11_0;
   HRESULT result = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, levels, 1,
                                      D3D11_SDK_VERSION, device.ReleaseAndGetAddressOf(), &level,
                                      context.ReleaseAndGetAddressOf());

   if (FAILED(result)) {
      result = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, levels, 1, D3D11_SDK_VERSION,
                                 device.ReleaseAndGetAddressOf(), &level,
                                 context.ReleaseAndGetAddressOf());
   }

   return SUCCEEDED(result);
}

}  // namespace

int main(int argc, char **argv) {
   if (argc < 2) {
      std::printf("usage: prismshade-menu-test <PrismShade.addon>\n");
      return 1;
   }

   std::filesystem::path addon_path = argv[1];
   std::filesystem::path temporary = std::filesystem::temp_directory_path() / "prismshade-menu-test";
   std::filesystem::create_directories(temporary);

   {
      std::ofstream config(temporary / "PrismShadeEngine.ini", std::ios::trunc);
      config << "[INPUT]\nKeyOverlay=36,0,0,0\n";
   }

   HINSTANCE instance = GetModuleHandleW(nullptr);
   WNDCLASSW window_class = {};
   window_class.lpfnWndProc = test_window_proc;
   window_class.hInstance = instance;
   window_class.lpszClassName = L"PrismShadeMenuTest";
   RegisterClassW(&window_class);

   HWND window = CreateWindowExW(0, window_class.lpszClassName, L"PrismShade menu test", WS_OVERLAPPEDWINDOW,
                                 0, 0, kWidth, kHeight, nullptr, nullptr, instance, nullptr);

   if (window == nullptr) {
      std::printf("FAIL no test window\n");
      return 1;
   }

   ComPtr<ID3D11Device> device;
   ComPtr<ID3D11DeviceContext> context;

   if (!create_device(device, context)) {
      std::printf("FAIL no D3D11 device\n");
      return 1;
   }

   D3D11_TEXTURE2D_DESC description = {};
   description.Width = kWidth;
   description.Height = kHeight;
   description.MipLevels = 1;
   description.ArraySize = 1;
   description.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
   description.SampleDesc.Count = 1;
   description.Usage = D3D11_USAGE_DEFAULT;
   description.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;

   ComPtr<ID3D11Texture2D> target;

   if (FAILED(device->CreateTexture2D(&description, nullptr, target.ReleaseAndGetAddressOf()))) {
      std::printf("FAIL no offscreen target\n");
      return 1;
   }

   ComPtr<ID3D11RenderTargetView> target_view;
   device->CreateRenderTargetView(target.Get(), nullptr, target_view.ReleaseAndGetAddressOf());
   const float black[4] = {0.0f, 0.0f, 0.0f, 1.0f};
   context->ClearRenderTargetView(target_view.Get(), black);

   MSEffectRuntime runtime;
   std::string errors;

   if (!runtime.initialize(device.Get(), context.Get(), &errors)) {
      std::printf("FAIL runtime init: %s\n", errors.c_str());
      return 1;
   }

   if (argc >= 3) {
      MSEffectRuntimeSettings settings;
      settings.effect_search_paths.push_back(argv[2]);
      settings.texture_search_paths.push_back(argv[2]);
      runtime.set_settings(settings);

      if (!runtime.load_effects(kWidth, kHeight, &errors)) {
         std::printf("FAIL menu effect load: %s\n", errors.c_str());
         return 1;
      }
   }

   HMODULE addon = LoadLibraryW(addon_path.wstring().c_str());

   if (addon == nullptr) {
      std::printf("FAIL addon load\n");
      return 1;
   }

   auto menu_init = reinterpret_cast<bool (*)(const PrismShadeMenuHost *)>(
      GetProcAddress(addon, "PrismShadeMenuInit"));
   auto menu_render = reinterpret_cast<void (*)(ID3D11Texture2D *)>(
      GetProcAddress(addon, "PrismShadeMenuRender"));
   auto menu_open = reinterpret_cast<bool (*)()>(GetProcAddress(addon, "PrismShadeMenuOpen"));
   auto menu_toggle = reinterpret_cast<void (*)()>(GetProcAddress(addon, "PrismShadeMenuToggle"));
   auto menu_shutdown = reinterpret_cast<void (*)()>(GetProcAddress(addon, "PrismShadeMenuShutdown"));

   if (menu_init == nullptr || menu_render == nullptr || menu_open == nullptr || menu_toggle == nullptr
       || menu_shutdown == nullptr) {
      std::printf("FAIL addon exports\n");
      return 1;
   }

   PrismShadeMenuHost host;
   std::wstring addon_directory = temporary.wstring();
   std::wstring config_path = (temporary / "PrismShadeEngine.ini").wstring();
   host.window = window;
   host.device = device.Get();
   host.context = context.Get();
   host.runtime = &runtime;
   host.addon_directory = addon_directory.c_str();
   host.config_path = config_path.c_str();

   if (!menu_init(&host)) {
      std::printf("FAIL menu init\n");
      return 1;
   }

   if (menu_open()) {
      std::printf("FAIL menu started open\n");
      return 1;
   }

   // The overlay key arrives as WM_HOTKEY on the host window; the host's
   // subclassed window procedure must toggle the menu on that message.
   // WM_HOTKEY packs LOWORD=modifiers, HIWORD=virtual-key; the test config
   // registers VK_HOME (36) with no modifiers.
   const LPARAM home = MAKELPARAM(0, VK_HOME);
   SendMessageW(window, WM_HOTKEY, 0x5053, MAKELPARAM(0, VK_F1));
   if (menu_open()) {
      std::printf("FAIL wrong hotkey chord opened the menu\n");
      return 1;
   }
   SendMessageW(window, WM_HOTKEY, 0x5053, home);
   if (!menu_open()) {
      std::printf("FAIL hotkey message did not open the menu\n");
      return 1;
   }
   SendMessageW(window, WM_HOTKEY, 0x5053, home);
   if (menu_open()) {
      std::printf("FAIL hotkey message did not close the menu\n");
      return 1;
   }

   menu_render(target.Get());
   menu_toggle();

   if (!menu_open()) {
      std::printf("FAIL menu did not open\n");
      return 1;
   }

   menu_render(target.Get());

   D3D11_TEXTURE2D_DESC staging_desc = description;
   staging_desc.BindFlags = 0;
   staging_desc.Usage = D3D11_USAGE_STAGING;
   staging_desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;

   ComPtr<ID3D11Texture2D> staging;

   if (FAILED(device->CreateTexture2D(&staging_desc, nullptr, staging.ReleaseAndGetAddressOf()))) {
      std::printf("FAIL no staging texture\n");
      return 1;
   }

   context->CopyResource(staging.Get(), target.Get());

   D3D11_MAPPED_SUBRESOURCE mapped = {};

   if (FAILED(context->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &mapped))) {
      std::printf("FAIL readback\n");
      return 1;
   }

   std::size_t lit = 0;
   const auto *row = static_cast<const uint8_t *>(mapped.pData);

   for (uint32_t y = 0; y < kHeight; y++) {
      const auto *pixel = reinterpret_cast<const uint8_t *>(row + static_cast<std::size_t>(y) * mapped.RowPitch);

      for (uint32_t x = 0; x < kWidth; x++) {
         if (pixel[x * 4] != 0 || pixel[x * 4 + 1] != 0 || pixel[x * 4 + 2] != 0) {
            lit++;
         }
      }
   }

   context->Unmap(staging.Get(), 0);
   menu_shutdown();

   // BUG-027 / BUG-028 / BUG-001 regression: shutdown resets transient menu state
   // and a clean re-initialization (including under a non-ASCII addon directory)
   // works without stale state, ImGui teardown races, or ANSI path throws.
   if (menu_open()) {
      std::printf("FAIL menu stayed open after shutdown\n");
      return 1;
   }
   std::filesystem::path unicode_dir = temporary / L"reinit-\u0442\u0435\u0441\u0442-caf\u00E9";
   std::filesystem::create_directories(unicode_dir);
   std::wstring unicode_dir_w = unicode_dir.wstring();
   host.addon_directory = unicode_dir_w.c_str();
   if (!menu_init(&host)) {
      std::printf("FAIL menu re-init\n");
      return 1;
   }
   if (menu_open()) {
      std::printf("FAIL menu started open on re-init\n");
      return 1;
   }
   menu_toggle();
   if (!menu_open()) {
      std::printf("FAIL menu toggle on re-init\n");
      return 1;
   }
   menu_render(target.Get());
   menu_shutdown();

   FreeLibrary(addon);
   DestroyWindow(window);
   UnregisterClassW(window_class.lpszClassName, instance);
   std::error_code cleanup_ec;
   std::filesystem::remove_all(temporary, cleanup_ec);

   std::printf("menu pixels drawn: %zu\n", lit);

   if (lit < 10000) {
      std::printf("FAIL menu drew almost nothing\n");
      return 1;
   }

   std::printf("menu host checks passed\n");
   return 0;
}
