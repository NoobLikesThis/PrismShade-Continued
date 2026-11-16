#include "MSProxyDepth.h"

#include <dxgi.h>
#include <wrl/client.h>

#include <cwchar>

namespace prismshade::windows {
namespace {

using Microsoft::WRL::ComPtr;

// One page is plenty: the record is a cache line and the reader maps it once.
constexpr DWORD kSectionBytes = 4096;

HANDLE gProducerSection = nullptr;
ProxyDepthRecord *gProducerView = nullptr;
HANDLE gReaderSection = nullptr;
const ProxyDepthRecord *gReaderView = nullptr;

ComPtr<ID3D11Texture2D> gShared;
ComPtr<ID3D11Device> gProducerDevice;
ComPtr<ID3D11Texture2D> gStaging;
ComPtr<ID3D11Device> gStagingDevice;
D3D11_TEXTURE2D_DESC gStagingDesc{};
D3D11_TEXTURE2D_DESC gSharedDescriptor{};
std::uint64_t gHandle = 0;

bool create_surface(ID3D11Device *device, const D3D11_TEXTURE2D_DESC &source)
{
   D3D11_TEXTURE2D_DESC description = source;
   description.Usage = D3D11_USAGE_DEFAULT;
   description.BindFlags = 0;
   description.CPUAccessFlags = 0;
   // Legacy shared handles: the consumer opens this with OpenSharedResource,
   // which is the call the overlay's adopt path already makes.
   description.MiscFlags = D3D11_RESOURCE_MISC_SHARED;
   description.ArraySize = 1;
   description.MipLevels = 1;
   ComPtr<ID3D11Texture2D> created;
   if (FAILED(device->CreateTexture2D(&description, nullptr, created.GetAddressOf()))) return false;
   ComPtr<IDXGIResource> resource;
   if (FAILED(created.As(&resource))) return false;
   HANDLE token = nullptr;
   if (FAILED(resource->GetSharedHandle(&token)) || token == nullptr) return false;
   gShared = created;
   gProducerDevice = device;
   gSharedDescriptor = description;
   gHandle = static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(token));
   return true;
}

bool publish(const ProxyDepthRecord &record)
{
   if (record.pid == 0 || gHandle == 0) return false;
   if (gProducerSection == nullptr) {
      wchar_t name[96]{};
      proxy_depth_section_name(record.pid, name);
      gProducerSection = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE,
         0, kSectionBytes, name);
      if (gProducerSection == nullptr) return false;
      gProducerView = static_cast<ProxyDepthRecord *>(
         MapViewOfFile(gProducerSection, FILE_MAP_WRITE, 0, 0, kSectionBytes));
      if (gProducerView == nullptr) {
         CloseHandle(gProducerSection);
         gProducerSection = nullptr;
         return false;
      }
      *gProducerView = ProxyDepthRecord{};
   }

   // Odd sequence while writing: a reader that sees an odd value, or a
   // different value on both sides of its copy, discards what it read.
   InterlockedIncrement64(reinterpret_cast<volatile LONG64 *>(&gProducerView->sequence));
   gProducerView->handle = record.handle;
   gProducerView->frame = record.frame;
   gProducerView->writtenMilliseconds = record.writtenMilliseconds;
   gProducerView->width = record.width;
   gProducerView->height = record.height;
   gProducerView->format = record.format;
   gProducerView->pid = record.pid;
   InterlockedIncrement64(reinterpret_cast<volatile LONG64 *>(&gProducerView->sequence));
   return true;
}

}

void proxy_depth_section_name(std::uint32_t pid, wchar_t (&name)[96])
{
   // Local\ so the section lives only as long as this logon session and a
   // different user's client can never collide with this one.
#ifdef _MSC_VER
   swprintf_s(name, L"Local\\PrismShadeProxyDepth-%lu", static_cast<unsigned long>(pid));
#else
   swprintf(name, 96, L"Local\\PrismShadeProxyDepth-%lu", static_cast<unsigned long>(pid));
#endif
}

// Written by the render thread just before each risky call and read by the
// producer's watchdog: when the render thread hangs, the last value names the call.
volatile LONG gCaptureStage = 0;

bool proxy_depth_capture(ID3D11Device *device, ID3D11DeviceContext *context,
   ID3D11Texture2D *depth, std::uint64_t frame)
{
   if (!device || !context || !depth) return false;
   D3D11_TEXTURE2D_DESC source{};
   depth->GetDesc(&source);
   if (source.Width == 0 || source.Height == 0 || source.Width > 4096 || source.Height > 4096) return false;
   if (source.SampleDesc.Count != 1 || source.ArraySize != 1) return false;

   // CPU take.  A shared texture created on the client's own device outlives the
   // window that made it, and every session that left one behind ended shortly
   // after.  A staging surface is ours, it is released as soon as the bytes are
   // read, and the frame travels through the section instead of the GPU.
   const bool usable = gStaging != nullptr && gStagingDevice.Get() == device
      && gStagingDesc.Width == source.Width && gStagingDesc.Height == source.Height
      && gStagingDesc.Format == source.Format;
   if (!usable) {
      D3D11_TEXTURE2D_DESC staging = source;
      staging.Usage = D3D11_USAGE_STAGING;
      staging.BindFlags = 0;
      staging.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
      staging.MiscFlags = 0;
      staging.ArraySize = 1;
      staging.MipLevels = 1;
      ComPtr<ID3D11Texture2D> created;
      gCaptureStage = 6;
      if (FAILED(device->CreateTexture2D(&staging, nullptr, created.GetAddressOf()))) {
         gCaptureStage = 3;
         return false;
      }
      gStaging = created;
      gStagingDevice = device;
      gStagingDesc = staging;
   }

   gCaptureStage = 4;
   context->CopyResource(gStaging.Get(), depth);
   D3D11_MAPPED_SUBRESOURCE mapped{};
   gCaptureStage = 7;
   if (FAILED(context->Map(gStaging.Get(), 0, D3D11_MAP_READ, 0, &mapped))) return false;
   std::uint64_t sum = 0;
   const auto *bytes = static_cast<const unsigned char *>(mapped.pData);
   const std::size_t takeRows = source.Height < 64 ? source.Height : 64;
   const std::size_t takeBytes = static_cast<std::size_t>(takeRows) * mapped.RowPitch;
   for (std::size_t i = 0; i < takeBytes; i += 64) sum += bytes[i];
   context->Unmap(gStaging.Get(), 0);
   gCaptureStage = 5;

   ProxyDepthRecord record{};
   // handle carries a marker, not a GPU handle: the frame is bytes in the section,
   // and the checksum lets a reader tell one take from another.
   record.handle = 1;
   record.frame = frame ^ sum ^ (static_cast<std::uint64_t>(source.Width) << 32);
   record.writtenMilliseconds = GetTickCount64();
   record.width = source.Width;
   record.height = source.Height;
   record.format = static_cast<std::uint32_t>(source.Format);
   record.pid = GetCurrentProcessId();
   return publish(record);
}

// One staging read of the captured surface, written as a raw frame: a small header
// then the rows.  The overlay keeps running off the shared handle; this exists so a
// depth frame can be looked at instead of described.
bool proxy_depth_snapshot(ID3D11DeviceContext *context, ID3D11Texture2D *depth,
   const wchar_t *path)
{
   if (context == nullptr || depth == nullptr || path == nullptr) return false;
   D3D11_TEXTURE2D_DESC desc{};
   depth->GetDesc(&desc);
   D3D11_TEXTURE2D_DESC staging = desc;
   staging.Usage = D3D11_USAGE_STAGING;
   staging.BindFlags = 0;
   staging.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
   staging.MiscFlags = 0;
   ID3D11Device *device = nullptr;
   context->GetDevice(&device);
   if (device == nullptr) return false;
   ComPtr<ID3D11Texture2D> copy;
   const HRESULT created = device->CreateTexture2D(&staging, nullptr, copy.GetAddressOf());
   device->Release();
   if (FAILED(created)) return false;
   context->CopyResource(copy.Get(), depth);
   D3D11_MAPPED_SUBRESOURCE mapped{};
   if (FAILED(context->Map(copy.Get(), 0, D3D11_MAP_READ, 0, &mapped))) return false;
   HANDLE file = CreateFileW(path, GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
      FILE_ATTRIBUTE_NORMAL, nullptr);
   bool ok = file != INVALID_HANDLE_VALUE;
   if (ok) {
      DWORD written = 0;
      const std::uint32_t header[3] = { desc.Width, desc.Height,
         static_cast<std::uint32_t>(desc.Format) };
      ok = WriteFile(file, header, sizeof(header), &written, nullptr) != 0;
      const std::uint32_t rowBytes = desc.Width * (desc.Format == DXGI_FORMAT_R32G8X24_TYPELESS
         || desc.Format == DXGI_FORMAT_D32_FLOAT_S8X24_UINT ? 8u : 4u);
      for (UINT y = 0; ok && y < desc.Height; ++y) {
         const auto *row = static_cast<const unsigned char *>(mapped.pData)
            + static_cast<std::size_t>(y) * mapped.RowPitch;
         ok = WriteFile(file, row, rowBytes, &written, nullptr) != 0;
      }
      CloseHandle(file);
   }
   context->Unmap(copy.Get(), 0);
   return ok;
}

bool proxy_depth_open(std::uint32_t pid)
{
   if (gReaderView != nullptr) return true;
   if (pid == 0) return false;
   wchar_t name[96]{};
   proxy_depth_section_name(pid, name);
   gReaderSection = OpenFileMappingW(FILE_MAP_READ, FALSE, name);
   if (gReaderSection == nullptr) return false;
   gReaderView = static_cast<const ProxyDepthRecord *>(
      MapViewOfFile(gReaderSection, FILE_MAP_READ, 0, 0, kSectionBytes));
   if (gReaderView == nullptr) {
      CloseHandle(gReaderSection);
      gReaderSection = nullptr;
      return false;
   }
   return true;
}

void proxy_depth_close()
{
   if (gReaderView != nullptr) {
      UnmapViewOfFile(gReaderView);
      gReaderView = nullptr;
   }
   if (gReaderSection != nullptr) {
      CloseHandle(gReaderSection);
      gReaderSection = nullptr;
   }
   if (gProducerView != nullptr) {
      UnmapViewOfFile(gProducerView);
      gProducerView = nullptr;
   }
   if (gProducerSection != nullptr) {
      CloseHandle(gProducerSection);
      gProducerSection = nullptr;
   }
   gShared.Reset();
   gProducerDevice.Reset();
   gHandle = 0;
}

std::uint64_t proxy_depth_handle()
{
   return gHandle;
}

bool proxy_depth_raw(std::uint64_t *sequence, std::uint64_t *handle,
   std::uint32_t *width, std::uint32_t *height)
{
   if (gReaderView == nullptr) return false;
   if (sequence) *sequence = gReaderView->sequence;
   if (handle) *handle = gReaderView->handle;
   if (width) *width = gReaderView->width;
   if (height) *height = gReaderView->height;
   return true;
}

bool proxy_depth_read(ProxyDepthRecord &record)
{
   if (gReaderView == nullptr) return false;
   const std::uint64_t before = gReaderView->sequence;
   if (before == 0 || (before & 1) != 0) return false;
   ProxyDepthRecord copy{};
   copy.handle = gReaderView->handle;
   copy.frame = gReaderView->frame;
   copy.writtenMilliseconds = gReaderView->writtenMilliseconds;
   copy.width = gReaderView->width;
   copy.height = gReaderView->height;
   copy.format = gReaderView->format;
   copy.pid = gReaderView->pid;
   const std::uint64_t after = gReaderView->sequence;
   if (before != after) return false;
   if (copy.handle == 0 || copy.width == 0 || copy.height == 0) return false;
   copy.sequence = after;
   record = copy;
   return true;
}

}
