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

ComPtr<ID3D11Texture2D> shared;
ComPtr<IDXGIKeyedMutex> ownership;
ComPtr<ID3D11Device> producer;
D3D11_TEXTURE2D_DESC descriptor{};
std::uint64_t handle = 0;

// The surface keeps whatever depth format the client chose; a consumer that
// wants a sampleable view makes its own on its own device.
bool create_surface(ID3D11Device *device, const D3D11_TEXTURE2D_DESC &source)
{
   D3D11_TEXTURE2D_DESC description = source;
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
   shared = created;
   ownership = keyed;
   producer = device;
   descriptor = description;
   handle = static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(token));
   return true;
}

}

bool shared_depth_publish(ID3D11Device *device, ID3D11DeviceContext *context,
   ID3D11Texture2D *depth, std::uint64_t frame)
{
   if (!device || !context || !depth) return false;
   D3D11_TEXTURE2D_DESC source{};
   depth->GetDesc(&source);
   if (source.Width == 0 || source.Height == 0 || source.Width > 4096 || source.Height > 4096) return false;
   if (source.SampleDesc.Count != 1) return false;

   const bool usable = shared && producer.Get() == device
      && descriptor.Width == source.Width && descriptor.Height == source.Height
      && descriptor.Format == source.Format;
   if (!usable && !create_surface(device, source)) return false;

   // Bounded acquire.  A stale handle or a dead consumer gives a failure here
   // and the frame is dropped; the game keeps rendering either way.
   if (!ownership) return false;
   // The key is released on every exit, including a copy that faults.
   struct Keyed {
      IDXGIKeyedMutex *mutex;
      bool held = false;
      ~Keyed() { if (held) mutex->ReleaseSync(0); }
   } key{ownership.Get()};
   const HRESULT acquired = key.mutex->AcquireSync(0, kAcquireTimeoutMilliseconds);
   if (acquired == static_cast<HRESULT>(WAIT_ABANDONED)) {
      // The previous owner died holding the key, so it is ours now, but the
      // surface contents are unknown: hand it back and rebuild next frame.
      key.mutex->ReleaseSync(0);
      shared.Reset();
      return false;
   }
   if (FAILED(acquired)) return false;
   key.held = true;
   context->CopyResource(shared.Get(), depth);
   const HRESULT released = key.mutex->ReleaseSync(0);
   key.held = false;
   if (FAILED(released)) return false;

   publisher_shared_depth(handle, source.Width, source.Height,
      static_cast<std::uint32_t>(source.Format), frame);
   return true;
}

void shared_depth_release()
{
   ownership.Reset();
   shared.Reset();
   producer.Reset();
   handle = 0;
}

}
