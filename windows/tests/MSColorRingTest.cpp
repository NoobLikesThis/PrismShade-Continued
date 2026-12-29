// Offline host-owned colour ring control.
//
// Two real D3D11 devices in one process: OverlayRender owns the named page and
// three shared keyed-mutex textures; RingClient is a depth-free fixture that
// follows the request/layout/publish protocol in MSDepthStub.cpp.

#include "../bridge/MSColourRingProtocol.h"
#include "../bridge/MSRingLayout.h"
#include "../overlay/MSOverlayRender.h"

#include <d3d11.h>
#include <dxgi.h>
#include <windows.h>
#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <exception>
#include <functional>
#include <future>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

namespace prismshade::windows {

struct ColorRingTestAccess {
   static void attach_device(OverlayRender &renderer, ID3D11Device *device)
   {
      renderer.device_ = device;
   }

   static bool service(OverlayRender &renderer)
   {
      return renderer.service_color_ring();
   }

   static bool acquire(OverlayRender &renderer)
   {
      return renderer.acquire_ring_color();
   }

   static void release(OverlayRender &renderer)
   {
      renderer.release_ring_color();
   }

   static psring::Record *record(OverlayRender &renderer)
   {
      return renderer.ring_;
   }

   static ID3D11Texture2D *texture(OverlayRender &renderer, UINT slot)
   {
      return slot < psring::kSlots ? renderer.ringTexture_[slot].Get() : nullptr;
   }

   static int slot(OverlayRender &renderer)
   {
      return renderer.ringSlot_;
   }

   static void expire_publish(OverlayRender &renderer)
   {
      renderer.ringPublishedMilliseconds_ = GetTickCount64() - 251U;
   }

   static int held_slot(OverlayRender &renderer)
   {
      return renderer.ringHeld_;
   }

   static bool has_section(OverlayRender &renderer)
   {
      return renderer.ringSection_ != nullptr;
   }
};

} // namespace prismshade::windows

namespace {

using Microsoft::WRL::ComPtr;
using prismshade::windows::ColorRingTestAccess;
using prismshade::windows::OverlayRender;

constexpr DXGI_FORMAT kFormat = DXGI_FORMAT_R8G8B8A8_UNORM;
constexpr HRESULT kWaitTimeout = static_cast<HRESULT>(WAIT_TIMEOUT);

[[noreturn]] void fail_hr(const char *message, HRESULT result)
{
   char text[160]{};
   std::snprintf(text, sizeof(text), "%s hr=0x%08lX", message,
      static_cast<unsigned long>(result));
   throw std::runtime_error(text);
}

void require(bool value, const char *message)
{
   if (!value) throw std::runtime_error(message);
}

void require_hr(HRESULT result, const char *message)
{
   if (result != S_OK) fail_hr(message, result);
}

class UniqueHandle {
public:
   UniqueHandle() = default;
   explicit UniqueHandle(HANDLE value) : value_(value) {}
   ~UniqueHandle() { reset(); }

   UniqueHandle(const UniqueHandle &) = delete;
   UniqueHandle &operator=(const UniqueHandle &) = delete;

   HANDLE get() const { return value_; }
   explicit operator bool() const { return value_ != nullptr && value_ != INVALID_HANDLE_VALUE; }

   void reset(HANDLE value = nullptr)
   {
      if (value_ != nullptr && value_ != INVALID_HANDLE_VALUE) CloseHandle(value_);
      value_ = value;
   }

private:
   HANDLE value_ = nullptr;
};

class MappedView {
public:
   explicit MappedView(void *value) : value_(value) {}
   ~MappedView()
   {
      if (value_ != nullptr) UnmapViewOfFile(value_);
   }

   MappedView(const MappedView &) = delete;
   MappedView &operator=(const MappedView &) = delete;

   void *get() const { return value_; }

private:
   void *value_ = nullptr;
};

struct DevicePair {
   ComPtr<ID3D11Device> device;
   ComPtr<ID3D11DeviceContext> context;
};

DevicePair create_device(IDXGIAdapter1 *adapter)
{
   DevicePair result;
   require_hr(D3D11CreateDevice(adapter, D3D_DRIVER_TYPE_UNKNOWN, nullptr,
      D3D11_CREATE_DEVICE_BGRA_SUPPORT, nullptr, 0, D3D11_SDK_VERSION,
      result.device.GetAddressOf(), nullptr, result.context.GetAddressOf()),
      "D3D11 device creation failed");
   return result;
}

ComPtr<ID3D11Texture2D> create_source(ID3D11Device *device, UINT width, UINT height,
   std::uint32_t colour)
{
   D3D11_TEXTURE2D_DESC description{};
   description.Width = width;
   description.Height = height;
   description.MipLevels = 1;
   description.ArraySize = 1;
   description.Format = kFormat;
   description.SampleDesc.Count = 1;
   description.Usage = D3D11_USAGE_DEFAULT;
   description.BindFlags = D3D11_BIND_SHADER_RESOURCE;

   std::vector<std::uint32_t> pixels(static_cast<std::size_t>(width) * height, colour);
   D3D11_SUBRESOURCE_DATA initial{};
   initial.pSysMem = pixels.data();
   initial.SysMemPitch = width * 4U;

   ComPtr<ID3D11Texture2D> texture;
   require_hr(device->CreateTexture2D(&description, &initial, texture.GetAddressOf()),
      "Colour source texture creation failed");
   return texture;
}

std::vector<std::uint32_t> read_texture(ID3D11DeviceContext *context,
   ID3D11Texture2D *texture)
{
   require(texture != nullptr, "Readback texture is null");
   D3D11_TEXTURE2D_DESC description{};
   texture->GetDesc(&description);
   require(description.Format == kFormat, "Readback texture is not R8G8B8A8_UNORM");

   description.Usage = D3D11_USAGE_STAGING;
   description.BindFlags = 0;
   description.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
   description.MiscFlags = 0;
   ComPtr<ID3D11Device> device;
   context->GetDevice(device.GetAddressOf());
   require(device != nullptr, "Colour readback device query failed");
   ComPtr<ID3D11Texture2D> staging;
   require_hr(device->CreateTexture2D(&description, nullptr, staging.GetAddressOf()),
      "Colour staging texture creation failed");
   context->CopyResource(staging.Get(), texture);

   D3D11_MAPPED_SUBRESOURCE mapped{};
   require_hr(context->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &mapped),
      "Colour staging map failed");

   struct Unmap {
      ID3D11DeviceContext *context;
      ID3D11Texture2D *texture;
      ~Unmap() { context->Unmap(texture, 0); }
   } unmap{context, staging.Get()};
   (void)unmap;

   const std::size_t rowBytes = static_cast<std::size_t>(description.Width) * sizeof(std::uint32_t);
   require(mapped.RowPitch >= rowBytes, "Colour staging row pitch is too small");
   std::vector<std::uint32_t> pixels(static_cast<std::size_t>(description.Width)
      * description.Height);
   for (UINT y = 0; y < description.Height; ++y) {
      const auto *row = static_cast<const std::uint8_t *>(mapped.pData)
         + static_cast<std::size_t>(y) * mapped.RowPitch;
      std::memcpy(pixels.data() + static_cast<std::size_t>(y) * description.Width,
         row, rowBytes);
   }
   return pixels;
}

void require_solid(const std::vector<std::uint32_t> &pixels, UINT width, UINT height,
   std::uint32_t colour)
{
   require(pixels.size() == static_cast<std::size_t>(width) * height,
      "Colour readback has the wrong texel count");
   require(std::all_of(pixels.begin(), pixels.end(),
      [colour](std::uint32_t pixel) { return pixel == colour; }),
      "Colour readback does not match the published texel");
}

void require_shared_description(ID3D11Texture2D *texture, UINT width, UINT height)
{
   require(texture != nullptr, "Shared colour texture is null");
   D3D11_TEXTURE2D_DESC description{};
   texture->GetDesc(&description);
   require(description.Width == width && description.Height == height,
      "Shared colour texture has the wrong dimensions");
   require(description.Format == kFormat, "Shared colour texture has the wrong format");
   require(description.MipLevels == 1 && description.ArraySize == 1,
      "Shared colour texture has the wrong mip/array shape");
   require(description.SampleDesc.Count == 1 && description.SampleDesc.Quality == 0,
      "Shared colour texture has the wrong sample shape");
   require(description.Usage == D3D11_USAGE_DEFAULT,
      "Shared colour texture is not D3D11_USAGE_DEFAULT");
   require(description.BindFlags == D3D11_BIND_SHADER_RESOURCE,
      "Shared colour texture has the wrong bind flags");
   require(description.CPUAccessFlags == 0, "Shared colour texture has CPU access flags");
   require((description.MiscFlags & D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX) != 0,
      "Shared colour texture is missing SHARED_KEYEDMUTEX");
}

class JoinedThread {
public:
   explicit JoinedThread(std::thread thread) : thread_(std::move(thread)) {}
   ~JoinedThread() { if (thread_.joinable()) thread_.join(); }
   JoinedThread(const JoinedThread &) = delete;
   JoinedThread &operator=(const JoinedThread &) = delete;
   void join() { thread_.join(); }
private:
   std::thread thread_;
};

class RebuildSignal {
public:
   explicit RebuildSignal(std::promise<void> &signal) : signal_(signal) {}
   ~RebuildSignal()
   {
      try {
         signal_.set_value();
      } catch (const std::future_error &) {
      }
   }
   RebuildSignal(const RebuildSignal &) = delete;
   RebuildSignal &operator=(const RebuildSignal &) = delete;
private:
   std::promise<void> &signal_;
};

class HostLease {
public:
   explicit HostLease(OverlayRender &renderer)
      : renderer_(renderer), acquired_(ColorRingTestAccess::acquire(renderer_))
   {
   }

   ~HostLease()
   {
      if (acquired_) ColorRingTestAccess::release(renderer_);
   }

   HostLease(const HostLease &) = delete;
   HostLease &operator=(const HostLease &) = delete;

   explicit operator bool() const { return acquired_; }

private:
   OverlayRender &renderer_;
   bool acquired_ = false;
};

void write_request(psring::Record *record, UINT width, UINT height, DXGI_FORMAT format)
{
   record->requestSequence += 1;
   MemoryBarrier();
   record->requestWidth = width;
   record->requestHeight = height;
   record->requestFormat = static_cast<std::uint64_t>(format);
   record->requestVersion += 1;
   MemoryBarrier();
   record->requestSequence += 1;
}

void write_layout(psring::Record *record, UINT width, UINT height, DXGI_FORMAT format,
   const std::array<std::uint64_t, psring::kSlots> &handles)
{
   record->layoutSequence += 1;
   MemoryBarrier();
   record->layoutWidth = width;
   record->layoutHeight = height;
   record->layoutFormat = static_cast<std::uint64_t>(format);
   for (UINT slot = 0; slot < psring::kSlots; ++slot) {
      record->handle[slot] = handles[slot];
   }
   MemoryBarrier();
   record->layoutSequence += 1;
}

std::array<std::uint64_t, psring::kSlots> read_handles(const psring::Record *record)
{
   std::array<std::uint64_t, psring::kSlots> handles{};
   for (UINT slot = 0; slot < psring::kSlots; ++slot) handles[slot] = record->handle[slot];
   return handles;
}

void verify_named_page(DWORD process)
{
   wchar_t name[64]{};
   psring::section_name(process, name);
   UniqueHandle section(OpenFileMappingW(FILE_MAP_ALL_ACCESS, FALSE, name));
   require(static_cast<bool>(section), "Named colour-ring page is not openable");
   MappedView view(MapViewOfFile(section.get(), FILE_MAP_ALL_ACCESS, 0, 0,
      psring::kSectionBytes));
   require(view.get() != nullptr, "Named colour-ring page is not mappable");
   const auto *record = static_cast<const psring::Record *>(view.get());
   require(record->magic == psring::kMagic, "Named colour-ring page has the wrong magic");
   require(record->requestSequence == 0 && record->layoutSequence == 0
      && record->publishSequence == 0 && record->clientEntries == 0,
      "New colour-ring page is not zero-initialized");
   for (UINT slot = 0; slot < psring::kSlots; ++slot) {
      require(record->handle[slot] == 0, "New colour-ring page already has a handle");
   }
}

class RingClient {
public:
   RingClient(ID3D11Device *device, ID3D11DeviceContext *context, DWORD process)
      : device_(device), context_(context), process_(process)
   {
   }

   ~RingClient() { close(); }

   RingClient(const RingClient &) = delete;
   RingClient &operator=(const RingClient &) = delete;

   bool attach()
   {
      if (ring_ != nullptr) return true;
      wchar_t name[64]{};
      psring::section_name(process_, name);
      section_.reset(OpenFileMappingW(FILE_MAP_ALL_ACCESS, FALSE, name));
      if (!static_cast<bool>(section_)) return false;
      auto *view = MapViewOfFile(section_.get(), FILE_MAP_ALL_ACCESS, 0, 0,
         psring::kSectionBytes);
      if (view == nullptr) {
         section_.reset();
         return false;
      }
      auto *record = static_cast<psring::Record *>(view);
      if (record->magic != psring::kMagic) {
         UnmapViewOfFile(view);
         section_.reset();
         return false;
      }
      ring_ = record;
      return true;
   }

   void close()
   {
      close_layout();
      if (ring_ != nullptr) {
         UnmapViewOfFile(ring_);
         ring_ = nullptr;
      }
      section_.reset();
      layout_ = 0;
      failedLayout_ = 0;
      pendingWidth_ = 0;
      pendingHeight_ = 0;
      pendingFormat_ = DXGI_FORMAT_UNKNOWN;
      pendingSightings_ = 0;
   }

   psring::Record *record() const { return ring_; }
   bool attached() const { return ring_ != nullptr; }
   bool section_open() const { return static_cast<bool>(section_); }
   std::uint64_t layout() const { return layout_; }
   std::uint64_t failed_layout() const { return failedLayout_; }

   void set_copy_gate(std::function<void()> gate) { copyGate_ = std::move(gate); }

   ID3D11Texture2D *texture(UINT slot) const
   {
      return slot < psring::kSlots ? textures_[slot].Get() : nullptr;
   }

   IDXGIKeyedMutex *mutex(UINT slot) const
   {
      return slot < psring::kSlots ? mutexes_[slot].Get() : nullptr;
   }

   std::size_t texture_count() const
   {
      std::size_t count = 0;
      for (const auto &texture : textures_) {
         if (texture != nullptr) ++count;
      }
      return count;
   }

   std::size_t mutex_count() const
   {
      std::size_t count = 0;
      for (const auto &mutex : mutexes_) {
         if (mutex != nullptr) ++count;
      }
      return count;
   }

   bool publish(ID3D11Texture2D *source)
   {
      if (source == nullptr || context_ == nullptr) return false;
      if (ring_ == nullptr && !attach()) return false;
      ring_->clientEntries += 1;

      D3D11_TEXTURE2D_DESC sourceDescription{};
      source->GetDesc(&sourceDescription);
      if (sourceDescription.Width < 320 || sourceDescription.Width > 8192
         || sourceDescription.Height < 200 || sourceDescription.Height > 8192
         || sourceDescription.SampleDesc.Count != 1
         || sourceDescription.ArraySize != 1) {
         return false;
      }
      switch (sourceDescription.Format) {
      case DXGI_FORMAT_B8G8R8A8_UNORM:
      case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
      case DXGI_FORMAT_R8G8B8A8_UNORM:
      case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
         break;
      default:
         return false;
      }

      if (width_ != 0
         && (sourceDescription.Width != width_ || sourceDescription.Height != height_
            || sourceDescription.Format != format_)) {
         if (pendingWidth_ != sourceDescription.Width
            || pendingHeight_ != sourceDescription.Height
            || pendingFormat_ != sourceDescription.Format) {
            pendingWidth_ = sourceDescription.Width;
            pendingHeight_ = sourceDescription.Height;
            pendingFormat_ = sourceDescription.Format;
            pendingSightings_ = 0;
         }
         if (++pendingSightings_ < 3) return false;
      } else {
         pendingSightings_ = 0;
      }

      if (!request(sourceDescription.Width, sourceDescription.Height, sourceDescription.Format)
         || !open_layout()) {
         return false;
      }
      if (sourceDescription.Width != width_ || sourceDescription.Height != height_
         || sourceDescription.Format != format_) {
         return false;
      }

      const UINT slot = slot_;
      slot_ = (slot_ + 1U) % psring::kSlots;
      if (textures_[slot] == nullptr || mutexes_[slot] == nullptr) return false;
      require_hr(mutexes_[slot]->AcquireSync(0, 2), "Client key acquire failed");
      if (copyGate_) copyGate_();
      context_->CopyResource(textures_[slot].Get(), source);
      context_->Flush();
      require_hr(mutexes_[slot]->ReleaseSync(0), "Client key release failed");

      ring_->publishSequence += 1;
      MemoryBarrier();
      ring_->publishSlot = slot;
      ring_->publishFrame = ++frame_;
      ring_->publishMilliseconds = GetTickCount64();
      ring_->publishLayout = layout_;
      MemoryBarrier();
      ring_->publishSequence += 1;
      return true;
   }

private:
   void close_layout()
   {
      for (auto &texture : textures_) texture.Reset();
      for (auto &mutex : mutexes_) mutex.Reset();
      layout_ = 0;
      width_ = 0;
      height_ = 0;
      format_ = DXGI_FORMAT_UNKNOWN;
      slot_ = 0;
   }

   bool request(UINT width, UINT height, DXGI_FORMAT format)
   {
      if (ring_ == nullptr || width == 0 || height == 0) return false;
      const std::uint64_t sequence = ring_->requestSequence;
      if ((sequence & 1U) == 0 && sequence != 0
         && ring_->requestWidth == width && ring_->requestHeight == height
         && ring_->requestFormat == static_cast<std::uint64_t>(format)) {
         return true;
      }
      write_request(ring_, width, height, format);
      return true;
   }

   bool open_layout()
   {
      if (ring_ == nullptr) return false;
      const std::uint64_t sequence = ring_->layoutSequence;
      if ((sequence & 1U) != 0) return false;
      if (sequence == 0 || sequence == layout_) return layout_ != 0;

      const UINT width = static_cast<UINT>(ring_->layoutWidth);
      const UINT height = static_cast<UINT>(ring_->layoutHeight);
      const DXGI_FORMAT format = static_cast<DXGI_FORMAT>(ring_->layoutFormat);
      const auto handles = read_handles(ring_);
      if (ring_->layoutSequence != sequence || device_ == nullptr) return false;
      if (failedLayout_ == sequence) return false;

      close_layout();
      for (UINT slot = 0; slot < psring::kSlots; ++slot) {
         if (handles[slot] == 0) {
            close_layout();
            failedLayout_ = sequence;
            return false;
         }
         ID3D11Texture2D *texture = nullptr;
         const HRESULT opened = device_->OpenSharedResource(
            reinterpret_cast<HANDLE>(static_cast<std::uintptr_t>(handles[slot])),
            __uuidof(ID3D11Texture2D), reinterpret_cast<void **>(&texture));
         if (opened != S_OK || texture == nullptr) {
            if (texture != nullptr) texture->Release();
            close_layout();
            failedLayout_ = sequence;
            return false;
         }
         IDXGIKeyedMutex *mutex = nullptr;
         const HRESULT queried = texture->QueryInterface(__uuidof(IDXGIKeyedMutex),
            reinterpret_cast<void **>(&mutex));
         if (queried != S_OK || mutex == nullptr) {
            texture->Release();
            close_layout();
            failedLayout_ = sequence;
            return false;
         }
         textures_[slot].Attach(texture);
         mutexes_[slot].Attach(mutex);
      }
      width_ = width;
      height_ = height;
      format_ = format;
      layout_ = sequence;
      return true;
   }

   ID3D11Device *device_ = nullptr;
   ID3D11DeviceContext *context_ = nullptr;
   DWORD process_ = 0;
   UniqueHandle section_;
   psring::Record *ring_ = nullptr;
   std::array<ComPtr<ID3D11Texture2D>, psring::kSlots> textures_{};
   std::array<ComPtr<IDXGIKeyedMutex>, psring::kSlots> mutexes_{};
   std::uint64_t layout_ = 0;
   std::uint64_t failedLayout_ = 0;
   UINT width_ = 0;
   UINT height_ = 0;
   DXGI_FORMAT format_ = DXGI_FORMAT_UNKNOWN;
   UINT slot_ = 0;
   UINT pendingWidth_ = 0;
   UINT pendingHeight_ = 0;
   DXGI_FORMAT pendingFormat_ = DXGI_FORMAT_UNKNOWN;
   unsigned pendingSightings_ = 0;
   std::uint64_t frame_ = 0;
   std::function<void()> copyGate_;
};

void require_buffer_index_controls()
{
   UINT index = 99;
   require(psring::presented_buffer_index(DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL, 2, 0, index)
      && index == 1, "Flip-sequential did not select the preceding wrap buffer");
   require(psring::presented_buffer_index(DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL, 3, 2, index)
      && index == 1, "Flip-sequential did not select the preceding linear buffer");
   require(!psring::presented_buffer_index(DXGI_SWAP_EFFECT_FLIP_DISCARD, 2, 0, index),
      "Flip-discard must not claim an addressable completed buffer");
   require(!psring::presented_buffer_index(DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL, 1, 0, index),
      "A single-buffer flip chain must be rejected");
   require(!psring::presented_buffer_index(DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL, 2, 2, index),
      "An out-of-range current buffer must be rejected");
   require(psring::completed_present(S_OK, 0), "A real S_OK Present must complete a frame");
   require(!psring::completed_present(S_OK, DXGI_PRESENT_TEST),
      "DXGI_PRESENT_TEST must not create a completed-frame edge");
   require(!psring::completed_present(DXGI_STATUS_OCCLUDED, 0),
      "An occluded Present must not create a completed-frame edge");
   std::puts("COLOR RING flip-model buffer selection controls passed");
}

void run_color_ring_test()
{
   ComPtr<IDXGIFactory1> factory;
   require_hr(CreateDXGIFactory1(__uuidof(IDXGIFactory1),
      reinterpret_cast<void **>(factory.GetAddressOf())), "DXGI factory creation failed");
   ComPtr<IDXGIAdapter1> adapter;
   require_hr(factory->EnumAdapters1(0, adapter.GetAddressOf()),
      "No hardware DXGI adapter is available");

   DevicePair hostDevice = create_device(adapter.Get());
   DevicePair clientDevice = create_device(adapter.Get());
   const DWORD process = GetCurrentProcessId();

   {
      OverlayRender host;
      ColorRingTestAccess::attach_device(host, hostDevice.device.Get());
      require(host.start_color_ring(process), "Host colour-ring page creation failed");
      verify_named_page(process);

      {
         OverlayRender duplicate;
         ColorRingTestAccess::attach_device(duplicate, hostDevice.device.Get());
         require(!duplicate.start_color_ring(process),
            "A second host must refuse the existing colour-ring page");
         require(duplicate.ring_error() == static_cast<long>(ERROR_ALREADY_EXISTS),
            "Duplicate colour-ring page did not report ERROR_ALREADY_EXISTS");
         require(ColorRingTestAccess::record(duplicate) == nullptr
            && !ColorRingTestAccess::has_section(duplicate),
            "Duplicate colour-ring start leaked a view or section handle");
      }

      RingClient client(clientDevice.device.Get(), clientDevice.context.Get(), process);
      require(client.attach(), "Synthetic client could not open the named colour-ring page");
      require(client.record()->magic == psring::kMagic,
         "Synthetic client mapped a page with the wrong magic");

      auto source0 = create_source(clientDevice.device.Get(), 640, 360, 0xFF112233U);
      auto source1 = create_source(clientDevice.device.Get(), 640, 360, 0xFF445566U);
      auto source2 = create_source(clientDevice.device.Get(), 640, 360, 0xFF778899U);
      const std::array<ID3D11Texture2D *, psring::kSlots> sources{
         source0.Get(), source1.Get(), source2.Get()};
      const std::array<std::uint32_t, psring::kSlots> colours{
         0xFF112233U, 0xFF445566U, 0xFF778899U};

      require(!client.publish(source0.Get()),
         "The first publish must request a layout before it can copy");
      require(client.record()->clientEntries == 1,
         "The first client entry was not counted");
      require((client.record()->requestSequence & 1U) == 0
         && client.record()->requestSequence == 2,
         "The initial request sequence is not a complete even phase");
      require(client.record()->requestWidth == 640 && client.record()->requestHeight == 360
         && client.record()->requestFormat == static_cast<std::uint64_t>(kFormat)
         && client.record()->requestVersion == 1,
         "The initial colour request has the wrong shape or version");

      (void)ColorRingTestAccess::service(host);
      require(host.ring_requests() == 1 && host.ring_layouts() == 1,
         "The host did not service exactly one request and layout");
      require(host.ring_width() == 640 && host.ring_height() == 360,
         "The host layout has the wrong dimensions");
      require(client.record()->layoutSequence == 2
         && (client.record()->layoutSequence & 1U) == 0,
         "The initial layout sequence is not a complete even phase");
      require(client.record()->layoutWidth == 640 && client.record()->layoutHeight == 360
         && client.record()->layoutFormat == static_cast<std::uint64_t>(kFormat),
         "The initial layout has the wrong shape or format");

      const auto originalHandles = read_handles(client.record());
      require(originalHandles[0] != 0 && originalHandles[1] != 0 && originalHandles[2] != 0,
         "The host did not publish three shared handles");
      require(originalHandles[0] != originalHandles[1]
         && originalHandles[0] != originalHandles[2]
         && originalHandles[1] != originalHandles[2],
         "The host reused a shared handle for two ring slots");

      for (UINT slot = 0; slot < psring::kSlots; ++slot) {
         const std::uint64_t before = GetTickCount64();
         require(client.publish(sources[slot]), "A ring slot publish failed");
         const std::uint64_t after = GetTickCount64();
         require(client.record()->publishSequence == static_cast<std::uint64_t>(slot + 1U) * 2U
            && (client.record()->publishSequence & 1U) == 0,
            "A slot publish sequence is not a complete even phase");
         require(client.record()->publishSlot == slot,
            "The client published the wrong slot");
         require(client.record()->publishFrame == static_cast<std::uint64_t>(slot + 1U),
            "The client publish frame counter is wrong");
         require(client.record()->publishMilliseconds >= before
            && client.record()->publishMilliseconds <= after,
            "The client publish timestamp is outside the publish call");

         {
            HostLease lease(host);
            require(static_cast<bool>(lease), "The host could not acquire a published slot");
            require(host.last_result() == S_OK,
               "A successful host key acquire did not return exactly S_OK");
            require(host.color_ring_live(), "The host did not mark the ring colour live");
            require(ColorRingTestAccess::slot(host) == static_cast<int>(slot)
               && ColorRingTestAccess::held_slot(host) == static_cast<int>(slot),
               "The host acquired the wrong slot");
            require(client.mutex(slot) != nullptr, "The client slot has no keyed mutex");
            require(client.mutex(slot)->AcquireSync(0, 2) == kWaitTimeout,
               "The client key acquire must time out exactly while the host holds the key");
            const auto pixels = read_texture(hostDevice.context.Get(),
               ColorRingTestAccess::texture(host, slot));
            require_solid(pixels, 640, 360, colours[slot]);
         }

         require(client.mutex(slot)->AcquireSync(0, 0) == S_OK,
            "The client key acquire after host release must return exactly S_OK");
         require(client.mutex(slot)->ReleaseSync(0) == S_OK,
            "The client key release must return exactly S_OK");
      }

      require(client.record()->clientEntries == 4,
         "The initial request plus three publishes must produce four client entries");
      require(host.ring_client_entries() == 4,
         "The host did not observe all four client entries");
      for (UINT slot = 0; slot < psring::kSlots; ++slot) {
         require_shared_description(client.texture(slot), 640, 360);
      }
      std::puts("COLOR RING handshake, layout and three-slot readbacks passed");

      require(client.mutex(2)->AcquireSync(0, 0) == S_OK,
         "The client could not hold the newest slot for the timeout control");
      {
         HostLease lease(host);
         require(!static_cast<bool>(lease),
            "The host key acquire must fail while the client owns the key");
         require(host.last_result() == kWaitTimeout,
            "A contended host key acquire must return exactly WAIT_TIMEOUT");
         require(!host.color_ring_live() && ColorRingTestAccess::held_slot(host) == -1,
            "A timed-out host acquire left live or held state behind");
      }
      require(client.mutex(2)->ReleaseSync(0) == S_OK,
         "The client could not release the timeout-control key");
      {
         HostLease lease(host);
         require(static_cast<bool>(lease) && host.last_result() == S_OK,
            "The host did not recover with exactly S_OK after the key was released");
      }

      ColorRingTestAccess::expire_publish(host);
      {
         HostLease lease(host);
         require(!static_cast<bool>(lease), "A stale publish must not be acquired");
         require(ColorRingTestAccess::slot(host) == -1
            && ColorRingTestAccess::held_slot(host) == -1 && !host.color_ring_live(),
            "A stale publish left a selectable or held slot behind");
      }
      require(client.publish(source0.Get()), "A fresh publish after stale timeout failed");
      {
         HostLease lease(host);
         require(static_cast<bool>(lease) && host.last_result() == S_OK,
            "A fresh publish after stale timeout was not accepted with S_OK");
         const auto pixels = read_texture(hostDevice.context.Get(),
            ColorRingTestAccess::texture(host, 0));
         require_solid(pixels, 640, 360, colours[0]);
      }
      std::puts("COLOR RING exact key timeout, stale timeout and recovery passed");

      auto resizedSource = create_source(clientDevice.device.Get(), 800, 600, 0xFFABCDEFU);
      require(!client.publish(resizedSource.Get()),
         "The first new-size sight must wait for three consistent sightings");
      require(!client.publish(resizedSource.Get()),
         "The second new-size sight must wait for three consistent sightings");
      require(!client.publish(resizedSource.Get()),
         "The third new-size sight may request, but cannot copy the old layout");

      (void)ColorRingTestAccess::service(host);
      require(host.ring_requests() == 2 && host.ring_layouts() == 2,
         "The resize did not produce exactly one new request and layout");
      require(host.ring_width() == 800 && host.ring_height() == 600,
         "The resize layout has the wrong dimensions");
      require(client.record()->layoutSequence == 4
         && (client.record()->layoutSequence & 1U) == 0,
         "The resize layout sequence is not a complete even phase");
      const auto resizedHandles = read_handles(client.record());
      auto overlapSource = create_source(clientDevice.device.Get(), 960, 540, 0xFF102030U);
      std::array<std::uint64_t, psring::kSlots> overlapHandles{};
      for (UINT slot = 0; slot < psring::kSlots; ++slot) {
         require(resizedHandles[slot] != 0 && resizedHandles[slot] != originalHandles[slot],
            "The resize did not replace every shared texture handle");
      }
      // The host must carry the current publish cursor across a rebuild instead
      // of resetting it to zero, or the old frame is accepted against new textures.
      require(ColorRingTestAccess::slot(host) == -1,
         "A pre-resize publish was accepted against the rebuilt ring");
      {
         HostLease lease(host);
         require(!static_cast<bool>(lease),
            "The host acquired a pre-resize publish after rebuilding the ring");
      }

      require(client.publish(resizedSource.Get()), "The first publish at the new size failed");
      require(client.record()->publishSequence == 10 && client.record()->publishSlot == 0,
         "The resized client did not restart publishing in slot zero");
      for (UINT slot = 0; slot < psring::kSlots; ++slot) {
         require_shared_description(client.texture(slot), 800, 600);
      }
      {
         HostLease lease(host);
         require(static_cast<bool>(lease) && host.last_result() == S_OK,
            "The host did not acquire the resized publish with S_OK");
         require(ColorRingTestAccess::slot(host) == 0,
            "The host selected the wrong resized slot");
         const auto pixels = read_texture(hostDevice.context.Get(),
            ColorRingTestAccess::texture(host, 0));
         require_solid(pixels, 800, 600, 0xFFABCDEFU);
      }
      std::puts("COLOR RING resize rebuild and pre-resize publish rejection passed");


      // Hold an old-layout publisher between key acquisition and CopyResource,
      // rebuild the host layout, then let that exact publish finish.  Its newer
      // sequence must not select a texture from the rebuilt generation.
      std::promise<void> copyEntered;
      std::promise<void> rebuildDone;
      client.set_copy_gate([&client, &copyEntered, &rebuildDone] {
         copyEntered.set_value();
         rebuildDone.get_future().get();
      });
      std::exception_ptr publishError;
      bool oldLayoutPublished = false;
      JoinedThread oldPublisher(std::thread([&] {
         try {
            oldLayoutPublished = client.publish(resizedSource.Get());
         } catch (...) {
            publishError = std::current_exception();
         }
         // Unblock the controller even when the fixture refuses before its copy
         // gate; the assertion below then reports the failed publish directly.
         try {
            copyEntered.set_value();
         } catch (const std::future_error &) {
         }
      }));
      // Declared after the thread so unwind releases the gate before joining.
      RebuildSignal rebuildRelease(rebuildDone);
      copyEntered.get_future().get();
      {
         // Production serializes publishers with gRingLock.  Inject only the
         // already-accepted resize request here; running a second full publish
         // would share the fixture's pending-sighting state with the paused copy.
         write_request(client.record(), 960, 540, kFormat);
         (void)ColorRingTestAccess::service(host);
         require(host.ring_layouts() == 3 && host.ring_width() == 960,
            "The overlap fixture did not rebuild the host layout");
         require(client.record()->layoutSequence == 6,
            "The overlap fixture did not publish a newer layout generation");
         overlapHandles = read_handles(client.record());
      }
      rebuildDone.set_value();
      oldPublisher.join();
      if (publishError != nullptr) std::rethrow_exception(publishError);
      client.set_copy_gate({});
      require(oldLayoutPublished,
         "The overlapping old-layout copy did not finish and publish");
      require(client.record()->publishSequence % 2U == 0,
         "The overlapping old-layout publish left an odd sequence");
      require(client.record()->publishLayout == 4
         && client.record()->layoutSequence == 6,
         "The overlapping publish did not retain its old layout generation");
      {
         HostLease lease(host);
         require(!static_cast<bool>(lease),
            "The host accepted an old-layout publish completed after rebuild");
         require(ColorRingTestAccess::slot(host) == -1,
            "An old-layout publish left a selectable rebuilt texture");
      }
      require(!client.publish(overlapSource.Get()),
         "The first post-overlap size sight must wait for stabilization");
      require(!client.publish(overlapSource.Get()),
         "The second post-overlap size sight must wait for stabilization");
      require(client.publish(overlapSource.Get()),
         "The client did not recover from the overlap at the rebuilt layout");
      {
         HostLease lease(host);
         require(static_cast<bool>(lease) && host.last_result() == S_OK,
            "The host did not accept a current-layout publish after overlap");
      }
      std::puts("COLOR RING overlapping old-layout publication rejection passed");

      write_request(client.record(), 960, 540, kFormat);
      (void)ColorRingTestAccess::service(host);
      require(host.ring_requests() == 4 && host.ring_layouts() == 3,
         "An identical request must not rebuild the ring");
      require(read_handles(client.record()) == overlapHandles,
         "An identical request replaced the shared handles");

      write_request(client.record(), 319, 360, kFormat);
      (void)ColorRingTestAccess::service(host);
      require(host.ring_requests() == 5 && host.ring_layouts() == 3,
         "An invalid request must not create a layout");
      require(host.ring_width() == 960 && host.ring_height() == 540,
         "An invalid request changed the host ring dimensions");
      require(read_handles(client.record()) == overlapHandles,
         "An invalid request replaced the shared handles");

      write_request(client.record(), 960, 540, kFormat);
      (void)ColorRingTestAccess::service(host);
      require(host.ring_requests() == 6 && host.ring_layouts() == 3,
         "Restoring the valid shape must not rebuild the unchanged ring");
      std::puts("COLOR RING identical and invalid request controls passed");

      std::array<std::uint64_t, psring::kSlots> badHandles{
         overlapHandles[0], 0, overlapHandles[2]};
      write_layout(client.record(), 960, 540, kFormat, badHandles);
      require(!client.publish(overlapSource.Get()),
         "A layout with a missing slot handle must fail closed");
      require(client.texture_count() == 0 && client.mutex_count() == 0,
         "A partial bad-layout open leaked client textures or mutexes");
      require(client.layout() == 0 && client.failed_layout() == 8,
         "The bad layout was not cleared and cached as failed");

      ColorRingTestAccess::expire_publish(host);
      auto forgedSource = create_source(clientDevice.device.Get(), 960, 540, 0xFF556677U);
      write_layout(client.record(), 960, 540, kFormat, overlapHandles);
      require(client.publish(forgedSource.Get()),
         "A newer valid layout did not recover the client after bad-layout cleanup");
      require(client.texture_count() == psring::kSlots
         && client.mutex_count() == psring::kSlots && client.layout() == 10,
         "The recovered layout did not reopen all three slots");
      {
         HostLease lease(host);
         require(!static_cast<bool>(lease),
            "The host accepted or refreshed a client-forged layout generation");
         require(ColorRingTestAccess::slot(host) == -1,
            "A rejected publish refreshed the previous accepted frame timestamp");
      }
      std::puts("COLOR RING bad-layout cleanup and recovery passed");

      client.record()->recordVersion = psring::kVersion - 1U;
      {
         HostLease lease(host);
         require(!static_cast<bool>(lease),
            "The host accepted a colour ring with an incompatible record version");
      }
      client.record()->recordVersion = psring::kVersion;
      std::puts("COLOR RING record-version rejection passed");

      client.close();
      require(!client.attached() && !client.section_open()
         && client.texture_count() == 0 && client.mutex_count() == 0,
         "Client teardown left a page, texture or mutex open");
      require(ColorRingTestAccess::has_section(host),
         "The host released its section before the host was destroyed");
   }

   wchar_t name[64]{};
   psring::section_name(process, name);
   SetLastError(ERROR_SUCCESS);
   HANDLE remaining = OpenFileMappingW(FILE_MAP_ALL_ACCESS, FALSE, name);
   const DWORD error = GetLastError();
   if (remaining != nullptr) {
      CloseHandle(remaining);
      require(false, "The colour-ring section survived host and client teardown");
   }
   require(error == ERROR_FILE_NOT_FOUND,
      "The final section probe did not report ERROR_FILE_NOT_FOUND");
   std::puts("COLOR RING teardown passed");
}

} // namespace

int main()
{
   std::setvbuf(stdout, nullptr, _IONBF, 0);
   try {
      require_buffer_index_controls();
      run_color_ring_test();
      std::puts("Offline colour ring controls passed");
      return 0;
   } catch (const std::exception &error) {
      std::fprintf(stderr, "COLOR RING %s\n", error.what());
      return 1;
   }
}
