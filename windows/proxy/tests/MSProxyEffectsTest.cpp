// Direct integration test for the proxy's present path: calls the same
// proxy_effects_present entry the DXGI hook uses, against a real swap chain,
// then reads the frame back before it is presented. No PrismShade is involved.

#include "MSProxyEffects.h"

#include <wrl/client.h>

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>

#include <d3d11.h>
#include <dxgi1_2.h>
#include <windows.h>

using Microsoft::WRL::ComPtr;

namespace {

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
      std::printf("usage: prismshade_proxy_effects_test <PrismShade.addon>\n");
      return 1;
   }

   wchar_t executable[32768] = {};

   if (GetModuleFileNameW(nullptr, executable, 32768) == 0) {
      return 1;
   }

   std::filesystem::path directory = std::filesystem::path(executable).parent_path();
   std::filesystem::path addon = argv[1];
   std::filesystem::path installed_addon = directory / "PrismShade.addon";

   if (std::filesystem::exists(addon) && addon != installed_addon) {
      std::error_code code;
      std::filesystem::copy_file(addon, installed_addon, std::filesystem::copy_options::overwrite_existing, code);
   }

   std::filesystem::path shaders = directory / "test-shaders" / "Shaders";
   std::filesystem::create_directories(shaders);

   {
      std::ofstream effect(shaders / "proxy_effect.fx", std::ios::trunc);
      effect << "texture BackBufferTex : COLOR;\n"
                "sampler BackBuffer { Texture = BackBufferTex; };\n"
                "uniform float Scale = 0.5;\n"
                "void PostProcessVS(in uint id : SV_VertexID, out float4 position : SV_Position, out float2 uv : TEXCOORD)\n"
                "{\n"
                "  uv = float2((id << 1) & 2, id & 2);\n"
                "  position = float4(uv * float2(2, -2) + float2(-1, 1), 0, 1);\n"
                "}\n"
                "float4 PS_Proxy(float4 position : SV_Position, float2 uv : TEXCOORD0) : SV_Target\n"
                "{\n"
                "  return float4(tex2D(BackBuffer, uv).rgb * Scale, 1.0);\n"
                "}\n"
                "technique ProxyTest\n"
                "{\n"
                "  pass { VertexShader = PostProcessVS; PixelShader = PS_Proxy; }\n"
                "}\n";
   }

   {
      std::ofstream config(directory / "PrismShadeEngine.ini", std::ios::trunc);
      config << "[GENERAL]\n";
      config << "EffectSearchPaths=.\\test-shaders\\Shaders\\**\n";
      config << "TextureSearchPaths=.\\test-shaders\\Textures\\**\n";
      config << "PresetPath=.\\test-preset.ini\n";
      config << "[INPUT]\nKeyOverlay=36,0,0,0\n";
   }

   {
      std::ofstream preset(directory / "test-preset.ini", std::ios::trunc);
      preset << "Techniques=ProxyTest@proxy_effect.fx\n";
      preset << "TechniqueSorting=ProxyTest@proxy_effect.fx\n";
      preset << "[proxy_effect.fx]\n";
      preset << "Scale=0.5\n";
   }

   HINSTANCE instance = GetModuleHandleW(nullptr);
   WNDCLASSW window_class = {};
   window_class.lpfnWndProc = test_window_proc;
   window_class.hInstance = instance;
   window_class.lpszClassName = L"PrismShadeProxyEffectsTest";
   RegisterClassW(&window_class);

   HWND window = CreateWindowExW(0, window_class.lpszClassName, L"PrismShade proxy effects test",
                                 WS_OVERLAPPEDWINDOW, 0, 0, 320, 180, nullptr, nullptr, instance, nullptr);

   if (window == nullptr) {
      std::printf("FAIL window\n");
      return 1;
   }

   ComPtr<ID3D11Device> device;
   ComPtr<ID3D11DeviceContext> context;

   if (!create_device(device, context)) {
      std::printf("FAIL device\n");
      return 1;
   }

   ComPtr<IDXGIFactory1> factory;
   CreateDXGIFactory1(__uuidof(IDXGIFactory1), reinterpret_cast<void **>(factory.GetAddressOf()));

   DXGI_SWAP_CHAIN_DESC description = {};
   description.BufferDesc.Width = 320;
   description.BufferDesc.Height = 180;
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
   const float clear[4] = {0.4f, 0.6f, 0.8f, 1.0f};
   context->ClearRenderTargetView(view.Get(), clear);

   // Isolate the engine from the installed profile's effect library: this test
   // only wants the one shader it just wrote beside the executable.
   const std::filesystem::path isolated_profile = std::filesystem::temp_directory_path() / "prismshade-proxy-effects-profile";
   std::error_code isolatedError;
   std::filesystem::create_directories(isolated_profile, isolatedError);
   SetEnvironmentVariableW(L"LOCALAPPDATA", isolated_profile.c_str());
   if (!prismshade::windows::proxy_effects_init(swapchain.Get(), device.Get(), context.Get())) {
      std::printf("FAIL proxy effects init\n");
      return 1;
   }

   ComPtr<ID3D11Texture2D> result;
   swapchain->GetBuffer(0, __uuidof(ID3D11Texture2D), reinterpret_cast<void **>(result.GetAddressOf()));

   D3D11_TEXTURE2D_DESC staging_desc = {};
   result->GetDesc(&staging_desc);
   staging_desc.BindFlags = 0;
   staging_desc.Usage = D3D11_USAGE_STAGING;
   staging_desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;

   ComPtr<ID3D11Texture2D> staging;

   if (FAILED(device->CreateTexture2D(&staging_desc, nullptr, staging.GetAddressOf()))) {
      std::printf("FAIL staging\n");
      return 1;
   }

   const auto present_until_scaled = [&](unsigned long long frame, float &red, float &green, float &blue) {
      for (int attempt = 0; attempt < 100; ++attempt) {
         context->ClearRenderTargetView(view.Get(), clear);
         prismshade::windows::proxy_effects_present(swapchain.Get(), device.Get(), context.Get(), nullptr, frame + attempt);
         context->CopyResource(staging.Get(), result.Get());
         D3D11_MAPPED_SUBRESOURCE mapped = {};
         if (FAILED(context->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &mapped))) return false;
         const auto *row = static_cast<const uint8_t *>(mapped.pData)
            + static_cast<std::size_t>(staging_desc.Height / 2) * mapped.RowPitch;
         const auto *pixel = row + static_cast<std::size_t>(staging_desc.Width / 2) * 4;
         red = pixel[0] / 255.0f;
         green = pixel[1] / 255.0f;
         blue = pixel[2] / 255.0f;
         context->Unmap(staging.Get(), 0);
         if (std::fabs(red - 0.2f) <= 0.01f && std::fabs(green - 0.3f) <= 0.01f && std::fabs(blue - 0.4f) <= 0.01f) {
            return true;
         }
         Sleep(50);
      }
      return false;
   };

   float red = 0.0f;
   float green = 0.0f;
   float blue = 0.0f;
   bool ok = present_until_scaled(1, red, green, blue);
   std::printf("proxy effect pixel: %.3f %.3f %.3f\n", red, green, blue);
   bool reinitialized = false;
   if (ok) {
      // The overlay shuts the engine and addon down before replacing a renderer
      // (adapter change); a second init on the same device must work too.
      prismshade::windows::proxy_effects_shutdown();
      reinitialized = prismshade::windows::proxy_effects_init(swapchain.Get(), device.Get(), context.Get());
      if (reinitialized) {
         ok = present_until_scaled(101, red, green, blue);
         std::printf("proxy effect pixel after reinit: %.3f %.3f %.3f\n", red, green, blue);
      }
   }

   prismshade::windows::proxy_effects_shutdown();
   DestroyWindow(window);
   UnregisterClassW(window_class.lpszClassName, instance);

   if (!ok || !reinitialized || std::fabs(red - 0.2f) > 0.01f || std::fabs(green - 0.3f) > 0.01f || std::fabs(blue - 0.4f) > 0.01f) {
      std::printf("FAIL effect did not scale the presented frame\n");
      return 1;
   }

   std::printf("proxy effect checks passed\n");
   return 0;
}
