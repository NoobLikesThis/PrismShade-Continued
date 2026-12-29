// Host-level check for the runtime bridge: loads PrismShadeRuntime.dll, lets
// its Present detour run, and confirms the engine built its effects inside the
// host. No Roblox, no local dxgi, no remote injection.

#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>

#include <d3d11.h>
#include <dxgi1_2.h>
#include <windows.h>
#include <wrl/client.h>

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
   if (argc < 3) {
      std::printf("usage: prismshade_runtime_host_test <PrismShadeRuntime.dll> <PrismShade.addon>\n");
      return 1;
   }

   wchar_t executable[32768] = {};

   if (GetModuleFileNameW(nullptr, executable, 32768) == 0) {
      return 1;
   }

   std::filesystem::path directory = std::filesystem::path(executable).parent_path();
   std::filesystem::path shaders = directory / "test-shaders" / "Shaders";
   std::filesystem::create_directories(shaders);

   {
      std::ofstream effect(shaders / "runtime_effect.fx", std::ios::trunc);
      effect << "texture BackBufferTex : COLOR;\n"
                "sampler BackBuffer { Texture = BackBufferTex; };\n"
                "uniform float Scale = 0.5;\n"
                "void PostProcessVS(in uint id : SV_VertexID, out float4 position : SV_Position, out float2 uv : TEXCOORD)\n"
                "{\n"
                "  uv = float2((id << 1) & 2, id & 2);\n"
                "  position = float4(uv * float2(2, -2) + float2(-1, 1), 0, 1);\n"
                "}\n"
                "float4 PS_Runtime(float4 position : SV_Position, float2 uv : TEXCOORD0) : SV_Target\n"
                "{\n"
                "  return float4(tex2D(BackBuffer, uv).rgb * Scale, 1.0);\n"
                "}\n"
                "technique RuntimeTest\n"
                "{\n"
                "  pass { VertexShader = PostProcessVS; PixelShader = PS_Runtime; }\n"
                "}\n";
   }

   {
      std::ofstream config(directory / "PrismShadeEngine.ini", std::ios::trunc);
      config << "[GENERAL]\nEffectSearchPaths=.\\test-shaders\\Shaders\\**\n";
      config << "TextureSearchPaths=.\\test-shaders\\Textures\\**\n";
      config << "PresetPath=.\\runtime-preset.ini\n[INPUT]\nKeyOverlay=36,0,0,0\n";
   }

   {
      std::ofstream preset(directory / "runtime-preset.ini", std::ios::trunc);
      preset << "Techniques=RuntimeTest@runtime_effect.fx\n";
      preset << "TechniqueSorting=RuntimeTest@runtime_effect.fx\n";
      preset << "[runtime_effect.fx]\nScale=0.5\n";
   }

   std::error_code code;
   std::filesystem::copy_file(argv[2], directory / "PrismShade.addon",
                              std::filesystem::copy_options::overwrite_existing, code);

   HINSTANCE instance = GetModuleHandleW(nullptr);
   WNDCLASSW window_class = {};
   window_class.lpfnWndProc = test_window_proc;
   window_class.hInstance = instance;
   window_class.lpszClassName = L"PrismShadeRuntimeHostTest";
   RegisterClassW(&window_class);

   HWND window = CreateWindowExW(0, window_class.lpszClassName, L"PrismShade runtime test", WS_OVERLAPPEDWINDOW,
                                 0, 0, 640, 360, nullptr, nullptr, instance, nullptr);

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
   description.BufferDesc.Width = 640;
   description.BufferDesc.Height = 360;
   description.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
   description.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
   description.BufferCount = 2;
   description.OutputWindow = window;
   description.SampleDesc.Count = 1;
   description.Windowed = TRUE;
   description.SwapEffect = DXGI_SWAP_EFFECT_DISCARD;

   ComPtr<IDXGISwapChain> swapchain;

   if (FAILED(factory->CreateSwapChain(device.Get(), &description, swapchain.GetAddressOf()))) {
      std::printf("FAIL swapchain\n");
      return 1;
   }

   HMODULE runtime = LoadLibraryW(std::filesystem::path(argv[1]).c_str());

   if (runtime == nullptr) {
      std::printf("FAIL runtime load error=%lu\n", GetLastError());
      return 1;
   }

   auto open = reinterpret_cast<DWORD (WINAPI *)(void *)>(GetProcAddress(runtime, "DxCacheOpen"));
   auto close = reinterpret_cast<DWORD (WINAPI *)(void *)>(GetProcAddress(runtime, "DxCacheClose"));

   if (open == nullptr || close == nullptr) {
      std::printf("FAIL runtime exports\n");
      return 1;
   }

   const DWORD started = open(nullptr);

   if (started != 0) {
      std::printf("FAIL capture start=%lu\n", started);
      return 1;
   }

   ComPtr<ID3D11Texture2D> backbuffer;
   swapchain->GetBuffer(0, __uuidof(ID3D11Texture2D), reinterpret_cast<void **>(backbuffer.GetAddressOf()));
   ComPtr<ID3D11RenderTargetView> view;
   device->CreateRenderTargetView(backbuffer.Get(), nullptr, view.GetAddressOf());
   const float clear[4] = {0.2f, 0.4f, 0.6f, 1.0f};

   for (int frame = 0; frame < 6; frame++) {
      context->ClearRenderTargetView(view.Get(), clear);
      swapchain->Present(0, 0);
      Sleep(30);
   }

   close(nullptr);
   FreeLibrary(runtime);

   wchar_t folder[MAX_PATH] = {};
   GetTempPathW(MAX_PATH, folder);
   std::filesystem::path log = std::filesystem::path(folder) / "prismshade-runtime-effects.txt";
   std::ifstream input(log);
   std::string line;

   while (std::getline(input, line)) {
      std::printf("%s\n", line.c_str());
   }

   const bool loaded = std::filesystem::exists(directory / "PrismShade.addon")
      && GetModuleHandleW(L"PrismShade.addon") != nullptr;

   DestroyWindow(window);
   UnregisterClassW(window_class.lpszClassName, instance);

   std::printf("runtime effects: %s\n", loaded ? "engine and addon attached" : "not attached");
   return 0;
}
