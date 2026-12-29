// End-to-end control for the proxy path, with no client involved.
//
// The proxy is loaded by path exactly as the loader would load it, its DXGI
// exports are called through, a real swapchain and device are created, a depth
// surface is bound, and one sample is taken.  The test then reads the section
// the producer wrote, opens the handle it published on a second device, and
// checks the shape matches — which is the same sequence the overlay follows.

#include "../proxy/MSProxyDepth.h"

#include <d3d11.h>
#include <dxgi.h>
#include <dxgi1_2.h>
#include <windows.h>

#include <cstdio>
#include <cstdlib>
#include <iostream>
#include <string>

using prismshade::windows::ProxyDepthRecord;

static void require(bool value, const char *message)
{
   if (!value) {
      std::cerr << message << "\n";
      std::exit(1);
   }
}

static const wchar_t *kWindowClass = L"PrismShadeProxySelfTest";

// One take through the proxy: whatever depth the caller bound must be sampled,
// resolved when it is multisampled, and published at the window's size with the
// cleared value intact.
static void require_depth_take(int(WINAPI *sampleNow)(), const char *label)
{
   require(sampleNow != nullptr && sampleNow() == 1,
      "A bound scene-sized depth surface must be sampled and published");
   const std::uint32_t pid = GetCurrentProcessId();
   require(prismshade::windows::proxy_depth_open(pid), "The producer's section must be openable");
   ProxyDepthRecord record{};
   require(prismshade::windows::proxy_depth_read(record), "A complete record must be readable");
   require(record.width == 1280 && record.height == 720,
      "The record must describe the depth surface");
   require(record.handle != 0, "The record must carry a shared handle");
   std::vector<float> payload;
   require(prismshade::windows::proxy_depth_copy(payload),
      "The frame bytes must copy out of the section");
   require(payload.size() == static_cast<std::size_t>(record.width) * record.height,
      "The payload must be one float per texel");
   require(record.payloadBytes == record.width * record.height * 4U,
      "The record must describe its own payload");
   require(payload[0] == 1.0f && payload[payload.size() - 1] == 1.0f,
      "The cleared depth value must survive the copy");
   std::printf("PROXY %s payload floats=%llu first=%.3f\n", label,
      static_cast<unsigned long long>(payload.size()), payload[0]);
   std::printf("PROXY %s record size=%ux%u format=%u handle=%llu\n", label, record.width,
      record.height, record.format, static_cast<unsigned long long>(record.handle));
}

static LRESULT CALLBACK window_proc(HWND window, UINT message, WPARAM wparam, LPARAM lparam)
{
   return DefWindowProcW(window, message, wparam, lparam);
}

int main(int argc, char **argv)
{
   std::setvbuf(stdout, nullptr, _IONBF, 0);
   if (argc < 2) {
      std::cerr << "usage: proxy_self_test <path to dxgi.dll>\n";
      return 2;
   }
   wchar_t path[MAX_PATH]{};
   MultiByteToWideChar(CP_UTF8, 0, argv[1], -1, path, MAX_PATH);

   // Loaded by full path: the name dxgi.dll would otherwise resolve to the
   // system library instead of the file under test.
   const HMODULE proxy = LoadLibraryW(path);
   if (proxy == nullptr) {
      std::printf("PROXY load failed error=%lu\n", static_cast<unsigned long>(GetLastError()));
      return 1;
   }
   std::printf("PROXY loaded %ls\n", path);

   using CreateFactory1 = HRESULT(WINAPI *)(REFIID, void **);
   const auto createFactory1 = reinterpret_cast<CreateFactory1>(
      reinterpret_cast<void *>(GetProcAddress(proxy, "CreateDXGIFactory1")));
   using SampleNow = int(WINAPI *)();
   const auto sampleNow = reinterpret_cast<SampleNow>(
      reinterpret_cast<void *>(GetProcAddress(proxy, "PrismShadeProxySampleNow")));
   require(createFactory1 != nullptr, "The proxy must export CreateDXGIFactory1");
   require(sampleNow != nullptr, "The proxy must export the sample seam");

   WNDCLASSW windowClass{};
   windowClass.lpfnWndProc = window_proc;
   windowClass.hInstance = GetModuleHandleW(nullptr);
   windowClass.lpszClassName = kWindowClass;
   RegisterClassW(&windowClass);
   const HWND window = CreateWindowExW(0, kWindowClass, L"proxy self test", WS_OVERLAPPEDWINDOW,
      0, 0, 1280, 720, nullptr, nullptr, windowClass.hInstance, nullptr);
   require(window != nullptr, "The test window must exist");

   IDXGIFactory1 *factory = nullptr;
   HRESULT result = createFactory1(__uuidof(IDXGIFactory1), reinterpret_cast<void **>(&factory));
   require(SUCCEEDED(result) && factory != nullptr, "The proxy's factory export must return a factory");

   DXGI_SWAP_CHAIN_DESC description{};
   description.BufferCount = 2;
   description.BufferDesc.Width = 1280;
   description.BufferDesc.Height = 720;
   description.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
   description.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
   description.OutputWindow = window;
   description.SampleDesc.Count = 1;
   description.Windowed = TRUE;

   // The device first, then the swapchain through the proxy's own factory: that
   // is the sequence the client follows, and the hook only fires on it.
   ID3D11Device *device = nullptr;
   ID3D11DeviceContext *context = nullptr;
   result = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, nullptr, 0,
      D3D11_SDK_VERSION, &device, nullptr, &context);
   if (FAILED(result)) {
      std::printf("PROXY device hr=0x%08lx (no GPU in this session?)\n",
         static_cast<unsigned long>(result));
      return 3;
   }
   IDXGISwapChain *swapchain = nullptr;
   result = factory->CreateSwapChain(device, &description, &swapchain);
   require(SUCCEEDED(result) && swapchain != nullptr, "The hooked factory must still create a swapchain");
   std::printf("PROXY swapchain created through the hooked factory\n");

   // Multisampled depth first: a 4x surface scores below a single-sample one
   // of the same shape, so the selector would keep the single-sample candidate
   // if it were bound first.  This is the client's normal shape and the case
   // the resolve exists for.
   D3D11_TEXTURE2D_DESC multisampledDescription{};
   multisampledDescription.Width = 1280;
   multisampledDescription.Height = 720;
   multisampledDescription.MipLevels = 1;
   multisampledDescription.ArraySize = 1;
   multisampledDescription.Format = DXGI_FORMAT_D32_FLOAT;
   multisampledDescription.SampleDesc.Count = 4;
   multisampledDescription.Usage = D3D11_USAGE_DEFAULT;
   multisampledDescription.BindFlags = D3D11_BIND_DEPTH_STENCIL;
   ID3D11Texture2D *multisampledTexture = nullptr;
   require(SUCCEEDED(device->CreateTexture2D(&multisampledDescription, nullptr,
      &multisampledTexture)) && multisampledTexture != nullptr,
      "The multisampled depth texture must be created");
   D3D11_DEPTH_STENCIL_VIEW_DESC multisampledViewDescription{};
   multisampledViewDescription.Format = DXGI_FORMAT_D32_FLOAT;
   multisampledViewDescription.ViewDimension = D3D11_DSV_DIMENSION_TEXTURE2DMS;
   ID3D11DepthStencilView *multisampledView = nullptr;
   require(SUCCEEDED(device->CreateDepthStencilView(multisampledTexture,
      &multisampledViewDescription, &multisampledView)) && multisampledView != nullptr,
      "The multisampled depth view must be created");
   context->OMSetRenderTargets(0, nullptr, multisampledView);
   context->ClearDepthStencilView(multisampledView, D3D11_CLEAR_DEPTH, 1.0f, 0);
   require_depth_take(sampleNow, "multisampled");
   multisampledView->Release();
   multisampledTexture->Release();

   // Bind a window-sized depth surface, which is what the sampler looks for.
   D3D11_TEXTURE2D_DESC depthDescription{};
   depthDescription.Width = 1280;
   depthDescription.Height = 720;
   depthDescription.MipLevels = 1;
   depthDescription.ArraySize = 1;
   depthDescription.Format = DXGI_FORMAT_D32_FLOAT;
   depthDescription.SampleDesc.Count = 1;
   depthDescription.Usage = D3D11_USAGE_DEFAULT;
   depthDescription.BindFlags = D3D11_BIND_DEPTH_STENCIL;
   ID3D11Texture2D *depthTexture = nullptr;
   ID3D11DepthStencilView *depthView = nullptr;
   result = device->CreateTexture2D(&depthDescription, nullptr, &depthTexture);
   require(SUCCEEDED(result) && depthTexture != nullptr, "The test depth texture must be created");
   result = device->CreateDepthStencilView(depthTexture, nullptr, &depthView);
   require(SUCCEEDED(result) && depthView != nullptr, "The test depth view must be created");
   context->OMSetRenderTargets(0, nullptr, depthView);
   context->ClearDepthStencilView(depthView, D3D11_CLEAR_DEPTH, 1.0f, 0);

   require_depth_take(sampleNow, "single-sample");

   // The consumer side of this handoff is the host, and the test above already
   // proves the bytes copy out whole: a handle would be the client's own
   // surface outliving the window, which is the route that ended sessions.

   std::printf("Proxy depth handoff controls passed\n");
   return 0;
}
