// Control for the D3D11 -> D3D12 passthrough presenter bridge (slice 1).
//
// Part 1 drives the presenter directly on a real D3D11 device and a hidden
// window: companion D3D12 device, flip-model swapchain, shared ring textures
// and shared fences, three slots, resize (draining both devices first) and
// teardown.
//
// Part 2 drives OverlayRender::initialize(..., allowInterop=true) and draws a
// blank frame end to end: raw pass into the shared ring colour target, menu
// target clear, D3D12 composite and Present, then a resize and a second frame.

#include "../overlay/MSInteropPresenter.h"
#include "../overlay/MSOverlayRender.h"

#include <d3d11.h>
#include <windows.h>
#include <wrl/client.h>

#include <cmath>
#include <cstdio>
#include <cstring>
#include <stdexcept>
#include <string>
#include <vector>

using Microsoft::WRL::ComPtr;
using prismshade::windows::InteropPresenter;
using prismshade::windows::OverlayRender;

namespace {

constexpr UINT kWidth = 320;
constexpr UINT kHeight = 180;
constexpr LPCWSTR kWindowClass = L"PrismShadeInteropBridgeTest";

void require(bool condition, const char *message)
{
   if (!condition) throw std::runtime_error(message);
}

LRESULT CALLBACK window_proc(HWND window, UINT message, WPARAM wparam, LPARAM lparam)
{
   return DefWindowProcW(window, message, wparam, lparam);
}

void render_slot(ID3D11DeviceContext *context, const InteropPresenter::SlotView &view, float seed)
{
   require(view.colour != nullptr && view.colourRtv != nullptr, "colour target unavailable");
   require(view.ui != nullptr && view.uiRtv != nullptr, "UI target unavailable");
   require(view.mv != nullptr && view.mvRtv != nullptr, "motion vector target unavailable");
   require(view.depth != nullptr && view.depthRtv != nullptr, "depth target unavailable");
   const float colour[4] = {0.2f + 0.05f * seed, 0.4f, 0.6f, 1.0f};
   const float ui[4] = {0.25f, 0.125f, 0.0f, 0.5f};
   const float motion[4] = {0.001f * seed, -0.001f * seed, 0.0f, 0.0f};
   const float depth[4] = {0.25f, 0.0f, 0.0f, 0.0f};
   context->ClearRenderTargetView(view.colourRtv, colour);
   context->ClearRenderTargetView(view.uiRtv, ui);
   context->ClearRenderTargetView(view.mvRtv, motion);
   context->ClearRenderTargetView(view.depthRtv, depth);
}

}  // namespace

int main()
{
   try {
      const HINSTANCE instance = GetModuleHandleW(nullptr);
      WNDCLASSW windowClass{};
      windowClass.lpfnWndProc = window_proc;
      windowClass.hInstance = instance;
      windowClass.lpszClassName = kWindowClass;
      if (RegisterClassW(&windowClass) == 0 && GetLastError() != ERROR_CLASS_ALREADY_EXISTS) {
         std::fprintf(stderr, "interop bridge test: window class failed\n");
         return 1;
      }
      const HWND window = CreateWindowExW(0, kWindowClass, L"PrismShade interop bridge control",
         WS_POPUP, 0, 0, static_cast<int>(kWidth), static_cast<int>(kHeight), nullptr, nullptr,
         instance, nullptr);
      if (window == nullptr) {
         std::fprintf(stderr, "interop bridge test: window creation failed\n");
         return 1;
      }

      ComPtr<ID3D11Device> device;
      ComPtr<ID3D11DeviceContext> context;
      const HRESULT created = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr,
         D3D11_CREATE_DEVICE_BGRA_SUPPORT, nullptr, 0, D3D11_SDK_VERSION, device.GetAddressOf(),
         nullptr, context.GetAddressOf());
      if (FAILED(created)) {
         std::printf("SKIP interop bridge unavailable: D3D11 device creation HRESULT=0x%08lx\n",
            static_cast<unsigned long>(created));
         DestroyWindow(window);
         return 3;
      }

      InteropPresenter presenter;
      std::string error;
      if (!presenter.initialize(device.Get(), context.Get(), window, kWidth, kHeight, &error)) {
         std::printf("SKIP interop bridge unavailable: %s\n", error.c_str());
         DestroyWindow(window);
         return 3;
      }
      require(presenter.active(), "presenter not active after initialize");
      require(presenter.width() == kWidth && presenter.height() == kHeight, "presenter size mismatch");

      const int frames = static_cast<int>(InteropPresenter::kSlots) * 2;
      for (int frame = 0; frame < frames; ++frame) {
         InteropPresenter::SlotView view{};
         require(presenter.begin_frame(view), "begin_frame failed");
         render_slot(context.Get(), view, static_cast<float>(frame));
         const HRESULT presented = presenter.present((frame % 2) == 0);
         if (FAILED(presented)) {
            char text[96]{};
            std::snprintf(text, sizeof(text), "present failed HRESULT=0x%08lx",
               static_cast<unsigned long>(presented));
            throw std::runtime_error(text);
         }
      }
      require(presenter.drain(), "drain before resize failed");
      require(presenter.resize(160, 90), "resize failed");
      require(presenter.width() == 160 && presenter.height() == 90, "resized dimensions wrong");
      for (int frame = 0; frame < 3; ++frame) {
         InteropPresenter::SlotView view{};
         require(presenter.begin_frame(view), "begin_frame after resize failed");
         render_slot(context.Get(), view, static_cast<float>(frame));
         require(SUCCEEDED(presenter.present(frame == 1)), "present after resize failed");
      }
      require(presenter.drain(), "final drain failed");
      presenter.shutdown();
      require(!presenter.active(), "presenter still active after shutdown");

      // End-to-end OverlayRender path with the presenter active: blank frame,
      // ring colour target, UI target clear, D3D12 composite, resize, frame 2.
      {
         OverlayRender renderer;
         if (!renderer.initialize(window, 0, true)) {
            const std::string why = renderer.bridge_error();
            if (!why.empty()) {
               std::printf("SKIP interop bridge unavailable: %s\n", why.c_str());
               DestroyWindow(window);
               return 3;
            }
            throw std::runtime_error("OverlayRender initialize failed");
         }
         require(renderer.interop_active(), "OverlayRender did not activate the bridge");
         renderer.set_motion_vectors_enabled(true);
         require(renderer.resize(kWidth, kHeight, 0), "OverlayRender resize failed");
         {
            // The under-UI scene service calls resample_scene_depth before the
            // overlay's own draw.  It must work on a fresh interop renderer and
            // write into a private scratch target, never the presented slot.
            ID3D11Device *overlayDevice = renderer.engine_device();
            ID3D11DeviceContext *overlayContext = renderer.engine_context();
            require(overlayDevice != nullptr && overlayContext != nullptr,
               "overlay engine device unavailable");
            D3D11_TEXTURE2D_DESC colourDesc{};
            colourDesc.Width = kWidth;
            colourDesc.Height = kHeight;
            colourDesc.MipLevels = 1;
            colourDesc.ArraySize = 1;
            colourDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
            colourDesc.SampleDesc.Count = 1;
            colourDesc.Usage = D3D11_USAGE_DEFAULT;
            colourDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
            ComPtr<ID3D11Texture2D> colour;
            ComPtr<ID3D11ShaderResourceView> colourView;
            require(SUCCEEDED(overlayDevice->CreateTexture2D(&colourDesc, nullptr, colour.GetAddressOf()))
               && SUCCEEDED(overlayDevice->CreateShaderResourceView(colour.Get(), nullptr, colourView.GetAddressOf())),
               "resample colour source creation failed");

            D3D11_TEXTURE2D_DESC depthDesc = colourDesc;
            depthDesc.Format = DXGI_FORMAT_R32_FLOAT;
            const std::vector<float> depthValues(static_cast<std::size_t>(kWidth) * kHeight, 0.35f);
            D3D11_SUBRESOURCE_DATA depthData{};
            depthData.pSysMem = depthValues.data();
            depthData.SysMemPitch = kWidth * sizeof(float);
            ComPtr<ID3D11Texture2D> depth;
            ComPtr<ID3D11ShaderResourceView> depthView;
            require(SUCCEEDED(overlayDevice->CreateTexture2D(&depthDesc, &depthData, depth.GetAddressOf()))
               && SUCCEEDED(overlayDevice->CreateShaderResourceView(depth.Get(), nullptr, depthView.GetAddressOf())),
               "resample depth source creation failed");

            ID3D11Texture2D *resampled = renderer.resample_scene_depth(colourView.Get(),
               depthView.Get(), kWidth, kHeight, nullptr);
            require(resampled != nullptr, "resample_scene_depth returned no target");

            D3D11_TEXTURE2D_DESC stagingDesc{};
            stagingDesc.Width = kWidth;
            stagingDesc.Height = kHeight;
            stagingDesc.MipLevels = 1;
            stagingDesc.ArraySize = 1;
            stagingDesc.Format = DXGI_FORMAT_R32_TYPELESS;
            stagingDesc.SampleDesc.Count = 1;
            stagingDesc.Usage = D3D11_USAGE_STAGING;
            stagingDesc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
            ComPtr<ID3D11Texture2D> staging;
            require(SUCCEEDED(overlayDevice->CreateTexture2D(&stagingDesc, nullptr, staging.GetAddressOf())),
               "resample staging creation failed");
            overlayContext->CopyResource(staging.Get(), resampled);
            D3D11_MAPPED_SUBRESOURCE mapped{};
            require(SUCCEEDED(overlayContext->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &mapped)),
               "resample staging map failed");
            const auto *row = static_cast<const unsigned char *>(mapped.pData)
               + static_cast<std::size_t>(kHeight / 2) * mapped.RowPitch;
            float sampled = 0.0f;
            std::memcpy(&sampled, row + (kWidth / 2) * sizeof(float), sizeof(sampled));
            overlayContext->Unmap(staging.Get(), 0);
            require(std::fabs(sampled - 0.35f) < 0.02f, "resample_scene_depth lost the depth value");
         }
         require(renderer.draw(false, true, true), "OverlayRender first draw failed");
         require(renderer.motion_vector_frame().reset, "first MV frame must reset");
         require(SUCCEEDED(renderer.last_result()), "OverlayRender first Present failed");
         require(renderer.presented() >= 1, "OverlayRender did not present");
         renderer.set_mv_debug(true);
         require(renderer.resize(160, 90, 0), "OverlayRender second resize failed");
         require(renderer.draw(false, true, true), "OverlayRender second draw failed");
         require(renderer.motion_vector_frame().reset, "first MV frame after resize must reset");
         require(SUCCEEDED(renderer.last_result()), "OverlayRender second Present failed");
         UINT presentedWidth = 0;
         UINT presentedHeight = 0;
         renderer.present_size(presentedWidth, presentedHeight);
         require(presentedWidth == 160 && presentedHeight == 90, "OverlayRender size after resize wrong");
      }

      DestroyWindow(window);
      std::printf("interop bridge control passed (swapchain, shared ring, fences, resize, teardown, overlay path)\n");
      return 0;
   } catch (const std::exception &failure) {
      std::fprintf(stderr, "interop bridge control failed: %s\n", failure.what());
      return 1;
   }
}
