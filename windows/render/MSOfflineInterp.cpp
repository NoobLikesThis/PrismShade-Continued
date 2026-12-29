#include "MSOfflineInterp.h"

#include <d3dcompiler.h>

#include <algorithm>
#include <cstring>

#pragma comment(lib, "d3dcompiler.lib")

namespace prismshade::windows {

namespace {

struct InterpConstants {
   std::uint32_t width;
   std::uint32_t height;
   float param0;
   float param1;
};

constexpr const char *kInterpShaderSource = R"(
cbuffer Params : register(b0)
{
   uint gWidth;
   uint gHeight;
   float gParam0;
   float gParam1;
};

SamplerState gLinear : register(s0);

Texture2D<float4> gColor0 : register(t0);
Texture2D<float4> gColor1 : register(t1);
Texture2D<float> gLumaSrc : register(t0);
Texture2D<float> gLumaDst : register(t1);
Texture2D<float2> gFlowIn : register(t2);
Texture2D<float2> gFlow01 : register(t2);
Texture2D<float2> gFlow10 : register(t3);

RWTexture2D<float> gLumaOut : register(u0);
RWTexture2D<float2> gFlowOut : register(u0);
RWTexture2D<unorm float4> gColorOut : register(u0);

[numthreads(8, 8, 1)]
void CS_Luma(uint3 tid : SV_DispatchThreadID)
{
   if (tid.x >= gWidth || tid.y >= gHeight) return;
   float3 c = gColor0.Load(int3(tid.xy, 0)).rgb;
   gLumaOut[tid.xy] = dot(c, float3(0.299, 0.587, 0.114));
}

[numthreads(8, 8, 1)]
void CS_Downsample(uint3 tid : SV_DispatchThreadID)
{
   if (tid.x >= gWidth || tid.y >= gHeight) return;
   float2 uv = (float2(tid.xy) + 0.5) / float2(gWidth, gHeight);
   float2 texel = 0.25 / float2(gWidth, gHeight);
   float s = 0.0;
   s += gLumaSrc.SampleLevel(gLinear, uv + float2(-texel.x, -texel.y), 0);
   s += gLumaSrc.SampleLevel(gLinear, uv + float2( texel.x, -texel.y), 0);
   s += gLumaSrc.SampleLevel(gLinear, uv + float2(-texel.x,  texel.y), 0);
   s += gLumaSrc.SampleLevel(gLinear, uv + float2( texel.x,  texel.y), 0);
   gLumaOut[tid.xy] = s * 0.25;
}

// Coarse-to-fine Lucas-Kanade optical flow refinement with 5x5 structure tensor.
// gParam0: flow scale when upsampling from coarser level (0.0 on coarsest init,
// 2.0 on first refine from coarser level, 1.0 on same-level iteration).
[numthreads(8, 8, 1)]
void CS_FlowRefine(uint3 tid : SV_DispatchThreadID)
{
   if (tid.x >= gWidth || tid.y >= gHeight) return;
   float2 invSize = 1.0 / float2(gWidth, gHeight);
   float2 baseUv = (float2(tid.xy) + 0.5) * invSize;

   float2 flow = float2(0.0, 0.0);
   if (gParam0 > 0.0) {
      flow = gFlowIn.SampleLevel(gLinear, baseUv, 0) * gParam0;
   }

   float sxx = 0.0;
   float syy = 0.0;
   float sxy = 0.0;
   float sxt = 0.0;
   float syt = 0.0;

   [unroll]
   for (int dy = -2; dy <= 2; ++dy) {
      [unroll]
      for (int dx = -2; dx <= 2; ++dx) {
         float2 uv0 = baseUv + float2(dx, dy) * invSize;
         float2 uv1 = uv0 + flow * invSize;

         float i0 = gLumaSrc.SampleLevel(gLinear, uv0, 0);
         float i1 = gLumaDst.SampleLevel(gLinear, uv1, 0);

         float ix = 0.5 * (
            gLumaDst.SampleLevel(gLinear, uv1 + float2(invSize.x, 0.0), 0) -
            gLumaDst.SampleLevel(gLinear, uv1 - float2(invSize.x, 0.0), 0));
         float iy = 0.5 * (
            gLumaDst.SampleLevel(gLinear, uv1 + float2(0.0, invSize.y), 0) -
            gLumaDst.SampleLevel(gLinear, uv1 - float2(0.0, invSize.y), 0));
         float it = i1 - i0;

         float w = (abs(dx) + abs(dy) <= 2) ? 1.0 : 0.5;
         sxx += w * ix * ix;
         syy += w * iy * iy;
         sxy += w * ix * iy;
         sxt += w * ix * it;
         syt += w * iy * it;
      }
   }

   // Tikhonov regularization keeps flat/sky regions stable.
   const float reg = 0.0025;
   sxx += reg;
   syy += reg;
   float det = sxx * syy - sxy * sxy;
   float2 delta = float2(0.0, 0.0);
   if (det > 1e-6) {
      delta.x = -(syy * sxt - sxy * syt) / det;
      delta.y = -(sxx * syt - sxy * sxt) / det;
   }
   delta = clamp(delta, float2(-3.0, -3.0), float2(3.0, 3.0));
   float2 nextFlow = clamp(flow + delta, float2(-64.0, -64.0), float2(64.0, 64.0));
   gFlowOut[tid.xy] = nextFlow;
}

// Edge-preserving 3x3 bilateral smooth of the flow field.
[numthreads(8, 8, 1)]
void CS_FlowSmooth(uint3 tid : SV_DispatchThreadID)
{
   if (tid.x >= gWidth || tid.y >= gHeight) return;
   float2 invSize = 1.0 / float2(gWidth, gHeight);
   float2 uv = (float2(tid.xy) + 0.5) * invSize;
   float centerLuma = gLumaSrc.SampleLevel(gLinear, uv, 0);
   float2 accum = float2(0.0, 0.0);
   float weightSum = 0.0;

   [unroll]
   for (int dy = -1; dy <= 1; ++dy) {
      [unroll]
      for (int dx = -1; dx <= 1; ++dx) {
         float2 nUv = uv + float2(dx, dy) * invSize;
         float nLuma = gLumaSrc.SampleLevel(gLinear, nUv, 0);
         float2 nFlow = gFlowIn.SampleLevel(gLinear, nUv, 0);
         float diff = abs(nLuma - centerLuma);
         float w = exp(-diff * 18.0);
         accum += nFlow * w;
         weightSum += w;
      }
   }
   gFlowOut[tid.xy] = weightSum > 1e-5 ? (accum / weightSum) : gFlowIn.Load(int3(tid.xy, 0));
}

// Bidirectional occlusion-aware warp at blend time t = gParam0 in (0, 1).
// Writes BGRA byte order into an R8G8B8A8_UNORM UAV for universal D3D11 support.
[numthreads(8, 8, 1)]
void CS_Warp(uint3 tid : SV_DispatchThreadID)
{
   if (tid.x >= gWidth || tid.y >= gHeight) return;
   float2 invSize = 1.0 / float2(gWidth, gHeight);
   float2 uv = (float2(tid.xy) + 0.5) * invSize;
   float t = gParam0;

   float2 f01 = gFlow01.SampleLevel(gLinear, uv, 0);
   float2 f10 = gFlow10.SampleLevel(gLinear, uv, 0);

   // Forward-backward consistency estimates disocclusion on each side.
   float2 back01 = gFlow10.SampleLevel(gLinear, uv + f01 * invSize, 0);
   float2 back10 = gFlow01.SampleLevel(gLinear, uv + f10 * invSize, 0);
   float err0 = length(f01 + back01);
   float err1 = length(f10 + back10);

   // Midpoint-projected bidirectional warp.
   float2 uv0 = saturate(uv - t * f01 * invSize);
   float2 uv1 = saturate(uv - (1.0 - t) * f10 * invSize);

   float3 c0 = gColor0.SampleLevel(gLinear, uv0, 0).rgb;
   float3 c1 = gColor1.SampleLevel(gLinear, uv1, 0).rgb;

   float w0 = (1.0 - t) * exp(-0.35 * err0);
   float w1 = t * exp(-0.35 * err1);
   float wSum = w0 + w1;

   float3 blended = wSum > 1e-4 ? ((c0 * w0 + c1 * w1) / wSum) : lerp(c0, c1, t);

   // Guard against extreme mismatch (e.g. abrupt scene cuts): favor nearest real frame.
   float colorDiff = length(c0 - c1);
   if (colorDiff > 0.75) {
      blended = t < 0.5 ? gColor0.Load(int3(tid.xy, 0)).rgb : gColor1.Load(int3(tid.xy, 0)).rgb;
   }

   // Output UAV is R8G8B8A8_UNORM, so swizzle .bgr to produce exact BGRA bytes.
   gColorOut[tid.xy] = float4(blended.b, blended.g, blended.r, 1.0);
}
)";

bool compile_cs(ID3D11Device *device, const char *entry,
   Microsoft::WRL::ComPtr<ID3D11ComputeShader> &out, std::string &problem)
{
   Microsoft::WRL::ComPtr<ID3DBlob> bytecode;
   Microsoft::WRL::ComPtr<ID3DBlob> errors;
   const HRESULT hr = D3DCompile(kInterpShaderSource, std::strlen(kInterpShaderSource),
      "MSOfflineInterp.hlsl", nullptr, nullptr, entry, "cs_5_0",
      D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, bytecode.GetAddressOf(), errors.GetAddressOf());
   if (FAILED(hr) || !bytecode) {
      problem = std::string("failed to compile ") + entry;
      if (errors && errors->GetBufferPointer() != nullptr) {
         problem += ": ";
         problem.append(static_cast<const char *>(errors->GetBufferPointer()), errors->GetBufferSize());
      }
      return false;
   }
   if (FAILED(device->CreateComputeShader(bytecode->GetBufferPointer(), bytecode->GetBufferSize(),
          nullptr, out.ReleaseAndGetAddressOf()))) {
      problem = std::string("CreateComputeShader failed for ") + entry;
      return false;
   }
   return true;
}

bool create_rw_tex(ID3D11Device *device, std::uint32_t w, std::uint32_t h, DXGI_FORMAT fmt,
   Microsoft::WRL::ComPtr<ID3D11Texture2D> &tex,
   Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> &srv,
   Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView> &uav)
{
   D3D11_TEXTURE2D_DESC desc{};
   desc.Width = w;
   desc.Height = h;
   desc.MipLevels = 1;
   desc.ArraySize = 1;
   desc.Format = fmt;
   desc.SampleDesc.Count = 1;
   desc.Usage = D3D11_USAGE_DEFAULT;
   desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
   if (FAILED(device->CreateTexture2D(&desc, nullptr, tex.ReleaseAndGetAddressOf()))) return false;
   if (FAILED(device->CreateShaderResourceView(tex.Get(), nullptr, srv.ReleaseAndGetAddressOf()))) return false;
   if (FAILED(device->CreateUnorderedAccessView(tex.Get(), nullptr, uav.ReleaseAndGetAddressOf()))) return false;
   return true;
}

} // namespace

bool OfflineInterpolator::initialize(ID3D11Device *device, ID3D11DeviceContext *context,
   std::uint32_t width, std::uint32_t height, std::string &problem)
{
   shutdown();
   if (device == nullptr || context == nullptr || width < 16 || height < 16) {
      problem = "invalid device or frame dimensions for offline interpolation";
      return false;
   }
   device_ = device;
   context_ = context;
   width_ = width;
   height_ = height;

   if (!compile_cs(device_, "CS_Luma", csLuma_, problem)
       || !compile_cs(device_, "CS_Downsample", csDownsample_, problem)
       || !compile_cs(device_, "CS_FlowRefine", csFlowRefine_, problem)
       || !compile_cs(device_, "CS_FlowSmooth", csFlowSmooth_, problem)
       || !compile_cs(device_, "CS_Warp", csWarp_, problem)) {
      shutdown();
      return false;
   }

   D3D11_BUFFER_DESC cbDesc{};
   cbDesc.ByteWidth = sizeof(InterpConstants);
   cbDesc.Usage = D3D11_USAGE_DYNAMIC;
   cbDesc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
   cbDesc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
   if (FAILED(device_->CreateBuffer(&cbDesc, nullptr, constants_.ReleaseAndGetAddressOf()))) {
      problem = "failed to create interpolator constant buffer";
      shutdown();
      return false;
   }

   D3D11_SAMPLER_DESC sampDesc{};
   sampDesc.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
   sampDesc.AddressU = D3D11_TEXTURE_ADDRESS_CLAMP;
   sampDesc.AddressV = D3D11_TEXTURE_ADDRESS_CLAMP;
   sampDesc.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
   if (FAILED(device_->CreateSamplerState(&sampDesc, linearSampler_.ReleaseAndGetAddressOf()))) {
      problem = "failed to create interpolator sampler";
      shutdown();
      return false;
   }

   D3D11_TEXTURE2D_DESC colorDesc{};
   colorDesc.Width = width;
   colorDesc.Height = height;
   colorDesc.MipLevels = 1;
   colorDesc.ArraySize = 1;
   colorDesc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
   colorDesc.SampleDesc.Count = 1;
   colorDesc.Usage = D3D11_USAGE_DEFAULT;
   colorDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
   for (int i = 0; i < 2; ++i) {
      if (FAILED(device_->CreateTexture2D(&colorDesc, nullptr, colorTex_[i].ReleaseAndGetAddressOf()))
          || FAILED(device_->CreateShaderResourceView(colorTex_[i].Get(), nullptr,
                colorSrv_[i].ReleaseAndGetAddressOf()))) {
         problem = "failed to create interpolator colour textures";
         shutdown();
         return false;
      }
   }

   D3D11_TEXTURE2D_DESC outDesc{};
   outDesc.Width = width;
   outDesc.Height = height;
   outDesc.MipLevels = 1;
   outDesc.ArraySize = 1;
   outDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
   outDesc.SampleDesc.Count = 1;
   outDesc.Usage = D3D11_USAGE_DEFAULT;
   outDesc.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
   if (FAILED(device_->CreateTexture2D(&outDesc, nullptr, outputTex_.ReleaseAndGetAddressOf()))
       || FAILED(device_->CreateUnorderedAccessView(outputTex_.Get(), nullptr,
             outputUav_.ReleaseAndGetAddressOf()))) {
      problem = "failed to create interpolator output texture";
      shutdown();
      return false;
   }

   D3D11_TEXTURE2D_DESC stageDesc = outDesc;
   stageDesc.Usage = D3D11_USAGE_STAGING;
   stageDesc.BindFlags = 0;
   stageDesc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
   if (FAILED(device_->CreateTexture2D(&stageDesc, nullptr, stagingTex_.ReleaseAndGetAddressOf()))) {
      problem = "failed to create interpolator staging texture";
      shutdown();
      return false;
   }

   std::uint32_t lw = width;
   std::uint32_t lh = height;
   for (std::size_t k = 0; k < kLevels; ++k) {
      levels_[k].width = lw;
      levels_[k].height = lh;
      for (int i = 0; i < 2; ++i) {
         if (!create_rw_tex(device_, lw, lh, DXGI_FORMAT_R16_FLOAT,
                levels_[k].luma[i], levels_[k].lumaSrv[i], levels_[k].lumaUav[i])
             || !create_rw_tex(device_, lw, lh, DXGI_FORMAT_R16G16_FLOAT,
                levels_[k].flow01[i], levels_[k].flow01Srv[i], levels_[k].flow01Uav[i])
             || !create_rw_tex(device_, lw, lh, DXGI_FORMAT_R16G16_FLOAT,
                levels_[k].flow10[i], levels_[k].flow10Srv[i], levels_[k].flow10Uav[i])) {
            problem = "failed to allocate optical-flow pyramid";
            shutdown();
            return false;
         }
      }
      lw = std::max(1u, (lw + 1u) / 2u);
      lh = std::max(1u, (lh + 1u) / 2u);
   }

   initialized_ = true;
   return true;
}

void OfflineInterpolator::shutdown()
{
   for (auto &lvl : levels_) {
      for (int i = 0; i < 2; ++i) {
         lvl.lumaUav[i].Reset();
         lvl.lumaSrv[i].Reset();
         lvl.luma[i].Reset();
         lvl.flow01Uav[i].Reset();
         lvl.flow01Srv[i].Reset();
         lvl.flow01[i].Reset();
         lvl.flow10Uav[i].Reset();
         lvl.flow10Srv[i].Reset();
         lvl.flow10[i].Reset();
      }
   }
   csWarp_.Reset();
   csFlowSmooth_.Reset();
   csFlowRefine_.Reset();
   csDownsample_.Reset();
   csLuma_.Reset();
   linearSampler_.Reset();
   constants_.Reset();
   stagingTex_.Reset();
   outputUav_.Reset();
   outputTex_.Reset();
   for (int i = 0; i < 2; ++i) {
      colorSrv_[i].Reset();
      colorTex_[i].Reset();
   }
   device_ = nullptr;
   context_ = nullptr;
   frameCount_ = 0;
   currentSlot_ = 0;
   initialized_ = false;
}

void OfflineInterpolator::update_constants(std::uint32_t width, std::uint32_t height,
   float param0, float param1)
{
   D3D11_MAPPED_SUBRESOURCE mapped{};
   if (SUCCEEDED(context_->Map(constants_.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) {
      InterpConstants cb{width, height, param0, param1};
      std::memcpy(mapped.pData, &cb, sizeof(cb));
      context_->Unmap(constants_.Get(), 0);
   }
   ID3D11Buffer *cbs[] = {constants_.Get()};
   context_->CSSetConstantBuffers(0, 1, cbs);
}

void OfflineInterpolator::build_pyramid(std::uint32_t slot)
{
   ID3D11SamplerState *samps[] = {linearSampler_.Get()};
   context_->CSSetSamplers(0, 1, samps);

   // Level 0: BGRA -> Luma
   update_constants(levels_[0].width, levels_[0].height, 0.0f, 0.0f);
   ID3D11ShaderResourceView *srvs0[] = {colorSrv_[slot].Get()};
   ID3D11UnorderedAccessView *uavs0[] = {levels_[0].lumaUav[slot].Get()};
   context_->CSSetShader(csLuma_.Get(), nullptr, 0);
   context_->CSSetShaderResources(0, 1, srvs0);
   context_->CSSetUnorderedAccessViews(0, 1, uavs0, nullptr);
   context_->Dispatch((levels_[0].width + 7u) / 8u, (levels_[0].height + 7u) / 8u, 1u);

   ID3D11UnorderedAccessView *nullUav[] = {nullptr};
   ID3D11ShaderResourceView *nullSrv[] = {nullptr};
   context_->CSSetUnorderedAccessViews(0, 1, nullUav, nullptr);
   context_->CSSetShaderResources(0, 1, nullSrv);

   // Levels 1..kLevels-1: 2x downsample
   context_->CSSetShader(csDownsample_.Get(), nullptr, 0);
   for (std::size_t k = 1; k < kLevels; ++k) {
      update_constants(levels_[k].width, levels_[k].height, 0.0f, 0.0f);
      ID3D11ShaderResourceView *srvs[] = {levels_[k - 1].lumaSrv[slot].Get()};
      ID3D11UnorderedAccessView *uavs[] = {levels_[k].lumaUav[slot].Get()};
      context_->CSSetShaderResources(0, 1, srvs);
      context_->CSSetUnorderedAccessViews(0, 1, uavs, nullptr);
      context_->Dispatch((levels_[k].width + 7u) / 8u, (levels_[k].height + 7u) / 8u, 1u);
      context_->CSSetUnorderedAccessViews(0, 1, nullUav, nullptr);
      context_->CSSetShaderResources(0, 1, nullSrv);
   }
}

void OfflineInterpolator::solve_direction(std::uint32_t srcSlot, std::uint32_t dstSlot, bool forward)
{
   ID3D11SamplerState *samps[] = {linearSampler_.Get()};
   context_->CSSetSamplers(0, 1, samps);
   ID3D11ShaderResourceView *nullSrvs[3] = {nullptr, nullptr, nullptr};
   ID3D11UnorderedAccessView *nullUav[] = {nullptr};

   for (int k = static_cast<int>(kLevels) - 1; k >= 0; --k) {
      auto &lvl = levels_[static_cast<std::size_t>(k)];
      auto &flowSrv = forward ? lvl.flow01Srv : lvl.flow10Srv;
      auto &flowUav = forward ? lvl.flow01Uav : lvl.flow10Uav;
      const std::uint32_t gx = (lvl.width + 7u) / 8u;
      const std::uint32_t gy = (lvl.height + 7u) / 8u;

      // Pass 1: refine from coarser level (or zero on coarsest) -> ping slot 0
      ID3D11ShaderResourceView *coarseSrv = nullptr;
      float upScale = 0.0f;
      if (k < static_cast<int>(kLevels) - 1) {
         auto &coarser = levels_[static_cast<std::size_t>(k + 1)];
         coarseSrv = forward ? coarser.flow01Srv[0].Get() : coarser.flow10Srv[0].Get();
         upScale = 2.0f;
      }
      update_constants(lvl.width, lvl.height, upScale, 0.0f);
      ID3D11ShaderResourceView *srvs1[3] = {
         lvl.lumaSrv[srcSlot].Get(), lvl.lumaSrv[dstSlot].Get(), coarseSrv};
      ID3D11UnorderedAccessView *uavs1[] = {flowUav[0].Get()};
      context_->CSSetShader(csFlowRefine_.Get(), nullptr, 0);
      context_->CSSetShaderResources(0, 3, srvs1);
      context_->CSSetUnorderedAccessViews(0, 1, uavs1, nullptr);
      context_->Dispatch(gx, gy, 1u);
      context_->CSSetUnorderedAccessViews(0, 1, nullUav, nullptr);
      context_->CSSetShaderResources(0, 3, nullSrvs);

      // Pass 2: second refinement iteration 0 -> 1
      update_constants(lvl.width, lvl.height, 1.0f, 0.0f);
      ID3D11ShaderResourceView *srvs2[3] = {
         lvl.lumaSrv[srcSlot].Get(), lvl.lumaSrv[dstSlot].Get(), flowSrv[0].Get()};
      ID3D11UnorderedAccessView *uavs2[] = {flowUav[1].Get()};
      context_->CSSetShaderResources(0, 3, srvs2);
      context_->CSSetUnorderedAccessViews(0, 1, uavs2, nullptr);
      context_->Dispatch(gx, gy, 1u);
      context_->CSSetUnorderedAccessViews(0, 1, nullUav, nullptr);
      context_->CSSetShaderResources(0, 3, nullSrvs);

      // Pass 3: edge-preserving bilateral smooth 1 -> 0
      update_constants(lvl.width, lvl.height, 0.0f, 0.0f);
      ID3D11ShaderResourceView *srvs3[3] = {
         lvl.lumaSrv[srcSlot].Get(), nullptr, flowSrv[1].Get()};
      ID3D11UnorderedAccessView *uavs3[] = {flowUav[0].Get()};
      context_->CSSetShader(csFlowSmooth_.Get(), nullptr, 0);
      context_->CSSetShaderResources(0, 3, srvs3);
      context_->CSSetUnorderedAccessViews(0, 1, uavs3, nullptr);
      context_->Dispatch(gx, gy, 1u);
      context_->CSSetUnorderedAccessViews(0, 1, nullUav, nullptr);
      context_->CSSetShaderResources(0, 3, nullSrvs);
   }
}

bool OfflineInterpolator::push_frame(const std::uint8_t *bgraPixels)
{
   if (!initialized_ || bgraPixels == nullptr) return false;
   currentSlot_ = (frameCount_ == 0) ? 0u : (1u - currentSlot_);
   context_->UpdateSubresource(colorTex_[currentSlot_].Get(), 0, nullptr, bgraPixels, width_ * 4u, 0);
   build_pyramid(currentSlot_);
   ++frameCount_;
   return frameCount_ >= 2;
}

void OfflineInterpolator::compute_flow()
{
   if (!ready()) return;
   const std::uint32_t prevSlot = 1u - currentSlot_;
   solve_direction(prevSlot, currentSlot_, true);
   solve_direction(currentSlot_, prevSlot, false);
}

bool OfflineInterpolator::interpolate(float t, std::uint8_t *outBgraPixels)
{
   if (!ready() || outBgraPixels == nullptr) return false;
   const std::uint32_t prevSlot = 1u - currentSlot_;

   update_constants(width_, height_, t, 0.0f);
   ID3D11SamplerState *samps[] = {linearSampler_.Get()};
   ID3D11ShaderResourceView *srvs[4] = {
      colorSrv_[prevSlot].Get(),
      colorSrv_[currentSlot_].Get(),
      levels_[0].flow01Srv[0].Get(),
      levels_[0].flow10Srv[0].Get(),
   };
   ID3D11UnorderedAccessView *uavs[] = {outputUav_.Get()};
   context_->CSSetSamplers(0, 1, samps);
   context_->CSSetShader(csWarp_.Get(), nullptr, 0);
   context_->CSSetShaderResources(0, 4, srvs);
   context_->CSSetUnorderedAccessViews(0, 1, uavs, nullptr);
   context_->Dispatch((width_ + 7u) / 8u, (height_ + 7u) / 8u, 1u);

   ID3D11UnorderedAccessView *nullUav[] = {nullptr};
   ID3D11ShaderResourceView *nullSrvs[4] = {nullptr, nullptr, nullptr, nullptr};
   ID3D11SamplerState *nullSamps[] = {nullptr};
   ID3D11Buffer *nullCb[] = {nullptr};
   context_->CSSetUnorderedAccessViews(0, 1, nullUav, nullptr);
   context_->CSSetShaderResources(0, 4, nullSrvs);
   context_->CSSetSamplers(0, 1, nullSamps);
   context_->CSSetConstantBuffers(0, 1, nullCb);
   context_->CSSetShader(nullptr, nullptr, 0);

   context_->CopyResource(stagingTex_.Get(), outputTex_.Get());
   D3D11_MAPPED_SUBRESOURCE mapped{};
   if (FAILED(context_->Map(stagingTex_.Get(), 0, D3D11_MAP_READ, 0, &mapped))) {
      return false;
   }
   const UINT rowPitch = width_ * 4u;
   const auto *src = static_cast<const std::uint8_t *>(mapped.pData);
   for (std::uint32_t y = 0; y < height_; ++y) {
      std::memcpy(outBgraPixels + static_cast<std::size_t>(y) * rowPitch,
         src + static_cast<std::size_t>(y) * mapped.RowPitch, rowPitch);
   }
   context_->Unmap(stagingTex_.Get(), 0);
   return true;
}

} // namespace prismshade::windows
