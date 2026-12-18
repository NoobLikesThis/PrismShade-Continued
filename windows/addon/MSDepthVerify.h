#pragma once

// Is this depth surface holding a scene, or a cleared buffer?
//
// The cheap answer, and the one that does not touch a single pipeline state: copy
// a 64x36 patch of the depth texture into a staging texture and look at the
// floats.  The friend's DepthProbe answers the same question by drawing a
// fullscreen triangle with a sampling pixel shader; that reads back the same
// numbers but rewrites viewport, render targets, blend, raster and shader slots
// on the immediate context in the middle of the client's frame.  A region copy
// costs one CopySubresourceRegion and one Map, and leaves the context exactly as
// it found it, which matters because the caller runs inside PrismShade's frame.
//
// Limits, stated where the caller can see them:
//   * MSAA depth cannot be copied to a single-sample staging texture, so a
//     multisampled surface is reported as unverifiable (true) rather than
//     rejected - the gate must not invent a refusal it cannot measure.
//   * Only 32-bit float depth is inspected; anything else is unverifiable.
//   * The patch is 64x36 at the centre of the surface: a frame where every one
//     of those pixels is at the near plane or the far plane reports no scene.

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <d3d11.h>

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace prismshade::windows {

// Same rule the friend's HasSceneDepth applies: a real scene has finite values
// strictly between the cleared ends of the depth range.
inline bool scene_depth_samples(const float *values, std::size_t count, std::size_t required = 4)
{
   if (values == nullptr) return false;
   std::size_t valid = 0;
   for (std::size_t i = 0; i < count; ++i) {
      const float z = values[i];
      if (std::isfinite(z) && z > 0.0000001f && z < 0.9999999f && ++valid >= required) return true;
   }
   return false;
}

namespace detail {

struct Staging {
   ID3D11Texture2D *texture = nullptr;
   UINT width = 0;
   UINT height = 0;
   DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
};

inline void release(Staging &staging)
{
   if (staging.texture != nullptr) {
      staging.texture->Release();
      staging.texture = nullptr;
   }
   staging.width = 0;
   staging.height = 0;
   staging.format = DXGI_FORMAT_UNKNOWN;
}

} // namespace detail

// Returns false only when the surface was measured and held no scene depth.
// True means either "scene present" or "not measurable here".
inline bool verify_scene_depth(ID3D11Device *device, ID3D11DeviceContext *context,
   ID3D11Texture2D *surface)
{
   if (device == nullptr || context == nullptr || surface == nullptr) return true;

   D3D11_TEXTURE2D_DESC desc{};
   surface->GetDesc(&desc);
   if (desc.SampleDesc.Count != 1) return true;
   if (desc.Format != DXGI_FORMAT_D32_FLOAT && desc.Format != DXGI_FORMAT_R32_FLOAT
      && desc.Format != DXGI_FORMAT_R32_TYPELESS)
      return true;
   if (desc.Width < 8 || desc.Height < 8) return true;

   constexpr UINT kWidth = 64;
   constexpr UINT kHeight = 36;
   const UINT width = desc.Width < kWidth ? desc.Width : kWidth;
   const UINT height = desc.Height < kHeight ? desc.Height : kHeight;
   const UINT left = (desc.Width - width) / 2;
   const UINT top = (desc.Height - height) / 2;

   // One staging texture per shape, reused for the life of the process: the add-on
   // asks this question every 50 ms and a create/destroy pair per frame is churn
   // on the client's device for no reason.
   static detail::Staging staging;
   if (staging.texture == nullptr || staging.width != width || staging.height != height
      || staging.format != desc.Format) {
      detail::release(staging);
      D3D11_TEXTURE2D_DESC target{};
      target.Width = width;
      target.Height = height;
      target.MipLevels = 1;
      target.ArraySize = 1;
      target.Format = desc.Format;
      target.SampleDesc.Count = 1;
      target.Usage = D3D11_USAGE_STAGING;
      target.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
      if (FAILED(device->CreateTexture2D(&target, nullptr, &staging.texture))) {
         staging.texture = nullptr;
         return true;
      }
      staging.width = width;
      staging.height = height;
      staging.format = desc.Format;
   }

   D3D11_BOX box{left, top, 0, left + width, top + height, 1};
   context->CopySubresourceRegion(staging.texture, 0, 0, 0, 0, surface, 0, &box);

   D3D11_MAPPED_SUBRESOURCE mapped{};
   // A plain READ blocks until the copy lands.  That is one patch of 64x36 floats
   // at 20 Hz, and the alternative - DO_NOT_WAIT plus a pending flag - keeps a
   // copy in flight across a frame in which the surface may already be released.
   if (FAILED(context->Map(staging.texture, 0, D3D11_MAP_READ, 0, &mapped))) return true;

   std::vector<float> samples(static_cast<std::size_t>(width) * height);
   for (UINT y = 0; y < height; ++y) {
      std::memcpy(samples.data() + static_cast<std::size_t>(y) * width,
         static_cast<const unsigned char *>(mapped.pData) + static_cast<std::size_t>(y) * mapped.RowPitch,
         static_cast<std::size_t>(width) * sizeof(float));
   }
   context->Unmap(staging.texture, 0);

   return scene_depth_samples(samples.data(), samples.size());
}

} // namespace prismshade::windows
