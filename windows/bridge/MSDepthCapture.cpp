#include "MSDepthCapture.h"
#include "MSDepthPublisher.h"
#include "MSColorPublisher.h"
#include "../platform/MSProcessLog.h"
#include "../platform/MSCaptureCompatibility.h"

#include <d3d11.h>
#include <dxgi.h>
#include <wrl/client.h>
#include "MinHook.h"

#include <array>
#include <atomic>
#include <cstdio>
#include <mutex>
#include <memory>

namespace prismshade::windows {

using Microsoft::WRL::ComPtr;
using Present = HRESULT (STDMETHODCALLTYPE *)(IDXGISwapChain *, UINT, UINT);
using Draw = void (STDMETHODCALLTYPE *)(ID3D11DeviceContext *, UINT, UINT);
using DrawIndexed = void (STDMETHODCALLTYPE *)(ID3D11DeviceContext *, UINT, UINT, INT);
using DrawInstanced = void (STDMETHODCALLTYPE *)(ID3D11DeviceContext *, UINT, UINT, UINT, UINT);
using DrawIndexedInstanced = void (STDMETHODCALLTYPE *)(ID3D11DeviceContext *, UINT, UINT, UINT, INT, UINT);

static Present originalPresent = nullptr;
static Draw originalDraw = nullptr;
static DrawIndexed originalIndexed = nullptr;
static DrawInstanced originalInstanced = nullptr;
static DrawIndexedInstanced originalIndexedInstanced = nullptr;
static std::atomic<bool> enabled{false};
static std::atomic<bool> collecting{true};
static std::mutex lifecycle;
static std::mutex observations;
static bool installed = false;
static bool running = false;
static std::array<void *, 5> hookTargets{};
static FILE *logFile = nullptr;
static std::unique_ptr<ProcessLog> captureLog;
static std::uint64_t presentIndex = 0;
static ULONGLONG lastCopy = 0;
static ULONGLONG lastColorLog = 0;

struct Candidate {
   ComPtr<ID3D11Texture2D> depth;
   ID3D11DeviceContext *context = nullptr;
   D3D11_TEXTURE2D_DESC descriptor{};
   std::uint64_t vertices = 0;
};
struct Readback {
   ComPtr<ID3D11Texture2D> texture;
   ComPtr<ID3D11DeviceContext> context;
   DepthHeader header{};
   DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
   std::vector<float> pixels;
   bool pending = false;
};
static std::array<Candidate, 32> candidates;
static std::array<Readback, 3> readbacks;
static ComPtr<ID3D11Device> readbackDevice;
static D3D11_TEXTURE2D_DESC readbackDescriptor{};
static std::vector<float> noPixels;

static void observe(ID3D11DeviceContext *context, std::uint64_t vertices)
{
   if (!enabled || !collecting.load(std::memory_order_relaxed) || context->GetType() != D3D11_DEVICE_CONTEXT_IMMEDIATE) return;
   std::unique_lock<std::mutex> guard(observations, std::try_to_lock);
   if (!guard) return;
   ComPtr<ID3D11DepthStencilView> depthView;
   ComPtr<ID3D11RenderTargetView> colorView;
   context->OMGetRenderTargets(1, colorView.GetAddressOf(), depthView.GetAddressOf());
   if (!depthView || !colorView) return;
   D3D11_DEPTH_STENCIL_VIEW_DESC view{};
   depthView->GetDesc(&view);
   const bool baseMip = view.ViewDimension == D3D11_DSV_DIMENSION_TEXTURE2D && view.Texture2D.MipSlice == 0;
   const bool multisample = view.ViewDimension == D3D11_DSV_DIMENSION_TEXTURE2DMS;
   if (!baseMip && !multisample) return;
   ComPtr<ID3D11Resource> depthResource;
   ComPtr<ID3D11Resource> colorResource;
   depthView->GetResource(depthResource.GetAddressOf());
   colorView->GetResource(colorResource.GetAddressOf());
   ComPtr<ID3D11Texture2D> depth;
   ComPtr<ID3D11Texture2D> color;
   if (FAILED(depthResource.As(&depth)) || FAILED(colorResource.As(&color))) return;
   D3D11_TEXTURE2D_DESC dd{};
   D3D11_TEXTURE2D_DESC cd{};
   depth->GetDesc(&dd);
   color->GetDesc(&cd);
   if (dd.ArraySize != 1 || !scene_dimensions_match(dd.Width, dd.Height, cd.Width, cd.Height)) return;
   for (auto &candidate : candidates) {
      if (candidate.depth.Get() == depth.Get() && candidate.context == context) {
         candidate.vertices += vertices;
         return;
      }
   }
   for (auto &candidate : candidates) {
      if (!candidate.depth) {
         candidate.depth = depth;
         candidate.context = context;
         candidate.descriptor = dd;
         candidate.vertices = vertices;
         return;
      }
   }
}

static void observe_safely(ID3D11DeviceContext *context, std::uint64_t vertices) noexcept
{
   try { observe(context, vertices); } catch (...) { enabled = false; }
}

static void STDMETHODCALLTYPE draw(ID3D11DeviceContext *context, UINT count, UINT start)
{
   observe_safely(context, count);
   originalDraw(context, count, start);
}
static void STDMETHODCALLTYPE indexed(ID3D11DeviceContext *context, UINT count, UINT start, INT base)
{
   observe_safely(context, count);
   originalIndexed(context, count, start, base);
}
static void STDMETHODCALLTYPE instanced(ID3D11DeviceContext *context, UINT vertices, UINT instances, UINT start, UINT first)
{
   observe_safely(context, static_cast<std::uint64_t>(vertices) * instances);
   originalInstanced(context, vertices, instances, start, first);
}
static void STDMETHODCALLTYPE indexed_instanced(ID3D11DeviceContext *context, UINT vertices, UINT instances, UINT start, INT base, UINT first)
{
   observe_safely(context, static_cast<std::uint64_t>(vertices) * instances);
   originalIndexedInstanced(context, vertices, instances, start, base, first);
}

static unsigned int texel_bytes(DXGI_FORMAT format)
{
   switch (format) {
      case DXGI_FORMAT_R32_TYPELESS: case DXGI_FORMAT_D32_FLOAT: return 4;
      case DXGI_FORMAT_R24G8_TYPELESS: case DXGI_FORMAT_D24_UNORM_S8_UINT: return 4;
      case DXGI_FORMAT_R16_TYPELESS: case DXGI_FORMAT_D16_UNORM: return 2;
      case DXGI_FORMAT_R32G8X24_TYPELESS: case DXGI_FORMAT_D32_FLOAT_S8X24_UINT: return 8;
      default: return 0;
   }
}

static DXGI_FORMAT staging_format(DXGI_FORMAT format)
{
   switch (format) {
      case DXGI_FORMAT_D32_FLOAT: return DXGI_FORMAT_R32_TYPELESS;
      case DXGI_FORMAT_D24_UNORM_S8_UINT: return DXGI_FORMAT_R24G8_TYPELESS;
      case DXGI_FORMAT_D16_UNORM: return DXGI_FORMAT_R16_TYPELESS;
      case DXGI_FORMAT_D32_FLOAT_S8X24_UINT: return DXGI_FORMAT_R32G8X24_TYPELESS;
      default: return format;
   }
}

static float texel(const unsigned char *source, DXGI_FORMAT format)
{
   if (format == DXGI_FORMAT_R16_TYPELESS || format == DXGI_FORMAT_D16_UNORM) {
      std::uint16_t value = 0;
      std::memcpy(&value, source, sizeof(value));
      return static_cast<float>(value) / 65535.0F;
   }
   if (format == DXGI_FORMAT_R24G8_TYPELESS || format == DXGI_FORMAT_D24_UNORM_S8_UINT) {
      std::uint32_t value = 0;
      std::memcpy(&value, source, sizeof(value));
      return static_cast<float>(value & 0xffffffU) / 16777215.0F;
   }
   float value = 0;
   std::memcpy(&value, source, sizeof(value));
   return value;
}

static void drain_readbacks(ID3D11DeviceContext *context)
{
   for (auto &slot : readbacks) {
      if (!slot.pending || slot.context.Get() != context) continue;
      slot.pixels.resize(static_cast<std::size_t>(slot.header.width) * slot.header.height);
      D3D11_MAPPED_SUBRESOURCE mapped{};
      const HRESULT result = context->Map(slot.texture.Get(), 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &mapped);
      if (result == DXGI_ERROR_WAS_STILL_DRAWING) continue;
      if (FAILED(result)) {
         slot.pending = false;
         slot.header.reason = DepthReason::ReadbackFailed;
         publish_depth(slot.header, noPixels);
         continue;
      }
      const UINT width = slot.header.width;
      const UINT height = slot.header.height;
      const unsigned int stride = texel_bytes(slot.format);
      for (UINT y = 0; y < height; ++y) {
         const auto *row = static_cast<const unsigned char *>(mapped.pData) + static_cast<std::size_t>(y) * mapped.RowPitch;
         for (UINT x = 0; x < width; ++x) {
            slot.pixels[static_cast<std::size_t>(y) * width + x] = texel(row + static_cast<std::size_t>(x) * stride, slot.format);
         }
      }
      context->Unmap(slot.texture.Get(), 0);
      slot.pending = false;
      publish_depth(slot.header, slot.pixels);
      if (logFile && slot.header.frame % 120 == 0) {
         std::fprintf(logFile, "DEPTH frame=%llu size=%ux%u samples=1 vertices=%llu format=%u\n",
            static_cast<unsigned long long>(slot.header.frame), width, height,
            static_cast<unsigned long long>(slot.header.drawVertices), static_cast<unsigned int>(slot.format));
         std::fflush(logFile);
      }
   }
}

static HRESULT STDMETHODCALLTYPE present(IDXGISwapChain *swap, UINT interval, UINT flags)
{
   try {
   if (enabled && (flags & DXGI_PRESENT_TEST) == 0) {
      std::unique_lock<std::mutex> guard(observations, std::try_to_lock);
      if (guard) {
         ComPtr<ID3D11Device> device;
         ComPtr<ID3D11DeviceContext> context;
         ComPtr<ID3D11Texture2D> color;
         const bool candidatesCollected = collecting.exchange(false);
         if (SUCCEEDED(swap->GetDevice(__uuidof(ID3D11Device), reinterpret_cast<void **>(device.GetAddressOf())))
            && SUCCEEDED(swap->GetBuffer(0, __uuidof(ID3D11Texture2D), reinterpret_cast<void **>(color.GetAddressOf())))) {
            device->GetImmediateContext(context.GetAddressOf());
            drain_readbacks(context.Get());
            D3D11_TEXTURE2D_DESC colorDesc{};
            color->GetDesc(&colorDesc);
            Candidate *best = nullptr;
            for (auto &candidate : candidates) {
               const bool matching = candidate.depth && candidate.context == context.Get()
                  && candidate.vertices >= 3 && scene_dimensions_match(candidate.descriptor.Width,
                     candidate.descriptor.Height, colorDesc.Width, colorDesc.Height);
               if (matching && (!best || candidate.vertices > best->vertices)) best = &candidate;
            }
            ++presentIndex;
            const ULONGLONG now = GetTickCount64();
            export_color(device.Get(), context.Get(), color.Get(), presentIndex, now);
            if (logFile && now - lastColorLog >= 2000) {
               lastColorLog = now;
               std::fprintf(logFile, "COLOR source=%ux%u format=%u samples=%u frame=%llu\n",
                  colorDesc.Width, colorDesc.Height, static_cast<unsigned int>(colorDesc.Format),
                  colorDesc.SampleDesc.Count, static_cast<unsigned long long>(presentIndex));
               std::fflush(logFile);
            }
            if (candidatesCollected && now - lastCopy >= 100) {
               lastCopy = now;
               DepthHeader header{};
               header.process = GetCurrentProcessId();
               header.frame = presentIndex;
               header.capturedMilliseconds = now;
               if (best) {
                  header.width = best->descriptor.Width;
                  header.height = best->descriptor.Height;
                  header.samples = best->descriptor.SampleDesc.Count;
                  header.drawVertices = best->vertices;
                  header.reason = DepthReason::Candidate;
                  if (header.samples != 1) header.reason = DepthReason::Multisample;
                  if (texel_bytes(best->descriptor.Format) == 0 || header.width > 4096 || header.height > 4096)
                     header.reason = DepthReason::UnsupportedFormat;
                  if (header.reason == DepthReason::Candidate) {
                     const auto &desc = best->descriptor;
                     const bool rebuild = readbackDevice.Get() != device.Get() || readbackDescriptor.Width != desc.Width
                        || readbackDescriptor.Height != desc.Height || readbackDescriptor.Format != desc.Format;
                     if (rebuild) {
                        readbacks = {};
                        readbackDevice = device;
                        readbackDescriptor = desc;
                        D3D11_TEXTURE2D_DESC staging = desc;
                        staging.MipLevels = 1;
                        staging.Format = staging_format(desc.Format);
                        staging.ArraySize = 1;
                        staging.Usage = D3D11_USAGE_STAGING;
                        staging.BindFlags = 0;
                        staging.MiscFlags = 0;
                        staging.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
                        for (auto &slot : readbacks) {
                           const HRESULT created = device->CreateTexture2D(&staging, nullptr, slot.texture.GetAddressOf());
                           if (FAILED(created) && logFile) std::fprintf(logFile, "READBACK allocation hr=0x%08lx\n", static_cast<unsigned long>(created));
                        }
                     }
                     bool queued = false;
                     for (auto &slot : readbacks) {
                        if (slot.pending || !slot.texture) continue;
                        slot.header = header;
                        slot.context = context;
                        slot.format = desc.Format;
                        context->CopySubresourceRegion(slot.texture.Get(), 0, 0, 0, 0, best->depth.Get(), 0, nullptr);
                        slot.pending = true;
                        queued = true;
                        break;
                     }
                     if (!queued) {
                        header.reason = DepthReason::ReadbackPending;
                        publish_depth(header, noPixels);
                     }
                  }
               }
               if (header.reason != DepthReason::Candidate) {
                  if (header.width > 4096 || header.height > 4096) header.width = header.height = 0;
                  publish_depth(header, noPixels);
               }
               if (logFile && presentIndex % 120 == 0) {
                  std::fprintf(logFile, "PRESENT frame=%llu candidate=%u size=%ux%u samples=%u\n",
                     static_cast<unsigned long long>(presentIndex), static_cast<unsigned int>(header.reason),
                     header.width, header.height, header.samples);
                  std::fflush(logFile);
               }
            }
            collecting = now - lastCopy >= 80;
         } else {
            collecting = true;
         }
         candidates = {};
      }
   }
   } catch (...) {
      enabled = false;
   }
   return originalPresent(swap, interval, flags);
}

template<class Function>
static bool hook(const char *name, void *target, Function replacement, Function &original)
{
   void *trampoline = nullptr;
   void *detour = nullptr;
   static_assert(sizeof(detour) == sizeof(replacement));
   std::memcpy(&detour, &replacement, sizeof(detour));
   const MH_STATUS status = MH_CreateHook(target, detour, &trampoline);
   if (logFile) std::fprintf(logFile, "HOOK create name=%s status=%d\n", name, static_cast<int>(status));
   if (status != MH_OK) return false;
   std::memcpy(&original, &trampoline, sizeof(original));
   return true;
}

DWORD capture_start()
{
   std::lock_guard<std::mutex> guard(lifecycle);
   if (enabled) return ERROR_SUCCESS;
   if (running) return ERROR_INVALID_STATE;
   if (!captureLog) {
      captureLog = std::make_unique<ProcessLog>(module_directory(reinterpret_cast<LPCWSTR>(&capture_start)), L"capture");
      logFile = captureLog->file();
   }
   if (logFile) std::fprintf(logFile, "STAGE start-entry pid=%lu installed=%u backend=d3d11 diagnostic=raw-depth\n",
      GetCurrentProcessId(), installed ? 1U : 0U);
   USHORT nativeMachine = 0;
   const bool nativeObserved = capture_native_machine(nativeMachine);
   const DWORD nativeError = nativeObserved ? ERROR_SUCCESS : GetLastError();
   if (logFile) std::fprintf(logFile, "STAGE hook-architecture native-machine=0x%04x query-succeeded=%u query-error=%lu supported=%u\n",
      nativeMachine, nativeObserved ? 1U : 0U, nativeError, supports_capture_hooks(nativeMachine) ? 1U : 0U);
   if (!nativeObserved || !supports_capture_hooks(nativeMachine)) {
      if (logFile) std::fputs("BYPASS x64 capture hooks require native AMD64 Windows; no graphics hooks installed\n", logFile);
      return ERROR_NOT_SUPPORTED;
   }
   if (installed) {
      if (logFile) std::fputs("STAGE restart-publishers\n", logFile);
      if (!publisher_start() || !color_publisher_start()) {
         publisher_stop();
         color_publisher_stop();
         return ERROR_NOT_ENOUGH_MEMORY;
      }
      for (void *target : hookTargets) MH_QueueEnableHook(target);
      const MH_STATUS applied = MH_ApplyQueued();
      if (logFile) std::fprintf(logFile, "STAGE restart-hooks status=%d\n", static_cast<int>(applied));
      if (applied != MH_OK) {
         publisher_stop();
         color_publisher_stop();
         return ERROR_INVALID_FUNCTION;
      }
      lastCopy = 0;
      collecting = true;
      running = true;
      enabled = true;
      if (logFile) std::fputs("STAGE capture-ready restart=1\n", logFile);
      return ERROR_SUCCESS;
   }
   if (logFile) std::fputs("STAGE probe-window\n", logFile);
   const HINSTANCE instance = GetModuleHandleW(nullptr);
   WNDCLASSW windowClass{};
   windowClass.lpfnWndProc = DefWindowProcW;
   windowClass.hInstance = instance;
   windowClass.lpszClassName = L"PrismShadeDepthProbe";
   RegisterClassW(&windowClass);
   HWND window = CreateWindowW(windowClass.lpszClassName, L"PrismShade probe", WS_OVERLAPPED,
      0, 0, 32, 32, nullptr, nullptr, instance, nullptr);
   if (!window) {
      const DWORD error = GetLastError();
      if (logFile) std::fprintf(logFile, "FAIL probe-window error=%lu\n", error);
      return error;
   }
   DXGI_SWAP_CHAIN_DESC description{};
   description.BufferCount = 1;
   description.BufferDesc.Width = 32;
   description.BufferDesc.Height = 32;
   description.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
   description.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
   description.OutputWindow = window;
   description.SampleDesc.Count = 1;
   description.Windowed = TRUE;
   ComPtr<ID3D11Device> device;
   ComPtr<ID3D11DeviceContext> context;
   ComPtr<IDXGISwapChain> swap;
   if (logFile) std::fputs("STAGE probe-device hardware\n", logFile);
   HRESULT created = D3D11CreateDeviceAndSwapChain(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0,
      nullptr, 0, D3D11_SDK_VERSION, &description, swap.GetAddressOf(), device.GetAddressOf(),
      nullptr, context.GetAddressOf());
   if (logFile) std::fprintf(logFile, "RESULT probe-device hardware hr=0x%08lx\n", static_cast<unsigned long>(created));
   if (FAILED(created)) {
      if (logFile) std::fputs("STAGE probe-device warp\n", logFile);
      created = D3D11CreateDeviceAndSwapChain(nullptr, D3D_DRIVER_TYPE_WARP,
         nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &description, swap.GetAddressOf(),
         device.GetAddressOf(), nullptr, context.GetAddressOf());
      if (logFile) std::fprintf(logFile, "RESULT probe-device warp hr=0x%08lx\n", static_cast<unsigned long>(created));
   }
   DestroyWindow(window);
   UnregisterClassW(windowClass.lpszClassName, instance);
   if (FAILED(created)) return ERROR_NOT_SUPPORTED;
   auto **swapTable = *reinterpret_cast<void ***>(swap.Get());
   auto **contextTable = *reinterpret_cast<void ***>(context.Get());
   hookTargets = {swapTable[8], contextTable[13], contextTable[12], contextTable[21], contextTable[20]};
   const MH_STATUS initialized = MH_Initialize();
   if (logFile) std::fprintf(logFile, "STAGE hook-initialize status=%d\n", static_cast<int>(initialized));
   if (initialized != MH_OK) return ERROR_INVALID_FUNCTION;
   const bool hooks = hook("Present", hookTargets[0], present, originalPresent)
      && hook("Draw", hookTargets[1], draw, originalDraw) && hook("DrawIndexed", hookTargets[2], indexed, originalIndexed)
      && hook("DrawInstanced", hookTargets[3], instanced, originalInstanced)
      && hook("DrawIndexedInstanced", hookTargets[4], indexed_instanced, originalIndexedInstanced);
   if (logFile) std::fprintf(logFile, "STAGE publisher-start hooks-created=%u\n", hooks ? 1U : 0U);
   if (!hooks || !publisher_start() || !color_publisher_start()) {
      publisher_stop();
      color_publisher_stop();
      MH_Uninitialize();
      if (logFile) std::fputs("FAIL hooks-or-publishers\n", logFile);
      return ERROR_INVALID_FUNCTION;
   }
   for (void *target : hookTargets) MH_QueueEnableHook(target);
   if (logFile) std::fputs("STAGE hook-enable begin\n", logFile);
   const MH_STATUS applied = MH_ApplyQueued();
   if (logFile) std::fprintf(logFile, "RESULT hook-enable status=%d\n", static_cast<int>(applied));
   if (applied != MH_OK) {
      publisher_stop();
      color_publisher_stop();
      MH_Uninitialize();
      return ERROR_INVALID_FUNCTION;
   }
   installed = true;
   collecting = true;
   running = true;
   enabled = true;
   if (logFile) std::fputs("STAGE capture-ready restart=0\n", logFile);
   return ERROR_SUCCESS;
}

DWORD capture_stop()
{
   std::lock_guard<std::mutex> lifecycleGuard(lifecycle);
   enabled = false;
   if (logFile) std::fputs("STAGE stop-entry\n", logFile);
   if (installed) {
      for (void *target : hookTargets) MH_QueueDisableHook(target);
      const MH_STATUS applied = MH_ApplyQueued();
      if (logFile) std::fprintf(logFile, "RESULT hook-disable status=%d\n", static_cast<int>(applied));
      if (applied != MH_OK) return ERROR_INVALID_FUNCTION;
   }
   std::lock_guard<std::mutex> observationGuard(observations);
   publisher_stop();
   color_publisher_stop();
   running = false;
   candidates = {};
   readbacks = {};
   readbackDevice.Reset();
   if (logFile) {
      std::fputs("STOP capture disabled; DLL resident until process exit\n", logFile);
      logFile = nullptr;
   }
   captureLog.reset();
   return ERROR_SUCCESS;
}

}
