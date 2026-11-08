#include "MSSharedDepth.h"
#include "MSDepthPublisher.h"
#include "../transport/MSDepthPacket.h"

#include <dxgi.h>
#include <wrl/client.h>

namespace prismshade::windows {
namespace {

using Microsoft::WRL::ComPtr;

ComPtr<ID3D11Texture2D> shared;
ComPtr<ID3D11Device> producer;
D3D11_TEXTURE2D_DESC descriptor{};
std::uint64_t handle = 0;

// The surface keeps whatever depth format the client chose; a consumer that
// wants a sampleable view makes its own on its own device.
bool create_surface(ID3D11Device *device, const D3D11_TEXTURE2D_DESC &source)
{
   D3D11_TEXTURE2D_DESC description = source;
   description.Usage = D3D11_USAGE_DEFAULT;
   description.BindFlags = 0;
   description.CPUAccessFlags = 0;
   description.MiscFlags = D3D11_RESOURCE_MISC_SHARED;
   description.ArraySize = 1;
   description.MipLevels = 1;
   ComPtr<ID3D11Texture2D> created;
   if (FAILED(device->CreateTexture2D(&description, nullptr, created.GetAddressOf()))) return false;
   ComPtr<IDXGIResource> resource;
   if (FAILED(created.As(&resource))) return false;
   HANDLE token = nullptr;
   if (FAILED(resource->GetSharedHandle(&token)) || token == nullptr) return false;
   shared = created;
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

   context->CopyResource(shared.Get(), depth);
   publisher_shared_depth(handle, source.Width, source.Height,
      static_cast<std::uint32_t>(source.Format), frame);
   return true;
}

void shared_depth_release()
{
   shared.Reset();
   producer.Reset();
   handle = 0;
}

}
