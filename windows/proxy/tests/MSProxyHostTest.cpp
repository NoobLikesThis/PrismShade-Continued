// Integration smoke test for the dxgi proxy: loads it by full path, creates a
// real swap chain through its hooked factory, presents once so the proxy starts
// the engine and the menu, then opens the menu and checks the frame again.

#include <wrl/client.h>

#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include <d3d11.h>
#include <dxgi1_2.h>
#include <windows.h>

using Microsoft::WRL::ComPtr;

namespace {

using CreateFactory1Fn = HRESULT(WINAPI *)(REFIID, void **);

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
      std::printf("usage: prismshade_proxy_test <dxgi.dll>\n");
      return 1;
   }

   std::filesystem::path proxy_path = argv[1];
   std::filesystem::path directory = proxy_path.parent_path();
   std::filesystem::path config_path = directory / "ReShade.ini";

   if (!std::filesystem::exists(config_path)) {
      std::ofstream config(config_path, std::ios::trunc);
      config << "[GENERAL]\nEffectSearchPaths=.\\reshade-shaders\\Shaders\\**\n";
      config << "TextureSearchPaths=.\\reshade-shaders\\Textures\\**\n";
      config << "[INPUT]\nKeyOverlay=36,0,0,0\n";
   }

   HMODULE proxy = LoadLibraryW(proxy_path.wstring().c_str());

   if (proxy == nullptr) {
      std::printf("FAIL proxy load error=%lu\n", GetLastError());
      return 1;
   }

   auto create_factory = reinterpret_cast<CreateFactory1Fn>(
      GetProcAddress(proxy, "CreateDXGIFactory1"));

   if (create_factory == nullptr) {
      std::printf("FAIL proxy factory export\n");
      return 1;
   }

   ComPtr<IDXGIFactory1> factory;

   if (FAILED(create_factory(__uuidof(IDXGIFactory1), reinterpret_cast<void **>(factory.GetAddressOf())))) {
      std::printf("FAIL factory create\n");
      return 1;
   }

   HINSTANCE instance = GetModuleHandleW(nullptr);
   WNDCLASSW window_class = {};
   window_class.lpfnWndProc = test_window_proc;
   window_class.hInstance = instance;
   window_class.lpszClassName = L"PrismShadeProxyTest";
   RegisterClassW(&window_class);

   HWND window = CreateWindowExW(0, window_class.lpszClassName, L"PrismShade proxy test", WS_OVERLAPPEDWINDOW,
                                 0, 0, 960, 540, nullptr, nullptr, instance, nullptr);

   if (window == nullptr) {
      std::printf("FAIL test window\n");
      return 1;
   }

   ComPtr<ID3D11Device> device;
   ComPtr<ID3D11DeviceContext> context;

   if (!create_device(device, context)) {
      std::printf("FAIL D3D11 device\n");
      return 1;
   }

   DXGI_SWAP_CHAIN_DESC description = {};
   description.BufferDesc.Width = 960;
   description.BufferDesc.Height = 540;
   description.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
   description.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
   description.BufferCount = 2;
   description.OutputWindow = window;
   description.SampleDesc.Count = 1;
   description.Windowed = TRUE;
   description.SwapEffect = DXGI_SWAP_EFFECT_SEQUENTIAL;

   ComPtr<IDXGISwapChain> swapchain;

   if (FAILED(factory->CreateSwapChain(device.Get(), &description, swapchain.GetAddressOf()))) {
      std::printf("FAIL swapchain\n");
      return 1;
   }

   ComPtr<ID3D11Texture2D> backbuffer;
   swapchain->GetBuffer(0, __uuidof(ID3D11Texture2D), reinterpret_cast<void **>(backbuffer.GetAddressOf()));
   ComPtr<ID3D11RenderTargetView> view;
   device->CreateRenderTargetView(backbuffer.Get(), nullptr, view.GetAddressOf());
   const float clear[4] = {0.1f, 0.2f, 0.3f, 1.0f};
   context->ClearRenderTargetView(view.Get(), clear);

   HRESULT present = swapchain->Present(0, 0);

   if (FAILED(present)) {
      std::printf("FAIL present 0x%08lx\n", present);
      return 1;
   }

   HMODULE addon = GetModuleHandleW(L"PrismShade.addon");

   if (addon == nullptr) {
      std::printf("FAIL addon not loaded by proxy\n");
      return 1;
   }

   std::printf("proxy presented; addon loaded at %p\n", static_cast<void *>(addon));

   auto toggle = reinterpret_cast<void (*)()>(GetProcAddress(addon, "PrismShadeMenuToggle"));
   auto open = reinterpret_cast<bool (*)()>(GetProcAddress(addon, "PrismShadeMenuOpen"));

   if (toggle == nullptr || open == nullptr) {
      std::printf("FAIL addon menu exports\n");
      return 1;
   }

   if (open()) {
      std::printf("FAIL menu started open\n");
      return 1;
   }

   toggle();

   if (!open()) {
      std::printf("FAIL menu did not open\n");
      return 1;
   }

   const float menu_clear[4] = {0.0f, 0.0f, 0.0f, 1.0f};
   context->ClearRenderTargetView(view.Get(), menu_clear);
   present = swapchain->Present(0, 0);

   if (FAILED(present)) {
      std::printf("FAIL present with menu 0x%08lx\n", present);
      return 1;
   }

   swapchain->GetBuffer(0, __uuidof(ID3D11Texture2D), reinterpret_cast<void **>(backbuffer.ReleaseAndGetAddressOf()));

   D3D11_TEXTURE2D_DESC staging_desc = {};
   backbuffer->GetDesc(&staging_desc);
   staging_desc.BindFlags = 0;
   staging_desc.Usage = D3D11_USAGE_STAGING;
   staging_desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;

   ComPtr<ID3D11Texture2D> staging;

   if (FAILED(device->CreateTexture2D(&staging_desc, nullptr, staging.GetAddressOf()))) {
      std::printf("FAIL staging\n");
      return 1;
   }

   context->CopyResource(staging.Get(), backbuffer.Get());

   D3D11_MAPPED_SUBRESOURCE mapped = {};

   if (FAILED(context->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &mapped))) {
      std::printf("FAIL readback\n");
      return 1;
   }

   std::size_t lit = 0;
   const auto *row = static_cast<const uint8_t *>(mapped.pData);

   for (uint32_t y = 0; y < staging_desc.Height; y++) {
      const auto *pixel = reinterpret_cast<const uint8_t *>(row + static_cast<std::size_t>(y) * mapped.RowPitch);

      for (uint32_t x = 0; x < staging_desc.Width; x++) {
         if (pixel[x * 4] != 0 || pixel[x * 4 + 1] != 0 || pixel[x * 4 + 2] != 0) {
            lit++;
         }
      }
   }

   context->Unmap(staging.Get(), 0);
   std::printf("frame pixels with menu: %zu\n", lit);

   DestroyWindow(window);
   UnregisterClassW(window_class.lpszClassName, instance);
   FreeLibrary(proxy);

   if (lit < 1000) {
      std::printf("FAIL menu did not draw onto the swap chain\n");
      return 1;
   }

   std::printf("proxy host checks passed\n");
   return 0;
}
