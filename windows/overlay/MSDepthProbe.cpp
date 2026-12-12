#include "MSDepthProbe.h"

#include <d3dcompiler.h>

#include <cstring>
#include <vector>

namespace prismshade::windows {
namespace {

// One thread per pixel: the shader loads straight from the depth texture, so
// what lands in the 64x36 target is what an effect sampling this resource would
// read.  The divisor maps SV_POSITION back into texture space.
constexpr const char *kSampleShader = R"HLSL(
Texture2D<float> SceneDepth : register(t0);

float main(float4 position : SV_POSITION) : SV_TARGET
{
    uint width, height;
    SceneDepth.GetDimensions(width, height);
    const uint2 texel = uint2(position.xy * float2((float)width / 64.0, (float)height / 36.0));
    return SceneDepth.Load(int3(min(texel, uint2(width - 1, height - 1)), 0));
}
)HLSL";

}

void DepthProbe::reset()
{
   pending_ = false;
   verified_ = false;
   next_ = {};
}

void DepthProbe::release()
{
   reset();
   staging_.Reset();
   targetView_.Reset();
   target_.Reset();
   shader_.Reset();
}

bool DepthProbe::initialize(ID3D11Device *device)
{
   if (shader_ && target_ && targetView_ && staging_) return true;
   release();
   Microsoft::WRL::ComPtr<ID3DBlob> blob;
   Microsoft::WRL::ComPtr<ID3DBlob> errors;
   last_ = D3DCompile(kSampleShader, std::strlen(kSampleShader), "depth-probe", nullptr, nullptr,
      "main", "ps_5_0", D3DCOMPILE_ENABLE_STRICTNESS, 0, blob.GetAddressOf(), errors.GetAddressOf());
   if (FAILED(last_)) return false;
   last_ = device->CreatePixelShader(blob->GetBufferPointer(), blob->GetBufferSize(), nullptr,
      shader_.GetAddressOf());
   if (FAILED(last_)) return false;

   D3D11_TEXTURE2D_DESC descriptor{};
   descriptor.Width = kWidth;
   descriptor.Height = kHeight;
   descriptor.MipLevels = 1;
   descriptor.ArraySize = 1;
   descriptor.Format = DXGI_FORMAT_R32_FLOAT;
   descriptor.SampleDesc.Count = 1;
   descriptor.Usage = D3D11_USAGE_DEFAULT;
   descriptor.BindFlags = D3D11_BIND_RENDER_TARGET;
   last_ = device->CreateTexture2D(&descriptor, nullptr, target_.GetAddressOf());
   if (FAILED(last_)) return false;
   last_ = device->CreateRenderTargetView(target_.Get(), nullptr, targetView_.GetAddressOf());
   if (FAILED(last_)) return false;

   descriptor.Usage = D3D11_USAGE_STAGING;
   descriptor.BindFlags = 0;
   descriptor.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
   last_ = device->CreateTexture2D(&descriptor, nullptr, staging_.GetAddressOf());
   return SUCCEEDED(last_);
}

bool DepthProbe::tick(ID3D11Device *device, ID3D11DeviceContext *context,
   ID3D11VertexShader *vertex, ID3D11ShaderResourceView *depth)
{
   if (verified_ && !measuring_) return true;
   if (!device || !context || !vertex || !depth) return false;

   if (pending_) {
      D3D11_MAPPED_SUBRESOURCE mapped{};
      const HRESULT mapped_result = context->Map(staging_.Get(), 0, D3D11_MAP_READ,
         D3D11_MAP_FLAG_DO_NOT_WAIT, &mapped);
      if (mapped_result == DXGI_ERROR_WAS_STILL_DRAWING) return false;
      pending_ = false;
      if (SUCCEEDED(mapped_result)) {
         std::vector<float> samples(static_cast<std::size_t>(kWidth) * kHeight);
         for (UINT row = 0; row < kHeight; ++row) {
            std::memcpy(samples.data() + static_cast<std::size_t>(row) * kWidth,
               static_cast<const unsigned char *>(mapped.pData) + static_cast<std::size_t>(row) * mapped.RowPitch,
               kWidth * sizeof(float));
         }
         context->Unmap(staging_.Get(), 0);
         // Where the scene actually is inside the depth target.  The rest of a
         // downscaled target is the cleared far value.
         {
            unsigned left = kWidth, top = kHeight, right = 0, bottom = 0;
            for (unsigned y = 0; y < kHeight; ++y) {
               for (unsigned x = 0; x < kWidth; ++x) {
                  if (samples[static_cast<std::size_t>(y) * kWidth + x] >= 0.999f) continue;
                  if (x < left) left = x;
                  if (x > right) right = x;
                  if (y < top) top = y;
                  if (y > bottom) bottom = y;
               }
            }
            if (right >= left && bottom >= top) {
               boundLeft_ = left;
               boundTop_ = top;
               boundRight_ = right + 1;
               boundBottom_ = bottom + 1;
               boundsValid_ = true;
            }
         }
         verified_ = has_scene_depth(samples.data(), samples.size());
         if (verified_) {
            last_ = S_OK;
            return true;
         }
      } else {
         last_ = mapped_result;
      }
   }

   const auto now = std::chrono::steady_clock::now();
   if (now < next_) return false;
   if (!initialize(device)) {
      next_ = now + std::chrono::milliseconds(40);
      return false;
   }
   next_ = now + std::chrono::milliseconds(40);

   D3D11_VIEWPORT viewport{};
   viewport.Width = static_cast<float>(kWidth);
   viewport.Height = static_cast<float>(kHeight);
   viewport.MinDepth = 0.0f;
   viewport.MaxDepth = 1.0f;
   context->OMSetRenderTargets(1, targetView_.GetAddressOf(), nullptr);
   context->RSSetViewports(1, &viewport);
   context->IASetInputLayout(nullptr);
   context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
   context->VSSetShader(vertex, nullptr, 0);
   context->GSSetShader(nullptr, nullptr, 0);
   context->HSSetShader(nullptr, nullptr, 0);
   context->DSSetShader(nullptr, nullptr, 0);
   context->PSSetShader(shader_.Get(), nullptr, 0);
   context->PSSetShaderResources(0, 1, &depth);
   context->Draw(3, 0);
   ID3D11ShaderResourceView *none = nullptr;
   context->PSSetShaderResources(0, 1, &none);
   context->OMSetRenderTargets(0, nullptr, nullptr);
   context->CopyResource(staging_.Get(), target_.Get());
   context->Flush();
   pending_ = true;
   return false;
}

}
