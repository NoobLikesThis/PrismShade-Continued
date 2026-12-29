#include "../overlay/MSWeatherSystem.h"

#include <d3d11.h>
#include <wrl/client.h>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <vector>

using Microsoft::WRL::ComPtr;
using namespace prismshade::windows;

int main()
{
   ComPtr<ID3D11Device> device;
   ComPtr<ID3D11DeviceContext> context;
   D3D_FEATURE_LEVEL level{};
   const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_0};
   HRESULT hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0,
      levels, 1, D3D11_SDK_VERSION, device.GetAddressOf(), &level, context.GetAddressOf());
   if (FAILED(hr)) {
      hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0,
         levels, 1, D3D11_SDK_VERSION, device.GetAddressOf(), &level, context.GetAddressOf());
   }
   if (FAILED(hr) || !device || !context) {
      std::fprintf(stderr, "FAIL: D3D11CreateDevice failed (0x%08lx)\n", static_cast<unsigned long>(hr));
      return 1;
   }

   WeatherSystem weather;
   constexpr UINT kW = 1920;
   constexpr UINT kH = 1080;

   // Dark night scene with warm orange streetlamp tint on ground
   std::vector<uint8_t> initCol(kW * kH * 4u);
   for (UINT y = 0; y < kH; ++y) {
      for (UINT x = 0; x < kW; ++x) {
         const size_t idx = (y * kW + x) * 4u;
         initCol[idx + 0] = 36;
         initCol[idx + 1] = 24;
         initCol[idx + 2] = 14;
         initCol[idx + 3] = 255;
      }
   }
   D3D11_TEXTURE2D_DESC cDesc{};
   cDesc.Width = kW;
   cDesc.Height = kH;
   cDesc.MipLevels = 1;
   cDesc.ArraySize = 1;
   cDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
   cDesc.SampleDesc.Count = 1;
   cDesc.Usage = D3D11_USAGE_DEFAULT;
   cDesc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
   D3D11_SUBRESOURCE_DATA cData{initCol.data(), kW * 4u, 0};
   ComPtr<ID3D11Texture2D> colourTex;
   if (FAILED(device->CreateTexture2D(&cDesc, &cData, colourTex.GetAddressOf()))) {
      std::fprintf(stderr, "FAIL: colour texture creation failed\n");
      return 1;
   }

   std::vector<float> initDepth(kW * kH, 0.0f);
   for (UINT y = kH / 2; y < kH; ++y) {
      const float t = static_cast<float>(y - kH / 2) / static_cast<float>(kH / 2);
      const float d = 0.002f + t * 0.045f;
      for (UINT x = 0; x < kW; ++x) {
         initDepth[y * kW + x] = d;
      }
   }
   D3D11_TEXTURE2D_DESC dDesc{};
   dDesc.Width = kW;
   dDesc.Height = kH;
   dDesc.MipLevels = 1;
   dDesc.ArraySize = 1;
   dDesc.Format = DXGI_FORMAT_R32_FLOAT;
   dDesc.SampleDesc.Count = 1;
   dDesc.Usage = D3D11_USAGE_DEFAULT;
   dDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
   D3D11_SUBRESOURCE_DATA dData{initDepth.data(), kW * sizeof(float), 0};
   ComPtr<ID3D11Texture2D> depthTex;
   if (FAILED(device->CreateTexture2D(&dDesc, &dData, depthTex.GetAddressOf()))) {
      std::fprintf(stderr, "FAIL: depth texture creation failed\n");
      return 1;
   }

   WeatherCameraState cam{};
   cam.right[0] = 1.0f;
   cam.up[1] = 1.0f;
   cam.back[2] = 1.0f;
   cam.position[1] = 5.0f;
   cam.projX = 1.0f;
   cam.projY = static_cast<float>(kW) / static_cast<float>(kH);
   cam.nearPlane = 0.1f;
   cam.valid = true;

   // Worst-case Blizzard + 2000 studs + GoldenSunset skybox (matching user's live config!)
   OverlayWeatherSettings cfg{};
   cfg.enabled = 1;
   cfg.weather_preset = static_cast<uint32_t>(OverlayWeatherPreset::Blizzard);
   cfg.skybox_mode = static_cast<uint32_t>(OverlaySkyboxMode::OvercastWinter);
   cfg.intensity = 0.96f;
   cfg.wind = 0.85f;
   cfg.particle_size = 0.72f;
   cfg.surface_effect = 0.90f;
   cfg.fog_density = 0.45f;
   cfg.sun_bloom = 0.82f;
   cfg.sun_elevation = 0.35f;
   cfg.sun_azimuth = 0.50f;
   cfg.sky_exposure = 1.00f;
   cfg.weather_distance = 2000.0f;
   weather.set_settings(cfg);

   const auto compileStart = std::chrono::steady_clock::now();
   // BUG-017: verify PS SRV slots are preserved across apply_pre_fx.
   ComPtr<ID3D11ShaderResourceView> sentinelSrv;
   if (FAILED(device->CreateShaderResourceView(depthTex.Get(), nullptr, sentinelSrv.GetAddressOf()))) {
      std::fprintf(stderr, "FAIL: sentinel SRV creation failed\n");
      return 1;
   }
   ID3D11ShaderResourceView *bindSentinel = sentinelSrv.Get();
   context->PSSetShaderResources(0, 1, &bindSentinel);
   if (!weather.apply_pre_fx(device.Get(), context.Get(), colourTex.Get(), depthTex.Get(), cam, 1.5f, true)) {
      std::fprintf(stderr, "FAIL: apply_pre_fx returned false\n");
      return 1;
   }
   ComPtr<ID3D11ShaderResourceView> afterSrv;
   context->PSGetShaderResources(0, 1, afterSrv.GetAddressOf());
   if (afterSrv.Get() != sentinelSrv.Get()) {
      std::fprintf(stderr, "FAIL: BUG-017 apply_pre_fx clobbered PS SRV slot 0\n");
      return 1;
   }
   ID3D11ShaderResourceView *clearSrv = nullptr;
   context->PSSetShaderResources(0, 1, &clearSrv);
   afterSrv.Reset();
   sentinelSrv.Reset();
   const auto compileEnd = std::chrono::steady_clock::now();
   const double compileMs = std::chrono::duration<double, std::milli>(compileEnd - compileStart).count();

   if (!weather.apply_post_fx(device.Get(), context.Get(), colourTex.Get(), depthTex.Get(), cam, 1.5f, true)) {
      std::fprintf(stderr, "FAIL: apply_post_fx returned false\n");
      return 1;
   }

   // Benchmark 30 full 1920x1080 frames (pre + post) with GPU sync!
   ComPtr<ID3D11Query> eventQ;
   D3D11_QUERY_DESC qDesc{D3D11_QUERY_EVENT, 0};
   device->CreateQuery(&qDesc, eventQ.GetAddressOf());
   context->End(eventQ.Get());
   while (context->GetData(eventQ.Get(), nullptr, 0, 0) == S_FALSE) {}

   const auto benchStart = std::chrono::steady_clock::now();
   constexpr int kFrames = 30;
   for (int f = 0; f < kFrames; ++f) {
      weather.apply_pre_fx(device.Get(), context.Get(), colourTex.Get(), depthTex.Get(), cam, 1.5f + f * 0.016f, true);
      weather.apply_post_fx(device.Get(), context.Get(), colourTex.Get(), depthTex.Get(), cam, 1.5f + f * 0.016f, true);
   }
   context->End(eventQ.Get());
   while (context->GetData(eventQ.Get(), nullptr, 0, 0) == S_FALSE) {}
   const auto benchEnd = std::chrono::steady_clock::now();
   const double avgFrameMs = std::chrono::duration<double, std::milli>(benchEnd - benchStart).count() / kFrames;

   D3D11_TEXTURE2D_DESC sDesc = cDesc;
   sDesc.Usage = D3D11_USAGE_STAGING;
   sDesc.BindFlags = 0;
   sDesc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
   ComPtr<ID3D11Texture2D> staging;
   if (FAILED(device->CreateTexture2D(&sDesc, nullptr, staging.GetAddressOf()))) {
      std::fprintf(stderr, "FAIL: staging texture creation failed\n");
      return 1;
   }
   context->CopyResource(staging.Get(), colourTex.Get());
   D3D11_MAPPED_SUBRESOURCE mapped{};
   if (FAILED(context->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &mapped))) {
      std::fprintf(stderr, "FAIL: staging map failed\n");
      return 1;
   }
   const uint8_t *skyRow = static_cast<const uint8_t *>(mapped.pData) + (kH / 4) * mapped.RowPitch;
   const uint8_t sr = skyRow[(kW / 2) * 4 + 0];
   const uint8_t sg = skyRow[(kW / 2) * 4 + 1];
   const uint8_t sb = skyRow[(kW / 2) * 4 + 2];
   context->Unmap(staging.Get(), 0);

   if (sr <= 60 || sg <= 60 || sb <= 60) {
      std::fprintf(stderr, "FAIL: sky pixel stayed dark (%u,%u,%u)\n", sr, sg, sb);
      return 1;
   }
   // BUG-017: invalidate_external_views() must release cached RTV/SRV COM refs on colourTex/depthTex.
   weather.invalidate_external_views();
   colourTex.Get()->AddRef();
   const ULONG colRefs = colourTex.Get()->Release();
   depthTex.Get()->AddRef();
   const ULONG depRefs = depthTex.Get()->Release();
   if (colRefs != 1 || depRefs != 1) {
      std::fprintf(stderr, "FAIL: BUG-017 invalidate_external_views leaked COM refs (col=%lu dep=%lu)\n", colRefs, depRefs);
      return 1;
   }
   std::printf("PASS: WeatherSystem 1080p Blizzard@2000studs compile=%.1fms avg_pre+post=%.2fms/frame (sky RGB=%u,%u,%u)\n",
      compileMs, avgFrameMs, sr, sg, sb);
   return 0;
}
