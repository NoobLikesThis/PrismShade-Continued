// End-to-end Under-UI hardware ray tracing control.
//
// Drives OverlayRender's D3D11 -> D3D12 standalone handoff with a synthetic
// pre-UI scene (floor + wall), measured camera, raw reversed-Z depth, camera
// motion vectors and the DXR pass, then reads the graded scene colour back on
// the D3D11 device.  Exercises the real shared-slot + fence path used by the
// Under-UI scene service.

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
using prismshade::windows::OverlayRender;

namespace {

constexpr UINT kWidth = 320;
constexpr UINT kHeight = 180;
constexpr LPCWSTR kWindowClass = L"PrismShadeUnderUiRayTracingTest";

void require(bool condition, const char *message)
{
   if (!condition) throw std::runtime_error(message);
}

LRESULT CALLBACK window_proc(HWND window, UINT message, WPARAM wparam, LPARAM lparam)
{
   return DefWindowProcW(window, message, wparam, lparam);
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
         std::printf("FAIL window class\n");
         return 1;
      }
      const HWND window = CreateWindowExW(0, kWindowClass, L"PrismShade under-UI RT control",
         WS_POPUP, 0, 0, static_cast<int>(kWidth), static_cast<int>(kHeight), nullptr, nullptr,
         instance, nullptr);
      if (window == nullptr) {
         std::printf("FAIL window creation\n");
         return 1;
      }

      OverlayRender renderer;
      if (!renderer.initialize(window, 0, true)) {
         std::printf("SKIP overlay renderer initialize failed: %s\n", renderer.bridge_error());
         DestroyWindow(window);
         return 3;
      }
      if (!renderer.interop_active()) {
         std::printf("SKIP D3D12 interop presenter unavailable: %s\n", renderer.bridge_error());
         DestroyWindow(window);
         return 3;
      }
      if (!renderer.raytracing_available()) {
         std::printf("SKIP hardware ray tracing unavailable: %s\n", renderer.raytracing_status());
         DestroyWindow(window);
         return 3;
      }
      std::printf("ok   overlay hardware ray tracing available (%s)\n", renderer.raytracing_status());
      require(renderer.resize(kWidth, kHeight, 0), "OverlayRender resize failed");

      ID3D11Device *device = renderer.engine_device();
      ID3D11DeviceContext *context = renderer.engine_context();
      require(device != nullptr && context != nullptr, "overlay device unavailable");

      const double tanY = std::tan(70.0 * 3.14159265358979323846 / 360.0);
      const double aspect = static_cast<double>(kWidth) / kHeight;
      const double tanX = tanY * aspect;
      const float fovRadians = static_cast<float>(70.0 * 3.14159265358979323846 / 180.0);
      const float projectionX = static_cast<float>(1.0 / (aspect * tanY));
      const float projectionY = static_cast<float>(1.0 / tanY);
      const float worldToView[12] = {1.0f, 0.0f, 0.0f, 0.0f,
                                     0.0f, 1.0f, 0.0f, 0.0f,
                                     0.0f, 0.0f, 1.0f, 0.0f};

      std::vector<unsigned char> colourBase(static_cast<size_t>(kWidth) * kHeight * 4, 0);
      std::vector<unsigned char> colourPixels(static_cast<size_t>(kWidth) * kHeight * 4, 0);
      std::vector<float> depthPixels(static_cast<size_t>(kWidth) * kHeight, 0.0f);
      for (UINT y = 0; y < kHeight; ++y) {
         for (UINT x = 0; x < kWidth; ++x) {
            const double u = (x + 0.5) / kWidth;
            const double v = (y + 0.5) / kHeight;
            const double dx = (u * 2.0 - 1.0) * tanX;
            const double dy = (1.0 - v * 2.0) * tanY;
            const double dz = -1.0;
            const double sWall = 2.5;
            const double sFloor = dy < -1e-6 ? -1.0 / dy : 1e9;
            const bool isFloor = sFloor > 0.0 && sFloor < sWall;
            const double s = isFloor ? sFloor : sWall;
            depthPixels[static_cast<size_t>(y) * kWidth + x] = static_cast<float>(0.1 / s);
            const size_t index = (static_cast<size_t>(y) * kWidth + x) * 4;
            float r = 0.85f;
            float g = 0.25f;
            float b = 0.06f;
            if (isFloor) {
               const double px = dx * s;
               const double pz = dz * s;
               const bool checker = (static_cast<int>(std::floor(px * 1.5))
                  + static_cast<int>(std::floor(pz * 1.5))) & 1;
               r = checker ? 0.10f : 0.07f;
               g = checker ? 0.18f : 0.13f;
               b = checker ? 0.48f : 0.40f;
            }
            colourBase[index + 0] = colourPixels[index + 0] = static_cast<unsigned char>(std::lround(r * 255.0f));
            colourBase[index + 1] = colourPixels[index + 1] = static_cast<unsigned char>(std::lround(g * 255.0f));
            colourBase[index + 2] = colourPixels[index + 2] = static_cast<unsigned char>(std::lround(b * 255.0f));
            colourBase[index + 3] = colourPixels[index + 3] = 255;
         }
      }

      D3D11_TEXTURE2D_DESC colourDesc{};
      colourDesc.Width = kWidth;
      colourDesc.Height = kHeight;
      colourDesc.MipLevels = 1;
      colourDesc.ArraySize = 1;
      colourDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
      colourDesc.SampleDesc.Count = 1;
      colourDesc.Usage = D3D11_USAGE_DEFAULT;
      colourDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
      D3D11_SUBRESOURCE_DATA colourData{};
      colourData.pSysMem = colourPixels.data();
      colourData.SysMemPitch = kWidth * 4;
      ComPtr<ID3D11Texture2D> colour;
      ComPtr<ID3D11ShaderResourceView> colourView;
      require(SUCCEEDED(device->CreateTexture2D(&colourDesc, &colourData, colour.GetAddressOf()))
         && SUCCEEDED(device->CreateShaderResourceView(colour.Get(), nullptr, colourView.GetAddressOf())),
         "colour texture creation failed");

      D3D11_TEXTURE2D_DESC depthDesc = colourDesc;
      depthDesc.Format = DXGI_FORMAT_R32_FLOAT;
      D3D11_SUBRESOURCE_DATA depthData{};
      depthData.pSysMem = depthPixels.data();
      depthData.SysMemPitch = kWidth * sizeof(float);
      ComPtr<ID3D11Texture2D> depth;
      ComPtr<ID3D11ShaderResourceView> depthView;
      require(SUCCEEDED(device->CreateTexture2D(&depthDesc, &depthData, depth.GetAddressOf()))
         && SUCCEEDED(device->CreateShaderResourceView(depth.Get(), nullptr, depthView.GetAddressOf())),
         "depth texture creation failed");

      renderer.set_camera(worldToView, projectionX, projectionY, 0.1f, fovRadians,
         static_cast<float>(aspect), true);

      const D3D11_TEXTURE2D_DESC stagingDesc = [&]() {
         D3D11_TEXTURE2D_DESC desc = colourDesc;
         desc.Usage = D3D11_USAGE_STAGING;
         desc.BindFlags = 0;
         desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
         return desc;
      }();
      ComPtr<ID3D11Texture2D> staging;
      require(SUCCEEDED(device->CreateTexture2D(&stagingDesc, nullptr, staging.GetAddressOf())),
         "staging texture creation failed");

      for (int frame = 0; frame < 2; ++frame) {
         require(renderer.resample_scene_depth(colourView.Get(), depthView.Get(), kWidth, kHeight,
            nullptr) != nullptr, "resample_scene_depth failed");
         require(renderer.prepare_under_ui_motion(static_cast<std::uint64_t>(frame + 1), true),
            "prepare_under_ui_motion failed");
         const bool ran = renderer.run_under_ui_raytracing(colour.Get(),
            static_cast<std::uint64_t>(frame + 1));
         if (frame == 0) require(ran, "run_under_ui_raytracing returned false");
         if (!ran) break;
      }

      context->CopyResource(staging.Get(), colour.Get());
      D3D11_MAPPED_SUBRESOURCE mapped{};
      require(SUCCEEDED(context->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &mapped)),
         "staging map failed");
      int changed = 0;
      double baseRed = 0.0;
      double outRed = 0.0;
      size_t floorCount = 0;
      for (UINT y = 0; y < kHeight; ++y) {
         const unsigned char *row = static_cast<const unsigned char *>(mapped.pData)
            + static_cast<size_t>(y) * mapped.RowPitch;
         for (UINT x = 0; x < kWidth; ++x) {
            const size_t i = (static_cast<size_t>(y) * kWidth + x) * 4;
            const unsigned char *pixel = row + static_cast<size_t>(x) * 4;
            const int dr = std::abs(static_cast<int>(pixel[0]) - colourBase[i]);
            const int dg = std::abs(static_cast<int>(pixel[1]) - colourBase[i + 1]);
            const int db = std::abs(static_cast<int>(pixel[2]) - colourBase[i + 2]);
            if (dr + dg + db > 6) ++changed;
            if (colourBase[i + 2] > colourBase[i] + 60) {
               baseRed += colourBase[i];
               outRed += pixel[0];
               ++floorCount;
            }
         }
      }
      context->Unmap(staging.Get(), 0);
      std::printf("info underui RT changed=%d floorRedBase=%.2f floorRedOut=%.2f\n",
         changed, baseRed / static_cast<double>(floorCount > 0 ? floorCount : 1),
         outRed / static_cast<double>(floorCount > 0 ? floorCount : 1));
      require(changed > 2000, "under-UI ray tracing changed too few pixels");
      require(floorCount > 0 && outRed / static_cast<double>(floorCount)
         > baseRed / static_cast<double>(floorCount) + 1.0,
         "under-UI ray tracing did not reflect the wall onto the floor");

      renderer.set_camera(nullptr, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, false);
      DestroyWindow(window);
      std::printf("under-UI hardware ray tracing control passed\n");
      return 0;
   } catch (const std::exception &failure) {
      std::fprintf(stderr, "under-UI hardware ray tracing control failed: %s\n", failure.what());
      return 1;
   }
}
