#include "MSProxyDepth.h"

#include <dxgi.h>
#include <wrl/client.h>

#include <cstring>
#include <cwchar>

namespace prismshade::windows {
namespace {

using Microsoft::WRL::ComPtr;

// The record page, then the frame.
constexpr SIZE_T kSectionBytes = ProxyDepthPayloadOffset + ProxyDepthPayloadBytes;

HANDLE gProducerSection = nullptr;
ProxyDepthRecord *gProducerView = nullptr;
HANDLE gReaderSection = nullptr;
const ProxyDepthRecord *gReaderView = nullptr;

ComPtr<ID3D11Texture2D> gStaging;
// The resolve target is rebuilt only when the shape changes.  Creating one
// per take put sixty 8 MB surfaces a second on the client's device, which is
// the kind of churn that ends a session by itself.
ComPtr<ID3D11Texture2D> gResolve;
ComPtr<ID3D11Device> gResolveDevice;
D3D11_TEXTURE2D_DESC gResolveDesc{};
ComPtr<ID3D11Device> gStagingDevice;
D3D11_TEXTURE2D_DESC gStagingDesc{};
std::uint64_t gHandle = 0;

bool ensure_section(std::uint32_t pid)
{
   if (gProducerView != nullptr) return true;
   if (pid == 0) return false;
   wchar_t name[96]{};
   proxy_depth_section_name(pid, name);
   gProducerSection = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE,
      0, static_cast<DWORD>(kSectionBytes), name);
   if (gProducerSection == nullptr) return false;
   gProducerView = static_cast<ProxyDepthRecord *>(
      MapViewOfFile(gProducerSection, FILE_MAP_WRITE, 0, 0, kSectionBytes));
   if (gProducerView == nullptr) {
      CloseHandle(gProducerSection);
      gProducerSection = nullptr;
      return false;
   }
   *gProducerView = ProxyDepthRecord{};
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

std::uint32_t gExpectWidth = 0;
std::uint32_t gExpectHeight = 0;

void proxy_depth_expect(std::uint32_t width, std::uint32_t height)
{
   gExpectWidth = width;
   gExpectHeight = height;
}


bool proxy_depth_capture(ID3D11Device *device, ID3D11DeviceContext *context,
   ID3D11Texture2D *depth, std::uint64_t frame)
{
   if (!device || !context || !depth) return false;
   D3D11_TEXTURE2D_DESC source{};
   depth->GetDesc(&source);
   if (source.Width == 0 || source.Height == 0 || source.Width > 4096 || source.Height > 4096) return false;
   // Exact swap chain size only.  The game clears 512 and 1024 shadow cascades
   // through this same entry; 1024 passes a flat floor and publishes a cascade as
   // depth, which is the shape captured in the 17:35 run (0x04000400).
   if (gExpectWidth != 0 && (source.Width != gExpectWidth || source.Height != gExpectHeight)) {
      gCaptureStage = 13;
      return false;
   }

   // The clear hands over whatever is bound, and the game clears several small
   // cascades before it clears the main target.  A take below the window's own
   // resolution is a cascade or a bloom chain, never the scene depth, and
   // publishing one would put a shadow map on the wire and call it depth.
   if (source.Width < 1024) return false;
   // Four-byte single-channel depth only: the frame travels as R32 floats, and a
   // packed format would arrive as half a frame or as garbage.
   if (source.Format != DXGI_FORMAT_D32_FLOAT && source.Format != DXGI_FORMAT_R32_TYPELESS
      && source.Format != DXGI_FORMAT_R32_FLOAT) {
      gCaptureStage = 8;
      return false;
   }
   // The client binds its main depth as multisampled: 1920x1080 with
   // SampleDesc.Count != 1 is what the trace called capture-shape and the gate
   // refused, which is why the right client version captured nothing.  Resolve it
   // into one single-sample surface on the client device, then stage that.
   ID3D11Texture2D *surface = depth;
   ComPtr<ID3D11Texture2D> resolved;
   if (source.SampleDesc.Count != 1 || source.ArraySize != 1) {
      D3D11_TEXTURE2D_DESC single = source;
      single.SampleDesc.Count = 1;
      single.SampleDesc.Quality = 0;
      single.ArraySize = 1;
      single.MipLevels = 1;
      single.Usage = D3D11_USAGE_DEFAULT;
      single.BindFlags = 0;
      single.CPUAccessFlags = 0;
      single.MiscFlags = 0;
      if (single.Format == DXGI_FORMAT_D32_FLOAT) single.Format = DXGI_FORMAT_R32_FLOAT;
      gCaptureStage = 12;
      const bool reuse = gResolve != nullptr && gResolveDevice.Get() == device
         && gResolveDesc.Width == single.Width && gResolveDesc.Height == single.Height
         && gResolveDesc.Format == single.Format;
      if (!reuse) {
         resolved.Reset();
         if (FAILED(device->CreateTexture2D(&single, nullptr, resolved.GetAddressOf()))) return false;
         gResolve = resolved;
         gResolveDevice = device;
         gResolveDesc = single;
      }
      // ResolveSubresource needs a typeless or matching format pair; D32 resolves
      // to R32_FLOAT on every D3D11 driver this client runs on.
      context->ResolveSubresource(gResolve.Get(), 0, depth, 0, gResolveDesc.Format);
      surface = gResolve.Get();
   }

   const std::size_t rowBytes = static_cast<std::size_t>(source.Width) * 4U;
   const std::size_t frameBytes = rowBytes * static_cast<std::size_t>(source.Height);
   if (frameBytes > ProxyDepthPayloadBytes) {
      gCaptureStage = 9;
      return false;
   }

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
      staging.SampleDesc.Count = 1;
      staging.SampleDesc.Quality = 0;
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
   context->CopyResource(gStaging.Get(), surface);
   D3D11_MAPPED_SUBRESOURCE mapped{};
   gCaptureStage = 7;
   if (FAILED(context->Map(gStaging.Get(), 0, D3D11_MAP_READ, 0, &mapped))) return false;
   if (!ensure_section(static_cast<std::uint32_t>(GetCurrentProcessId()))) {
      context->Unmap(gStaging.Get(), 0);
      gCaptureStage = 10;
      return false;
   }

   // The bytes go into the section inside the odd sequence, so a reader either
   // copies a whole frame or sees the sequence move and skips it.
   InterlockedIncrement64(reinterpret_cast<volatile LONG64 *>(&gProducerView->sequence));
   auto *target = reinterpret_cast<std::uint8_t *>(gProducerView) + ProxyDepthPayloadOffset;
   const auto *bytes = static_cast<const std::uint8_t *>(mapped.pData);
   for (UINT row = 0; row < source.Height; ++row) {
      std::memcpy(target + static_cast<std::size_t>(row) * rowBytes,
         bytes + static_cast<std::size_t>(row) * mapped.RowPitch, rowBytes);
   }
   context->Unmap(gStaging.Get(), 0);
   gCaptureStage = 5;

   gProducerView->handle = 1;
   gProducerView->frame = frame;
   gProducerView->writtenMilliseconds = GetTickCount64();
   gProducerView->width = source.Width;
   gProducerView->height = source.Height;
   gProducerView->format = static_cast<std::uint32_t>(source.Format);
   gProducerView->pid = GetCurrentProcessId();
   gProducerView->rowBytes = static_cast<std::uint32_t>(rowBytes);
   gProducerView->payloadBytes = static_cast<std::uint32_t>(frameBytes);
   InterlockedIncrement64(reinterpret_cast<volatile LONG64 *>(&gProducerView->sequence));
   gHandle = 1;
   return true;
}

// One staging read of the captured surface, written as a raw frame: a small header
// then the rows.  It exists so a depth frame can be looked at instead of described.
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
   gStaging.Reset();
   gStagingDevice.Reset();
   gStagingDesc = {};
   gResolve.Reset();
   gResolveDevice.Reset();
   gResolveDesc = {};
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
   copy.rowBytes = gReaderView->rowBytes;
   copy.payloadBytes = gReaderView->payloadBytes;
   const std::uint64_t after = gReaderView->sequence;
   if (before != after) return false;
   if (copy.handle == 0 || copy.width == 0 || copy.height == 0) return false;
   copy.sequence = after;
   record = copy;
   return true;
}

bool proxy_depth_copy(std::vector<float> &pixels)
{
   if (gReaderView == nullptr) return false;
   const std::uint64_t before = gReaderView->sequence;
   if (before == 0 || (before & 1) != 0) return false;
   const std::uint32_t width = gReaderView->width;
   const std::uint32_t height = gReaderView->height;
   const std::uint32_t payload = gReaderView->payloadBytes;
   if (width == 0 || height == 0) return false;
   if (payload == 0 || payload > ProxyDepthPayloadBytes) return false;
   if (static_cast<std::uint64_t>(payload) != static_cast<std::uint64_t>(width) * height * 4U) return false;
   const auto *source = reinterpret_cast<const std::uint8_t *>(gReaderView) + ProxyDepthPayloadOffset;
   pixels.resize(static_cast<std::size_t>(width) * height);
   std::memcpy(pixels.data(), source, payload);
   const std::uint64_t after = gReaderView->sequence;
   if (before != after) return false;
   return true;
}

}
