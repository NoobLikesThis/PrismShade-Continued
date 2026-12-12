#include "MSSharedDepth.h"
#include "MSDepthPublisher.h"
#include "../transport/MSDepthPacket.h"

#include <dxgi.h>
#include <wrl/client.h>

namespace prismshade::windows {
namespace {

using Microsoft::WRL::ComPtr;

// Two milliseconds is the whole budget.  The consumer holds the key for a
// blit; if it is gone, wedged, or slower than this, the frame is skipped.  An
// INFINITE wait here would freeze the game the moment the overlay dies, which
// is the one failure mode that must never happen inside somebody else's
// process.
constexpr DWORD kAcquireTimeoutMilliseconds = 2;

// Two surfaces, alternated per frame: one is being sampled by the overlay
// while the other is being written, so depth can never belong to a frame the
// colour has not reached.  One surface made every sample race the next copy.
ComPtr<ID3D11Texture2D> shared[2];
ComPtr<IDXGIKeyedMutex> ownership[2];
ComPtr<ID3D11Device> producer;
D3D11_TEXTURE2D_DESC descriptor{};
std::uint64_t handle[2] = {0, 0};
// The surface named by the last successful publish, read by the capture's
// diagnostic record when it has no candidate of its own.
std::uint64_t gLastHandle = 0;
std::uint32_t gLastWidth = 0;
std::uint32_t gLastHeight = 0;
std::uint32_t gLastFormat = 0;

// The surface keeps whatever depth format the client chose; a consumer that
// wants a sampleable view makes its own on its own device.
bool create_surface(ID3D11Device *device, const D3D11_TEXTURE2D_DESC &source,
   std::uint32_t targetWidth, std::uint32_t targetHeight)
{
   D3D11_TEXTURE2D_DESC description = source;
   // The drawable, not the scene: the scene is copied into the top-left.
   if (targetWidth > description.Width) description.Width = targetWidth;
   if (targetHeight > description.Height) description.Height = targetHeight;
   description.Usage = D3D11_USAGE_DEFAULT;
   // A surface created with no bind flags can be opened but not viewed: the
   // consumer's CreateShaderResourceView fails and every frame is rejected.
   description.BindFlags = D3D11_BIND_SHADER_RESOURCE;
   description.CPUAccessFlags = 0;
   // Keyed mutex, not plain shared: both devices touch this surface every
   // frame, and the key is what keeps the copy and the sample from overlapping.
   description.MiscFlags = D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX;
   description.ArraySize = 1;
   description.MipLevels = 1;
   for (unsigned slot = 0; slot < 2; ++slot) {
      ComPtr<ID3D11Texture2D> created;
      if (FAILED(device->CreateTexture2D(&description, nullptr, created.GetAddressOf()))) return false;
      ComPtr<IDXGIKeyedMutex> keyed;
      // Without the interface the surface would be shared but unsynchronised;
      // refuse it rather than race the consumer.
      if (FAILED(created.As(&keyed)) || !keyed) return false;
      ComPtr<IDXGIResource> resource;
      if (FAILED(created.As(&resource))) return false;
      HANDLE token = nullptr;
      if (FAILED(resource->GetSharedHandle(&token)) || token == nullptr) return false;
      shared[slot] = created;
      ownership[slot] = keyed;
      handle[slot] = static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(token));
   }
   producer = device;
   descriptor = description;
   return true;
}

}

bool shared_depth_publish(ID3D11Device *device, ID3D11DeviceContext *context,
   ID3D11Texture2D *depth, std::uint64_t frame,
   std::uint32_t targetWidth, std::uint32_t targetHeight)
{
   if (!device || !context || !depth) return false;
   D3D11_TEXTURE2D_DESC source{};
   depth->GetDesc(&source);
   if (source.Width == 0 || source.Height == 0 || source.Width > 4096 || source.Height > 4096) return false;
   if (source.SampleDesc.Count != 1) return false;
   const std::uint32_t wantedWidth = targetWidth > source.Width ? targetWidth : source.Width;
   const std::uint32_t wantedHeight = targetHeight > source.Height ? targetHeight : source.Height;

   const bool usable = shared[0] && shared[1] && producer.Get() == device
      && descriptor.Width == wantedWidth && descriptor.Height == wantedHeight
      && descriptor.Format == source.Format;
   if (!usable && !create_surface(device, source, targetWidth, targetHeight)) return false;

   // The surface the consumer is not holding.  A counter, not the frame
   // number: the frame counter steps by even amounts on some routes, so its
   // low bit never changed and the writer stayed on one surface.
   static unsigned publishCount = 0;
   static unsigned failedCount = 0;
   const unsigned attempt = ++publishCount;
   const unsigned slot = (attempt - 1U) & 1U;
   // Bounded acquire.  A stale handle or a dead consumer gives a failure here
   // and the frame is dropped; the game keeps rendering either way.
   if (!ownership[slot]) return false;
   const HRESULT acquired = ownership[slot]->AcquireSync(0, kAcquireTimeoutMilliseconds);
   if (FAILED(acquired)) {
      ++failedCount;
      // Keep the last good surface named but advance the tag, so a log shows
      // "called and failed" (tag climbing, handle unchanged) instead of it
      // looking like a producer that was never called again.
      if (gLastHandle != 0) publisher_shared_depth(gLastHandle, gLastWidth, gLastHeight, gLastFormat,
         frame, (static_cast<std::uint64_t>(failedCount) << 32) | attempt);
      return false;
   }
   // Scene at the top-left of the drawable-sized surface; the rest keeps its
   // last content, which is outside the scene and covered by UI anyway.
   const D3D11_BOX box{0, 0, 0, source.Width, source.Height, 1};
   context->CopySubresourceRegion(shared[slot].Get(), 0, 0, 0, 0, depth, 0, &box);
   ownership[slot]->ReleaseSync(0);

   // The consumer samples this with the colour frame's UVs: it must be told
   // the padded shape, not the scene's.
   gLastHandle = handle[slot];
   gLastWidth = descriptor.Width;
   gLastHeight = descriptor.Height;
   gLastFormat = static_cast<std::uint32_t>(source.Format);
   publisher_shared_depth(gLastHandle, gLastWidth, gLastHeight, gLastFormat, frame, attempt);
   return true;
}

bool shared_depth_last(std::uint64_t &handleOut, std::uint32_t &width,
   std::uint32_t &height, std::uint32_t &format)
{
   handleOut = gLastHandle;
   width = gLastWidth;
   height = gLastHeight;
   format = gLastFormat;
   return gLastHandle != 0;
}

void shared_depth_release()
{
   for (unsigned slot = 0; slot < 2; ++slot) {
      ownership[slot].Reset();
      shared[slot].Reset();
      handle[slot] = 0;
   }
   producer.Reset();
}

}
