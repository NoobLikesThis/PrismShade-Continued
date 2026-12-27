#include "MSWeatherSystem.h"
#include "MSWeatherDxbc.h"

#include <wincodec.h>
#include <algorithm>
#include <cmath>
#include <cstring>
#include <vector>

namespace prismshade::windows {

namespace {

constexpr float kPi = 3.14159265358979323846f;

struct alignas(16) WeatherCB {
   float camRight[4];     // xyz = right, w = projX
   float camUp[4];        // xyz = up,    w = projY
   float camBack[4];      // xyz = back,  w = nearPlane
   float camPos[4];       // xyz = world camPos, w = timeSeconds
   float sunDir[4];       // xyz = normalized sun dir, w = lightningFlash (0..1)
   float params0[4];      // x = preset, y = skyboxMode, z = intensity, w = wind
   float params1[4];      // x = particleSize, y = surfaceEffect, z = fogDensity, w = sunBloom
   float params2[4];      // x = skyExposure, y = hasCustomSkybox, z = hasDepth, w = cameraValid
   float params3[4];      // x = weatherDistance (75..2000 studs), yzw = reserved
   float resolution[4];   // x = width, y = height, z = 1/width, w = 1/height
};

float compute_lightning(float timeSeconds, uint32_t preset)
{
   if (preset != static_cast<uint32_t>(OverlayWeatherPreset::Thunderstorm)) return 0.0f;
   const float cycle = std::fmod(timeSeconds, 7.8f);
   if (cycle > 0.42f) return 0.0f;
   const float pulse1 = std::exp(-std::pow((cycle - 0.08f) / 0.045f, 2.0f));
   const float pulse2 = 0.75f * std::exp(-std::pow((cycle - 0.24f) / 0.065f, 2.0f));
   return std::clamp(pulse1 + pulse2, 0.0f, 1.0f);
}

DXGI_FORMAT resolve_colour_view_format(DXGI_FORMAT fmt)
{
   switch (fmt) {
   case DXGI_FORMAT_B8G8R8A8_TYPELESS: return DXGI_FORMAT_B8G8R8A8_UNORM;
   case DXGI_FORMAT_R8G8B8A8_TYPELESS: return DXGI_FORMAT_R8G8B8A8_UNORM;
   case DXGI_FORMAT_R10G10B10A2_TYPELESS: return DXGI_FORMAT_R10G10B10A2_UNORM;
   case DXGI_FORMAT_R16G16B16A16_TYPELESS: return DXGI_FORMAT_R16G16B16A16_FLOAT;
   default: return fmt;
   }
}

DXGI_FORMAT resolve_depth_srv_format(DXGI_FORMAT fmt)
{
   switch (fmt) {
   case DXGI_FORMAT_R32_TYPELESS:
   case DXGI_FORMAT_D32_FLOAT:
   case DXGI_FORMAT_R32_FLOAT:
      return DXGI_FORMAT_R32_FLOAT;
   case DXGI_FORMAT_R24G8_TYPELESS:
   case DXGI_FORMAT_D24_UNORM_S8_UINT:
   case DXGI_FORMAT_R24_UNORM_X8_TYPELESS:
      return DXGI_FORMAT_R24_UNORM_X8_TYPELESS;
   case DXGI_FORMAT_R32G8X24_TYPELESS:
   case DXGI_FORMAT_D32_FLOAT_S8X24_UINT:
   case DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS:
      return DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS;
   case DXGI_FORMAT_R16_TYPELESS:
   case DXGI_FORMAT_D16_UNORM:
      return DXGI_FORMAT_R16_UNORM;
   default:
      return fmt;
   }
}

// Saves and restores every D3D11 state slot touched by WeatherSystem once per stage
// (so Post-FX quad + 3D particles share a single state save/restore!).
struct D3D11WeatherStateGuard {
   ID3D11DeviceContext *ctx = nullptr;
   bool saveVsCb = false;
   Microsoft::WRL::ComPtr<ID3D11RenderTargetView> prevRtv;
   Microsoft::WRL::ComPtr<ID3D11DepthStencilView> prevDsv;
   D3D11_VIEWPORT prevVp{};
   UINT vpCount = 1;
   Microsoft::WRL::ComPtr<ID3D11RasterizerState> prevRs;
   Microsoft::WRL::ComPtr<ID3D11DepthStencilState> prevDs;
   UINT prevStencilRef = 0;
   Microsoft::WRL::ComPtr<ID3D11BlendState> prevBs;
   float prevBlendFactor[4]{};
   UINT prevSampleMask = 0xFFFFFFFFu;
   Microsoft::WRL::ComPtr<ID3D11InputLayout> prevLayout;
   D3D11_PRIMITIVE_TOPOLOGY prevTopo = D3D11_PRIMITIVE_TOPOLOGY_UNDEFINED;
   Microsoft::WRL::ComPtr<ID3D11VertexShader> prevVs;
   Microsoft::WRL::ComPtr<ID3D11PixelShader> prevPs;
   Microsoft::WRL::ComPtr<ID3D11GeometryShader> prevGs;
   Microsoft::WRL::ComPtr<ID3D11HullShader> prevHs;
   Microsoft::WRL::ComPtr<ID3D11DomainShader> prevDomainShader;
   Microsoft::WRL::ComPtr<ID3D11Buffer> prevVsCb;
   Microsoft::WRL::ComPtr<ID3D11Buffer> prevPsCb;
   Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> prevSrvs[3];
   Microsoft::WRL::ComPtr<ID3D11SamplerState> prevSamplers[3];

   D3D11WeatherStateGuard(ID3D11DeviceContext *context, bool includeVsCb)
      : ctx(context), saveVsCb(includeVsCb)
   {
      ctx->OMGetRenderTargets(1, prevRtv.GetAddressOf(), prevDsv.GetAddressOf());
      ctx->RSGetViewports(&vpCount, &prevVp);
      ctx->RSGetState(prevRs.GetAddressOf());
      ctx->OMGetDepthStencilState(prevDs.GetAddressOf(), &prevStencilRef);
      ctx->OMGetBlendState(prevBs.GetAddressOf(), prevBlendFactor, &prevSampleMask);
      ctx->IAGetInputLayout(prevLayout.GetAddressOf());
      ctx->IAGetPrimitiveTopology(&prevTopo);
      ctx->VSGetShader(prevVs.GetAddressOf(), nullptr, nullptr);
      ctx->PSGetShader(prevPs.GetAddressOf(), nullptr, nullptr);
      ctx->GSGetShader(prevGs.GetAddressOf(), nullptr, nullptr);
      ctx->HSGetShader(prevHs.GetAddressOf(), nullptr, nullptr);
      ctx->DSGetShader(prevDomainShader.GetAddressOf(), nullptr, nullptr);
      if (saveVsCb) ctx->VSGetConstantBuffers(0, 1, prevVsCb.GetAddressOf());
      ctx->PSGetConstantBuffers(0, 1, prevPsCb.GetAddressOf());
      ID3D11ShaderResourceView *srvPtrs[3]{};
      ctx->PSGetShaderResources(0, 3, srvPtrs);
      for (int i = 0; i < 3; ++i) prevSrvs[i].Attach(srvPtrs[i]);
      ID3D11SamplerState *sampPtrs[3]{};
      ctx->PSGetSamplers(0, 3, sampPtrs);
      for (int i = 0; i < 3; ++i) prevSamplers[i].Attach(sampPtrs[i]);
   }

   ~D3D11WeatherStateGuard()
   {
      // Unbind SRVs before restoring RTV to avoid D3D11 read/write hazard warnings.
      ID3D11ShaderResourceView *nullSrvs[3] = {nullptr, nullptr, nullptr};
      ctx->PSSetShaderResources(0, 3, nullSrvs);
      ID3D11RenderTargetView *rtvPtr = prevRtv.Get();
      ctx->OMSetRenderTargets(1, &rtvPtr, prevDsv.Get());
      ID3D11ShaderResourceView *restoreSrvs[3] = {prevSrvs[0].Get(), prevSrvs[1].Get(), prevSrvs[2].Get()};
      ctx->PSSetShaderResources(0, 3, restoreSrvs);
      ID3D11SamplerState *restoreSamplers[3] = {prevSamplers[0].Get(), prevSamplers[1].Get(), prevSamplers[2].Get()};
      ctx->PSSetSamplers(0, 3, restoreSamplers);
      if (saveVsCb) {
         ID3D11Buffer *restoreVsCb = prevVsCb.Get();
         ctx->VSSetConstantBuffers(0, 1, &restoreVsCb);
      }
      ID3D11Buffer *restorePsCb = prevPsCb.Get();
      ctx->PSSetConstantBuffers(0, 1, &restorePsCb);
      ctx->VSSetShader(prevVs.Get(), nullptr, 0);
      ctx->PSSetShader(prevPs.Get(), nullptr, 0);
      ctx->GSSetShader(prevGs.Get(), nullptr, 0);
      ctx->HSSetShader(prevHs.Get(), nullptr, 0);
      ctx->DSSetShader(prevDomainShader.Get(), nullptr, 0);
      ctx->IASetInputLayout(prevLayout.Get());
      if (prevTopo != D3D11_PRIMITIVE_TOPOLOGY_UNDEFINED) ctx->IASetPrimitiveTopology(prevTopo);
      ctx->RSSetState(prevRs.Get());
      ctx->OMSetDepthStencilState(prevDs.Get(), prevStencilRef);
      ctx->OMSetBlendState(prevBs.Get(), prevBlendFactor, prevSampleMask);
      if (vpCount > 0) ctx->RSSetViewports(1, &prevVp);
   }
};

} // namespace

bool WeatherSystem::initialize(ID3D11Device *device)
{
   if (device == nullptr) return false;
   if (initialized_) return true;
   return ensure_shaders(device);
}

void WeatherSystem::invalidate_external_views()
{
   cachedColourTex_ = nullptr;
   cachedColourWidth_ = 0;
   cachedColourHeight_ = 0;
   cachedColourFmt_ = DXGI_FORMAT_UNKNOWN;
   cachedColourRtv_.Reset();
   cachedDepthTex_ = nullptr;
   cachedDepthWidth_ = 0;
   cachedDepthHeight_ = 0;
   cachedDepthSrv_.Reset();
}

void WeatherSystem::reset()
{
   quadVS_.Reset();
   prePS_.Reset();
   postPS_.Reset();
   particleVS_.Reset();
   particlePS_.Reset();
   constantBuffer_.Reset();
   linearWrapSampler_.Reset();
   linearClampSampler_.Reset();
   pointClampSampler_.Reset();
   rasterizer_.Reset();
   depthOff_.Reset();
   blendOpaque_.Reset();
   blendAlpha_.Reset();
   scratchColour_.Reset();
   scratchSrv_.Reset();
   scratchWidth_ = 0;
   scratchHeight_ = 0;
   scratchFormat_ = DXGI_FORMAT_UNKNOWN;
   invalidate_external_views();
   customSkyboxTex_.Reset();
   customSkyboxSrv_.Reset();
   loadedSkyboxPath_.clear();
   customSkyboxReady_ = false;
   initialized_ = false;
   shaderFailed_ = false;
}

void WeatherSystem::set_settings(const OverlayWeatherSettings &settings)
{
   const bool switchedToCustom =
      settings.skybox_mode == static_cast<uint32_t>(OverlaySkyboxMode::CustomImage)
      && settings_.skybox_mode != static_cast<uint32_t>(OverlaySkyboxMode::CustomImage);
   if (switchedToCustom && !customSkyboxReady_) {
      loadedSkyboxPath_.clear();
   }
   settings_ = settings;
}

bool WeatherSystem::active() const
{
   if (settings_.enabled == 0u) return false;
   return wants_pre_fx() || wants_post_fx();
}

bool WeatherSystem::wants_pre_fx() const
{
   if (settings_.enabled == 0u) return false;
   if (settings_.skybox_mode != static_cast<uint32_t>(OverlaySkyboxMode::GameDefault)) return true;
   if (settings_.fog_density > 0.01f) return true;
   if (settings_.surface_effect > 0.01f && (settings_.weather_preset == 3u || settings_.weather_preset == 4u
       || settings_.weather_preset == 5u || settings_.weather_preset == 6u)) {
      return true;
   }
   if (settings_.weather_preset == static_cast<uint32_t>(OverlayWeatherPreset::Thunderstorm)) return true;
   return false;
}

bool WeatherSystem::wants_post_fx() const
{
   if (settings_.enabled == 0u) return false;
   if (settings_.sun_bloom > 0.01f) return true;
   if (settings_.intensity > 0.01f && settings_.weather_preset != static_cast<uint32_t>(OverlayWeatherPreset::Off)) {
      return true;
   }
   if (settings_.surface_effect > 0.01f
       && (settings_.weather_preset == 3u || settings_.weather_preset == 4u)) {
      return true;
   }
   return false;
}

bool WeatherSystem::ensure_shaders(ID3D11Device *device)
{
   if (quadVS_ && prePS_ && postPS_ && particleVS_ && particlePS_ && constantBuffer_) return true;
   if (shaderFailed_ || device == nullptr) return false;

   if (FAILED(device->CreateVertexShader(weather_dxbc::kWeatherQuadVsDxbc,
          sizeof(weather_dxbc::kWeatherQuadVsDxbc), nullptr, quadVS_.ReleaseAndGetAddressOf()))
       || FAILED(device->CreatePixelShader(weather_dxbc::kWeatherPrePsDxbc,
          sizeof(weather_dxbc::kWeatherPrePsDxbc), nullptr, prePS_.ReleaseAndGetAddressOf()))
       || FAILED(device->CreatePixelShader(weather_dxbc::kWeatherPostPsDxbc,
          sizeof(weather_dxbc::kWeatherPostPsDxbc), nullptr, postPS_.ReleaseAndGetAddressOf()))
       || FAILED(device->CreateVertexShader(weather_dxbc::kWeatherParticleVsDxbc,
          sizeof(weather_dxbc::kWeatherParticleVsDxbc), nullptr, particleVS_.ReleaseAndGetAddressOf()))
       || FAILED(device->CreatePixelShader(weather_dxbc::kWeatherParticlePsDxbc,
          sizeof(weather_dxbc::kWeatherParticlePsDxbc), nullptr, particlePS_.ReleaseAndGetAddressOf()))) {
      shaderFailed_ = true;
      return false;
   }

   D3D11_BUFFER_DESC cbDesc{};
   cbDesc.ByteWidth = sizeof(WeatherCB);
   cbDesc.Usage = D3D11_USAGE_DYNAMIC;
   cbDesc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
   cbDesc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
   if (FAILED(device->CreateBuffer(&cbDesc, nullptr, constantBuffer_.ReleaseAndGetAddressOf()))) {
      shaderFailed_ = true;
      return false;
   }

   D3D11_SAMPLER_DESC samp{};
   samp.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
   samp.AddressU = D3D11_TEXTURE_ADDRESS_WRAP;
   samp.AddressV = D3D11_TEXTURE_ADDRESS_CLAMP;
   samp.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
   samp.MaxLOD = D3D11_FLOAT32_MAX;
   device->CreateSamplerState(&samp, linearWrapSampler_.ReleaseAndGetAddressOf());

   samp.AddressU = D3D11_TEXTURE_ADDRESS_CLAMP;
   device->CreateSamplerState(&samp, linearClampSampler_.ReleaseAndGetAddressOf());

   samp.Filter = D3D11_FILTER_MIN_MAG_MIP_POINT;
   device->CreateSamplerState(&samp, pointClampSampler_.ReleaseAndGetAddressOf());

   D3D11_RASTERIZER_DESC rs{};
   rs.FillMode = D3D11_FILL_SOLID;
   rs.CullMode = D3D11_CULL_NONE;
   rs.DepthClipEnable = FALSE;
   device->CreateRasterizerState(&rs, rasterizer_.ReleaseAndGetAddressOf());

   D3D11_DEPTH_STENCIL_DESC ds{};
   ds.DepthEnable = FALSE;
   ds.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ZERO;
   device->CreateDepthStencilState(&ds, depthOff_.ReleaseAndGetAddressOf());

   D3D11_BLEND_DESC bs{};
   bs.RenderTarget[0].BlendEnable = FALSE;
   bs.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
   device->CreateBlendState(&bs, blendOpaque_.ReleaseAndGetAddressOf());

   D3D11_BLEND_DESC abs{};
   abs.RenderTarget[0].BlendEnable = TRUE;
   abs.RenderTarget[0].SrcBlend = D3D11_BLEND_SRC_ALPHA;
   abs.RenderTarget[0].DestBlend = D3D11_BLEND_INV_SRC_ALPHA;
   abs.RenderTarget[0].BlendOp = D3D11_BLEND_OP_ADD;
   abs.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ZERO;
   abs.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_ONE;
   abs.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
   abs.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
   device->CreateBlendState(&abs, blendAlpha_.ReleaseAndGetAddressOf());

   initialized_ = (quadVS_ && prePS_ && postPS_ && particleVS_ && particlePS_ && constantBuffer_ && blendAlpha_);
   return initialized_;
}

bool WeatherSystem::ensure_scratch(ID3D11Device *device, UINT width, UINT height, DXGI_FORMAT format)
{
   if (scratchColour_ && scratchSrv_ && scratchWidth_ == width && scratchHeight_ == height
       && scratchFormat_ == format) {
      return true;
   }
   scratchColour_.Reset();
   scratchSrv_.Reset();
   scratchWidth_ = 0;
   scratchHeight_ = 0;
   scratchFormat_ = DXGI_FORMAT_UNKNOWN;

   D3D11_TEXTURE2D_DESC desc{};
   desc.Width = width;
   desc.Height = height;
   desc.MipLevels = 1;
   desc.ArraySize = 1;
   desc.Format = format;
   desc.SampleDesc.Count = 1;
   desc.Usage = D3D11_USAGE_DEFAULT;
   desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;

   if (FAILED(device->CreateTexture2D(&desc, nullptr, scratchColour_.ReleaseAndGetAddressOf()))) {
      return false;
   }
   if (FAILED(device->CreateShaderResourceView(scratchColour_.Get(), nullptr, scratchSrv_.ReleaseAndGetAddressOf()))) {
      scratchColour_.Reset();
      return false;
   }
   scratchWidth_ = width;
   scratchHeight_ = height;
   scratchFormat_ = format;
   return true;
}

void WeatherSystem::ensure_custom_skybox(ID3D11Device *device)
{
   if (settings_.skybox_mode != static_cast<uint32_t>(OverlaySkyboxMode::CustomImage)) return;
   const std::size_t len = strnlen(settings_.custom_skybox_path, sizeof(settings_.custom_skybox_path));
   const std::string wanted(settings_.custom_skybox_path, len);
   if (wanted == loadedSkyboxPath_) return;
   loadedSkyboxPath_ = wanted;
   customSkyboxTex_.Reset();
   customSkyboxSrv_.Reset();
   customSkyboxReady_ = false;
   if (!wanted.empty()) {
      customSkyboxReady_ = load_skybox_image(device, wanted);
   }
}

bool WeatherSystem::load_skybox_image(ID3D11Device *device, const std::string &path)
{
   if (device == nullptr || path.empty()) return false;
   const int wideLen = MultiByteToWideChar(CP_UTF8, 0, path.c_str(), -1, nullptr, 0);
   if (wideLen <= 1) return false;
   std::wstring widePath(static_cast<size_t>(wideLen - 1), L'\0');
   MultiByteToWideChar(CP_UTF8, 0, path.c_str(), -1, widePath.data(), wideLen);

   const HRESULT comHr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
   const bool needUninit = SUCCEEDED(comHr);

   bool ok = false;
   do {
      Microsoft::WRL::ComPtr<IWICImagingFactory> factory;
      if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
             IID_PPV_ARGS(factory.GetAddressOf())))) {
         break;
      }
      Microsoft::WRL::ComPtr<IWICBitmapDecoder> decoder;
      if (FAILED(factory->CreateDecoderFromFilename(widePath.c_str(), nullptr, GENERIC_READ,
             WICDecodeMetadataCacheOnLoad, decoder.GetAddressOf()))) {
         break;
      }
      Microsoft::WRL::ComPtr<IWICBitmapFrameDecode> frame;
      if (FAILED(decoder->GetFrame(0, frame.GetAddressOf()))) break;

      Microsoft::WRL::ComPtr<IWICFormatConverter> converter;
      if (FAILED(factory->CreateFormatConverter(converter.GetAddressOf()))) break;
      if (FAILED(converter->Initialize(frame.Get(), GUID_WICPixelFormat32bppRGBA,
             WICBitmapDitherTypeNone, nullptr, 0.0, WICBitmapPaletteTypeCustom))) {
         break;
      }

      UINT w = 0, h = 0;
      if (FAILED(converter->GetSize(&w, &h)) || w == 0 || h == 0 || w > 8192 || h > 8192) break;

      std::vector<uint8_t> pixels(static_cast<size_t>(w) * static_cast<size_t>(h) * 4u);
      if (FAILED(converter->CopyPixels(nullptr, w * 4u, static_cast<UINT>(pixels.size()), pixels.data()))) {
         break;
      }

      D3D11_TEXTURE2D_DESC desc{};
      desc.Width = w;
      desc.Height = h;
      desc.MipLevels = 1;
      desc.ArraySize = 1;
      desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
      desc.SampleDesc.Count = 1;
      desc.Usage = D3D11_USAGE_IMMUTABLE;
      desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;

      D3D11_SUBRESOURCE_DATA init{};
      init.pSysMem = pixels.data();
      init.SysMemPitch = w * 4u;

      if (FAILED(device->CreateTexture2D(&desc, &init, customSkyboxTex_.ReleaseAndGetAddressOf()))) break;
      if (FAILED(device->CreateShaderResourceView(customSkyboxTex_.Get(), nullptr,
             customSkyboxSrv_.ReleaseAndGetAddressOf()))) {
         customSkyboxTex_.Reset();
         break;
      }
      ok = true;
   } while (false);

   if (needUninit) CoUninitialize();
   return ok;
}

bool WeatherSystem::prepare_targets_and_cb(ID3D11Device *device, ID3D11DeviceContext *context,
   ID3D11Texture2D *colourTexture, ID3D11Texture2D *depthTexture,
   const WeatherCameraState &camera, float timeSeconds,
   bool needScratch, bool needCustomSky, UINT &outWidth, UINT &outHeight)
{
   if (device == nullptr || context == nullptr || colourTexture == nullptr || !constantBuffer_) return false;

   D3D11_TEXTURE2D_DESC cDesc{};
   colourTexture->GetDesc(&cDesc);
   if (cDesc.Width == 0 || cDesc.Height == 0) return false;
   if ((cDesc.BindFlags & D3D11_BIND_RENDER_TARGET) == 0) return false;

   const DXGI_FORMAT srvFormat = resolve_colour_view_format(cDesc.Format);
   if (needScratch && !ensure_scratch(device, cDesc.Width, cDesc.Height, srvFormat)) return false;
   if (needCustomSky) ensure_custom_skybox(device);

   // Cache RTV for colourTexture -> 0 per-frame COM allocations.
   if (cachedColourTex_ != colourTexture || cachedColourWidth_ != cDesc.Width
       || cachedColourHeight_ != cDesc.Height || cachedColourFmt_ != srvFormat || !cachedColourRtv_) {
      cachedColourRtv_.Reset();
      cachedColourTex_ = colourTexture;
      cachedColourWidth_ = cDesc.Width;
      cachedColourHeight_ = cDesc.Height;
      cachedColourFmt_ = srvFormat;
      D3D11_RENDER_TARGET_VIEW_DESC rtvDesc{};
      rtvDesc.Format = srvFormat;
      rtvDesc.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
      if (FAILED(device->CreateRenderTargetView(colourTexture, &rtvDesc, cachedColourRtv_.GetAddressOf()))) {
         cachedColourTex_ = nullptr;
         return false;
      }
   }

   // Cache SRV for depthTexture -> 0 per-frame COM allocations.
   D3D11_TEXTURE2D_DESC dDesc{};
   if (depthTexture != nullptr) depthTexture->GetDesc(&dDesc);
   if (cachedDepthTex_ != depthTexture || cachedDepthWidth_ != dDesc.Width || cachedDepthHeight_ != dDesc.Height) {
      cachedDepthSrv_.Reset();
      cachedDepthTex_ = depthTexture;
      cachedDepthWidth_ = dDesc.Width;
      cachedDepthHeight_ = dDesc.Height;
      if (depthTexture != nullptr) {
         D3D11_SHADER_RESOURCE_VIEW_DESC dSrvDesc{};
         dSrvDesc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
         dSrvDesc.Texture2D.MipLevels = 1;
         dSrvDesc.Format = resolve_depth_srv_format(dDesc.Format);
         (void)device->CreateShaderResourceView(depthTexture, &dSrvDesc, cachedDepthSrv_.GetAddressOf());
      }
   }

   D3D11_MAPPED_SUBRESOURCE mapped{};
   if (FAILED(context->Map(constantBuffer_.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) {
      return false;
   }
   auto *cb = static_cast<WeatherCB *>(mapped.pData);
   std::memset(cb, 0, sizeof(WeatherCB));

   if (camera.valid) {
      cb->camRight[0] = camera.right[0]; cb->camRight[1] = camera.right[1]; cb->camRight[2] = camera.right[2];
      cb->camRight[3] = camera.projX;
      cb->camUp[0] = camera.up[0];       cb->camUp[1] = camera.up[1];       cb->camUp[2] = camera.up[2];
      cb->camUp[3] = camera.projY;
      cb->camBack[0] = camera.back[0];   cb->camBack[1] = camera.back[1];   cb->camBack[2] = camera.back[2];
      cb->camBack[3] = camera.nearPlane > 1e-4f ? camera.nearPlane : 0.1f;
      cb->camPos[0] = camera.position[0]; cb->camPos[1] = camera.position[1]; cb->camPos[2] = camera.position[2];
   } else {
      const float aspect = static_cast<float>(cDesc.Width) / std::max(static_cast<float>(cDesc.Height), 1.0f);
      const float fallbackProjY = 1.4281f; // Roblox default 70-degree vertical FOV
      cb->camRight[0] = 1.0f; cb->camRight[3] = fallbackProjY / std::max(aspect, 0.25f);
      cb->camUp[1] = 1.0f;    cb->camUp[3] = fallbackProjY;
      cb->camBack[2] = 1.0f;  cb->camBack[3] = 0.1f;
   }
   cb->camPos[3] = timeSeconds;

   const float elev = std::clamp(settings_.sun_elevation, 0.02f, 0.96f) * (kPi * 0.48f);
   const float azim = settings_.sun_azimuth * (2.0f * kPi);
   const float cosElev = std::cos(elev);
   cb->sunDir[0] = cosElev * std::sin(azim);
   cb->sunDir[1] = std::sin(elev);
   cb->sunDir[2] = cosElev * std::cos(azim);
   cb->sunDir[3] = compute_lightning(timeSeconds, settings_.weather_preset);

   cb->params0[0] = static_cast<float>(settings_.weather_preset);
   cb->params0[1] = static_cast<float>(settings_.skybox_mode);
   cb->params0[2] = std::clamp(settings_.intensity, 0.0f, 1.0f);
   cb->params0[3] = std::clamp(settings_.wind, 0.0f, 1.0f);

   cb->params1[0] = std::clamp(settings_.particle_size, 0.0f, 1.0f);
   cb->params1[1] = std::clamp(settings_.surface_effect, 0.0f, 1.0f);
   cb->params1[2] = std::clamp(settings_.fog_density, 0.0f, 1.0f);
   cb->params1[3] = std::clamp(settings_.sun_bloom, 0.0f, 1.0f);

   cb->params2[0] = std::clamp(settings_.sky_exposure, 0.25f, 2.5f);
   cb->params2[1] = customSkyboxReady_ ? 1.0f : 0.0f;
   cb->params2[2] = cachedDepthSrv_ != nullptr ? 1.0f : 0.0f;
   cb->params2[3] = camera.valid ? 1.0f : 0.0f;

   cb->params3[0] = std::clamp(settings_.weather_distance, 75.0f, 2000.0f);

   cb->resolution[0] = static_cast<float>(cDesc.Width);
   cb->resolution[1] = static_cast<float>(cDesc.Height);
   cb->resolution[2] = 1.0f / static_cast<float>(cDesc.Width);
   cb->resolution[3] = 1.0f / static_cast<float>(cDesc.Height);
   context->Unmap(constantBuffer_.Get(), 0);

   outWidth = cDesc.Width;
   outHeight = cDesc.Height;
   return true;
}

bool WeatherSystem::apply_pre_fx(ID3D11Device *device, ID3D11DeviceContext *context,
   ID3D11Texture2D *colourTexture, ID3D11Texture2D *depthTexture,
   const WeatherCameraState &camera, float timeSeconds, bool /*syncCompile*/)
{
   if (!wants_pre_fx()) return false;
   if (!ensure_shaders(device)) return false;

   UINT width = 0, height = 0;
   if (!prepare_targets_and_cb(device, context, colourTexture, depthTexture, camera, timeSeconds,
          true, true, width, height)) {
      return false;
   }

   context->CopyResource(scratchColour_.Get(), colourTexture);

   D3D11WeatherStateGuard state(context, false);
   ID3D11RenderTargetView *rtvPtr = cachedColourRtv_.Get();
   context->OMSetRenderTargets(1, &rtvPtr, nullptr);
   D3D11_VIEWPORT vp{0.0f, 0.0f, static_cast<float>(width), static_cast<float>(height), 0.0f, 1.0f};
   context->RSSetViewports(1, &vp);
   context->RSSetState(rasterizer_.Get());
   context->OMSetDepthStencilState(depthOff_.Get(), 0);
   const float blendFactor[4] = {0, 0, 0, 0};
   context->OMSetBlendState(blendOpaque_.Get(), blendFactor, 0xFFFFFFFFu);

   context->IASetInputLayout(nullptr);
   context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
   context->GSSetShader(nullptr, nullptr, 0);
   context->HSSetShader(nullptr, nullptr, 0);
   context->DSSetShader(nullptr, nullptr, 0);
   context->VSSetShader(quadVS_.Get(), nullptr, 0);
   context->PSSetShader(prePS_.Get(), nullptr, 0);
   ID3D11Buffer *cbPtr = constantBuffer_.Get();
   context->PSSetConstantBuffers(0, 1, &cbPtr);

   ID3D11ShaderResourceView *srvs[3] = {
      scratchSrv_.Get(),
      cachedDepthSrv_.Get(),
      customSkyboxSrv_.Get(),
   };
   context->PSSetShaderResources(0, 3, srvs);

   ID3D11SamplerState *samplers[3] = {
      linearWrapSampler_.Get(),
      linearClampSampler_.Get(),
      pointClampSampler_.Get(),
   };
   context->PSSetSamplers(0, 3, samplers);

   context->Draw(3, 0);
   return true;
}

bool WeatherSystem::apply_post_fx(ID3D11Device *device, ID3D11DeviceContext *context,
   ID3D11Texture2D *colourTexture, ID3D11Texture2D *depthTexture,
   const WeatherCameraState &camera, float timeSeconds, bool /*syncCompile*/)
{
   if (!wants_post_fx()) return false;
   if (!ensure_shaders(device)) return false;

   const uint32_t preset = settings_.weather_preset;
   const bool needsQuadPost = (settings_.sun_bloom > 0.01f)
      || (settings_.surface_effect > 0.01f && (preset == 3u || preset == 4u));
   const bool hasParticles = (preset == 1u || preset == 3u || preset == 4u || preset == 5u || preset == 6u || preset == 8u)
      && (settings_.intensity > 0.01f);
   if (!needsQuadPost && !hasParticles) return false;

   UINT width = 0, height = 0;
   if (!prepare_targets_and_cb(device, context, colourTexture, depthTexture, camera, timeSeconds,
          needsQuadPost, false, width, height)) {
      return false;
   }

   if (needsQuadPost) {
      context->CopyResource(scratchColour_.Get(), colourTexture);
   }

   // Single fused D3D11 state save/restore + single WeatherCB upload for both Post-FX quad and 3D particles!
   D3D11WeatherStateGuard state(context, hasParticles);
   ID3D11RenderTargetView *rtvPtr = cachedColourRtv_.Get();
   context->OMSetRenderTargets(1, &rtvPtr, nullptr);
   D3D11_VIEWPORT vp{0.0f, 0.0f, static_cast<float>(width), static_cast<float>(height), 0.0f, 1.0f};
   context->RSSetViewports(1, &vp);
   context->RSSetState(rasterizer_.Get());
   context->OMSetDepthStencilState(depthOff_.Get(), 0);

   context->IASetInputLayout(nullptr);
   context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
   context->GSSetShader(nullptr, nullptr, 0);
   context->HSSetShader(nullptr, nullptr, 0);
   context->DSSetShader(nullptr, nullptr, 0);

   ID3D11Buffer *cbPtr = constantBuffer_.Get();
   context->PSSetConstantBuffers(0, 1, &cbPtr);

   ID3D11SamplerState *samplers[3] = {
      linearWrapSampler_.Get(),
      linearClampSampler_.Get(),
      pointClampSampler_.Get(),
   };
   context->PSSetSamplers(0, 3, samplers);

   const float blendFactor[4] = {0, 0, 0, 0};

   if (needsQuadPost) {
      context->OMSetBlendState(blendOpaque_.Get(), blendFactor, 0xFFFFFFFFu);
      context->VSSetShader(quadVS_.Get(), nullptr, 0);
      context->PSSetShader(postPS_.Get(), nullptr, 0);
      ID3D11ShaderResourceView *srvs[3] = {
         scratchSrv_.Get(),
         cachedDepthSrv_.Get(),
         customSkyboxSrv_.Get(),
      };
      context->PSSetShaderResources(0, 3, srvs);
      context->Draw(3, 0);
   }

   if (hasParticles) {
      const float intensity = std::clamp(settings_.intensity, 0.0f, 1.0f);
      const float maxCount = (preset == 4u || preset == 6u) ? 34000.0f
         : ((preset == 1u) ? 3500.0f : ((preset == 8u) ? 9000.0f : 26000.0f));
      const UINT particleCount = std::clamp(static_cast<UINT>(intensity * maxCount), 120u, 34000u);

      context->OMSetBlendState(blendAlpha_.Get(), blendFactor, 0xFFFFFFFFu);
      context->VSSetShader(particleVS_.Get(), nullptr, 0);
      context->PSSetShader(particlePS_.Get(), nullptr, 0);
      context->VSSetConstantBuffers(0, 1, &cbPtr);
      ID3D11ShaderResourceView *depthSrvPtr = cachedDepthSrv_.Get();
      context->PSSetShaderResources(1, 1, &depthSrvPtr);
      context->Draw(particleCount * 6u, 0u);
   }

   return true;
}

} // namespace prismshade::windows
