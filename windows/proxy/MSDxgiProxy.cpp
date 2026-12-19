#include <windows.h>
#include <psapi.h>
#pragma comment(lib, "psapi.lib")
#include <string>
#include <cstdarg>
#include <cstdio>
#include "MSDxgiProxy.h"

#include "MSSkyCluster.h"
#include "MSProxyDepth.h"
#include "MSProxyEffects.h"

#include <d3d11.h>
#include <dxgi.h>
#include <dxgi1_2.h>
#include <wrl/client.h>

#include <atomic>
#include <cstdint>
#include <cstring>
#include <mutex>

#if defined(_MSC_VER)
#include <intrin.h>
#define PS_RETURN_ADDRESS() _ReturnAddress()
#else
#define PS_RETURN_ADDRESS() __builtin_extract_return_addr(__builtin_return_address(0))
#endif

// The real entry points, resolved from the system dxgi the loader maps for us.
namespace {

using Microsoft::WRL::ComPtr;

// The module has no console and the host cannot see its failures, so every step
// that can refuse writes one line to %TEMP%\prismshade-proxy.txt.  A run that
// publishes nothing has to say which step it stopped at.
void trace(const char *line)
{
   wchar_t folder[MAX_PATH]{};
   if (GetTempPathW(MAX_PATH, folder) == 0) return;
   const std::wstring path = std::wstring(folder) + L"prismshade-proxy.txt";
   HANDLE file = CreateFileW(path.c_str(), FILE_APPEND_DATA,
      FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
   if (file == INVALID_HANDLE_VALUE) return;
   DWORD written = 0;
   WriteFile(file, line, static_cast<DWORD>(std::strlen(line)), &written, nullptr);
   WriteFile(file, "\r\n", 2, &written, nullptr);
   CloseHandle(file);
}

void tracef(const char *format, ...)
{
   char buffer[512]{};
   va_list args;
   va_start(args, format);
   vsnprintf_s(buffer, sizeof(buffer), _TRUNCATE, format, args);
   va_end(args);
   trace(buffer);
}

HMODULE gRealDxgi = nullptr;
std::mutex gStartLock;
std::atomic<bool> gAttached{false};
std::atomic<std::uint64_t> gFrame{0};
std::atomic<UINT> gSwapWidth{0};
std::atomic<UINT> gSwapHeight{0};

// The direct PSSetShader/Present slots, flat rather than bound to one capture,
// because every write happens on the client's render thread and the reader is
// the same thread.
ComPtr<ID3D11Device> gDevice;
ComPtr<ID3D11DeviceContext> gContext;
void **gContextTable = nullptr;
void **gContextObjectTable = nullptr;
void *gOriginalSetShader = nullptr;
void *gOriginalOMSet = nullptr;
void *gOriginalOMSetUAV = nullptr;

// The depth the client actually renders the scene into, chosen the way MV's
// selector chooses: 32-bit depth that resolves into the shared format, exact
// swapchain shape worth most, multisampled worth less than single-sample.  The
// old capture took whatever was bound at the sky pass, which is a shadow cascade
// as often as not - that is the shallow, wrong-looking map.
ComPtr<ID3D11Texture2D> gCandidate;
int gCandidateScore = 0;
std::uint64_t gCandidateFrame = 0;
std::uint64_t gSampleFrame = 0;
// The game binds the same depth view for most of a frame; re-reading its
// description on every OMSetRenderTargets call is pure render-thread overhead.
// Holding a reference pins the pointer identity so an address cannot be reused.
ComPtr<ID3D11DepthStencilView> gLastConsideredView;
int gLastConsideredScore = 0;
UINT gLastConsideredChainWidth = 0;
UINT gLastConsideredChainHeight = 0;

void **gSwapchainTable = nullptr;
void **gSwapchainObjectTable = nullptr;
ComPtr<IDXGISwapChain> gSwapchainObject;
void *gOriginalPresent = nullptr;

void **gFactoryTable = nullptr;
void **gFactoryObjectTable = nullptr;
void *gFactoryObject = nullptr;
void *gOriginalCreateSwapChain = nullptr;
void *gOriginalCreateSwapChainForHwnd = nullptr;

prismshade::windows::SkyCluster gCluster;

// ID3D11DeviceContext method table: IUnknown's three, ID3D11DeviceChild's four,
// then VSSetConstantBuffers at 7 and PSSetShader at 9.
constexpr std::size_t kSetShaderSlot = 9;
// The OM family carries the depth view the client just bound: 33 is
// OMSetRenderTargets, 34 is the UAV variant.  Both are exchanged on the same
// copied table as the shader slot, so no code page is written.
constexpr std::size_t kOMSetSlot = 33;
constexpr std::size_t kOMSetUAVSlot = 34;
// IDXGISwapChain: IUnknown's three, IDXGIObject's four, GetDevice at 7,
// Present at 8.
constexpr std::size_t kPresentSlot = 8;
// IDXGIFactory: IUnknown's three, IDXGIObject's four, EnumAdapters at 7,
// MakeWindowAssociation 8, GetWindowAssociation 9, CreateSwapChain 10,
// CreateSwapChainForHwnd 11.
constexpr std::size_t kCreateSwapChainSlot = 10;
constexpr std::size_t kCreateSwapChainForHwndSlot = 11;
// A COM table's length is not published, and the copy has to carry every method
// the client still calls through it: ID3D11DeviceContext1 alone reaches slot
// 131, and a truncated tab would send one of those calls into whatever follows
// the table.  160 slots covers the widest interface hooked here with room to
// spare, and the read stays inside the module's own .rdata.
constexpr std::size_t kTableSlots = 160;

using SetShaderFn = void(STDMETHODCALLTYPE *)(ID3D11DeviceContext *, ID3D11PixelShader *,
   ID3D11ClassInstance *const *, UINT);
using OMSetRenderTargetsFn = void(STDMETHODCALLTYPE *)(ID3D11DeviceContext *, UINT,
   ID3D11RenderTargetView *const *, ID3D11DepthStencilView *);
using OMSetRenderTargetsAndUAVsFn = void(STDMETHODCALLTYPE *)(ID3D11DeviceContext *, UINT,
   ID3D11RenderTargetView *const *, ID3D11DepthStencilView *, UINT, UINT,
   ID3D11UnorderedAccessView *const *, const UINT *);
using PresentFn = HRESULT(STDMETHODCALLTYPE *)(IDXGISwapChain *, UINT, UINT);
using CreateSwapChainFn = HRESULT(STDMETHODCALLTYPE *)(IDXGIFactory *, IUnknown *,
   DXGI_SWAP_CHAIN_DESC *, IDXGISwapChain **);
using CreateSwapChainForHwndFn = HRESULT(STDMETHODCALLTYPE *)(IDXGIFactory *,
   IUnknown *, HWND, const DXGI_SWAP_CHAIN_DESC1 *, const DXGI_SWAP_CHAIN_FULLSCREEN_DESC *,
   IDXGIOutput *, IDXGISwapChain1 **);

// Copies an object's method table into memory we own, so one slot can be
// exchanged without writing to any module's code page.
void **copy_table(void *object)
{
   void **table = *reinterpret_cast<void ***>(object);
   if (table == nullptr) return nullptr;
   auto **copy = static_cast<void **>(VirtualAlloc(nullptr, kTableSlots * sizeof(void *),
      MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
   if (copy == nullptr) return nullptr;
   std::memcpy(copy, table, kTableSlots * sizeof(void *));
   return copy;
}

void **object_table(void *object)
{
   return *reinterpret_cast<void ***>(object);
}

// Only formats that resolve into R32_FLOAT can be copied into the shared
// surface; anything packed with stencil has no 32-bit target at all.
bool resolves_to_r32(DXGI_FORMAT format)
{
   switch (format) {
   case DXGI_FORMAT_R32_TYPELESS:
   case DXGI_FORMAT_D32_FLOAT:
   case DXGI_FORMAT_R32_FLOAT:
   case DXGI_FORMAT_R24G8_TYPELESS:
   case DXGI_FORMAT_D24_UNORM_S8_UINT:
   case DXGI_FORMAT_R24_UNORM_X8_TYPELESS:
   case DXGI_FORMAT_R16_TYPELESS:
   case DXGI_FORMAT_D16_UNORM:
   case DXGI_FORMAT_R16_UNORM:
      return true;
   default:
      return false;
   }
}

// MV's weights: an exact shape match beats a prettier format bound at another
// resolution, and a single-sample buffer beats a multisampled one because the
// copy is cheaper.  Zero means "not a depth candidate".
int depth_score(const D3D11_TEXTURE2D_DESC &description, UINT swapWidth, UINT swapHeight)
{
   if (description.Width == 0 || description.Height == 0) return 0;
   if (description.ArraySize != 1) return 0;
   if (description.Width < 320 || description.Height < 200) return 0;
   if (!resolves_to_r32(description.Format)) return 0;
   const bool sameShape = description.Width == swapWidth && description.Height == swapHeight;
   if (!sameShape) {
      const bool sameAspect = static_cast<unsigned long long>(description.Width) * swapHeight
         == static_cast<unsigned long long>(description.Height) * swapWidth;
      if (!sameAspect) return 0;
      if (description.Width * 2 < swapWidth || description.Width > swapWidth * 2) return 0;
   }
   int score = description.SampleDesc.Count > 1 ? 900 : 1000;
   if (sameShape) score += 400;
   return score;
}

// The view the client bound this call.  Re-selecting only on a strictly better
// score keeps a 2048x2048 cascade from displacing the 1920x1080 scene buffer.
void reset_considered_depth()
{
   gLastConsideredView.Reset();
   gLastConsideredScore = 0;
   gLastConsideredChainWidth = 0;
   gLastConsideredChainHeight = 0;
}

void consider_depth(ID3D11DepthStencilView *view)
{
   if (view == nullptr || !gDevice) return;
   const UINT chainWidth = gSwapWidth.load(std::memory_order_relaxed);
   const UINT chainHeight = gSwapHeight.load(std::memory_order_relaxed);
   if (view == gLastConsideredView.Get()
       && chainWidth == gLastConsideredChainWidth && chainHeight == gLastConsideredChainHeight
       && !(gCandidate == nullptr && gLastConsideredScore > 0)) return;
   D3D11_DEPTH_STENCIL_VIEW_DESC viewDescription{};
   view->GetDesc(&viewDescription);
   if (viewDescription.ViewDimension != D3D11_DSV_DIMENSION_TEXTURE2D) return;
   if (viewDescription.Texture2D.MipSlice != 0) return;
   ComPtr<ID3D11Resource> resource;
   view->GetResource(resource.GetAddressOf());
   ComPtr<ID3D11Texture2D> texture;
   if (!resource || FAILED(resource.As(&texture)) || !texture) return;
   D3D11_TEXTURE2D_DESC description{};
   texture->GetDesc(&description);
   UINT swapWidth = 0;
   UINT swapHeight = 0;
   // Shape is recorded when the chain is attached; reading it here would put the
   // Present path back on a call the render thread already owns.
   swapWidth = chainWidth != 0 ? chainWidth : description.Width;
   swapHeight = chainHeight != 0 ? chainHeight : description.Height;
   const int score = depth_score(description, swapWidth, swapHeight);
   gLastConsideredView = view;
   gLastConsideredScore = score;
   gLastConsideredChainWidth = chainWidth;
   gLastConsideredChainHeight = chainHeight;
   if (score == 0) return;
   static bool selectionTraced = false;
   if (score > gCandidateScore) {
      if (!selectionTraced) {
         selectionTraced = true;
         tracef("select: %ux%u fmt=%u samples=%u score=%d", description.Width,
            description.Height, static_cast<unsigned>(description.Format),
            description.SampleDesc.Count, score);
      }
      gCandidate = texture;
      gCandidateScore = score;
      gCandidateFrame = gFrame.load(std::memory_order_relaxed);
   }
}

void STDMETHODCALLTYPE hook_om_set_targets(ID3D11DeviceContext *context, UINT count,
   ID3D11RenderTargetView *const *targets, ID3D11DepthStencilView *depth)
{
   const auto original = reinterpret_cast<OMSetRenderTargetsFn>(gOriginalOMSet);
   if (original != nullptr) original(context, count, targets, depth);
   consider_depth(depth);
}

void STDMETHODCALLTYPE hook_om_set_targets_uavs(ID3D11DeviceContext *context, UINT count,
   ID3D11RenderTargetView *const *targets, ID3D11DepthStencilView *depth, UINT firstUav,
   UINT uavCount, ID3D11UnorderedAccessView *const *uavs, const UINT *counts)
{
   const auto original = reinterpret_cast<OMSetRenderTargetsAndUAVsFn>(gOriginalOMSetUAV);
   if (original != nullptr) original(context, count, targets, depth, firstUav, uavCount, uavs, counts);
   consider_depth(depth);
}

bool attach_swapchain(IDXGISwapChain *swap);



// The swapchain arrives through a named section, written by the host before this
// module is loaded.  A remote call into the export means jumping into a module
// whose DllMain may still be running, and the one live attempt came back with
// STATUS_DLL_NOT_FOUND on the thread - the section needs no call at all.
namespace {

struct AttachRequest {
   volatile std::uint64_t magic;      // set last by the host
   std::uint64_t swapchain;
   std::uint32_t pid;
   std::uint32_t reserved;
};

constexpr std::uint64_t kAttachMagic = 0x50534131;   // "PSA1"

void attach_request_name(wchar_t (&name)[96])
{
   const std::uint32_t pid = GetCurrentProcessId();
   swprintf_s(name, L"Local\\PrismShadeAttachRequest-%u", pid);
}

DWORD WINAPI attach_worker(void *)
{
   // The host cannot hand an object straight to this module: a remote call into it
   // came back STATUS_DLL_NOT_FOUND on the thread, and a named section is not
   // visible across the integrity boundary the launcher's elevation creates.  A
   // file in %TEMP% is visible to both, so the pointer travels through that.
   // This module never scans memory for a chain: the scan read pointers it had no
   // business touching and produced a fault per candidate in the run at 17:28.
   // Only a game process gets the producer.  This module is also the overlay's own
   // dxgi, and the 17:28 run showed it hunting for a chain inside the overlay,
   // where every candidate it read faulted.
   const bool inGame = GetModuleHandleW(L"RobloxPlayerBeta.dll") != nullptr
      || GetModuleHandleW(L"RobloxPlayerBeta.exe") != nullptr;
   if (!inGame) {
      trace("worker: not a game process, producer stays off");
      return 0;
   }
   const std::uint64_t deadline = GetTickCount64() + 30000;
   while (GetTickCount64() < deadline) {
      wchar_t folder[MAX_PATH]{};
      if (GetTempPathW(MAX_PATH, folder) == 0) return 0;
      wchar_t path[MAX_PATH]{};
      swprintf_s(path, L"%lsprismshade-attach-%lu.txt", folder,
         static_cast<unsigned long>(GetCurrentProcessId()));
      HANDLE file = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
         OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
      if (file != INVALID_HANDLE_VALUE) {
         char text[64]{};
         DWORD got = 0;
         if (ReadFile(file, text, sizeof(text) - 1, &got, nullptr) && got > 0) {
            text[got] = 0;
            tracef("worker: handoff file says %s", text);
            const unsigned long long value = _strtoui64(text, nullptr, 16);
            if (value != 0) {
               auto *chain = reinterpret_cast<IDXGISwapChain *>(static_cast<std::uintptr_t>(value));
               unsigned long long area = 0;
               __try {
                  DXGI_SWAP_CHAIN_DESC description{};
                  if (SUCCEEDED(chain->GetDesc(&description))) {
                     area = static_cast<unsigned long long>(description.BufferDesc.Width)
                        * description.BufferDesc.Height;
                  }
               } __except (EXCEPTION_EXECUTE_HANDLER) {
                  area = 0;
               }
               tracef("worker: handoff chain area=%llu", area);
               // A thumbnail chain is what the 17:18 run attached; anything under
               // 720p is refused rather than scored against.
               if (area >= 1280ull * 720ull && attach_swapchain(chain)) {
                  trace("worker: attached from handoff");
                  CloseHandle(file);
                  return 0;
               }
            }
         }
         CloseHandle(file);
      }
      Sleep(100);
   }
   trace("worker: no handoff within 30s");
   return 0;
}


}   // namespace

// Grabs the depth view bound at this instant and publishes it as a shared
// surface.  Returns true when a handle went out.
bool sample_bound_depth()
{
   if (!gDevice || !gContext) return false;
   ComPtr<ID3D11RenderTargetView> color;
   ComPtr<ID3D11DepthStencilView> depthView;
   gContext->OMGetRenderTargets(1, color.GetAddressOf(), depthView.GetAddressOf());
   if (!depthView) return false;
   D3D11_DEPTH_STENCIL_VIEW_DESC view{};
   depthView->GetDesc(&view);
   // Multisampled depth cannot be copied into a single-sample shared surface,
   // and a non-zero mip slice is not the surface an effect would want.
   if (view.ViewDimension != D3D11_DSV_DIMENSION_TEXTURE2D) return false;
   if (view.Texture2D.MipSlice != 0) return false;
   ComPtr<ID3D11Resource> resource;
   depthView->GetResource(resource.GetAddressOf());
   ComPtr<ID3D11Texture2D> depth;
   if (FAILED(resource.As(&depth)) || !depth) return false;
   D3D11_TEXTURE2D_DESC description{};
   depth->GetDesc(&description);
   if (description.ArraySize != 1 || description.SampleDesc.Count != 1) return false;
   // The scene surface covers the viewport; a small target here is a shadow
   // cascade or a mask, not the depth every effect should sample.
   if (description.Width < 320 || description.Height < 200) return false;
   if (description.Width > 4096 || description.Height > 4096) return false;
   return prismshade::windows::proxy_depth_capture(gDevice.Get(), gContext.Get(),
      depth.Get(), gFrame.load(std::memory_order_relaxed));
}

// Owner module of a PSSetShader caller. GetModuleHandleExW takes the loader lock
// and a frame sets shaders from a handful of sites, so remember caller->module.
struct CallerModule {
   void *caller = nullptr;
   HMODULE owner = nullptr;
};
constexpr std::size_t kCallerModuleSlots = 32;
CallerModule gCallerModules[kCallerModuleSlots]{};

HMODULE module_of_caller(void *caller)
{
   const auto key = reinterpret_cast<std::uintptr_t>(caller);
   CallerModule &slot = gCallerModules[(key >> 2) % kCallerModuleSlots];
   if (slot.caller == caller && slot.owner != nullptr) return slot.owner;
   HMODULE owner = nullptr;
   if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS
         | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
         reinterpret_cast<LPCWSTR>(caller), &owner) || owner == nullptr) {
      return nullptr;
   }
   slot.caller = caller;
   slot.owner = owner;
   return owner;
}

void STDMETHODCALLTYPE hook_set_shader(ID3D11DeviceContext *context, ID3D11PixelShader *shader,
   ID3D11ClassInstance *const *classInstances, UINT classInstanceCount)
{
   const auto original = reinterpret_cast<SetShaderFn>(gOriginalSetShader);
   if (original != nullptr) original(context, shader, classInstances, classInstanceCount);

   // The return address is the client's own code â€” exactly the call site the
   // sky-pass cluster is built from.
   void *caller = PS_RETURN_ADDRESS();
   if (caller == nullptr) return;
   HMODULE owner = module_of_caller(caller);
   if (owner == nullptr) return;
   prismshade::windows::ShaderCallSite site{};
   site.module = reinterpret_cast<std::uintptr_t>(owner);
   site.rva = static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(caller)
      - reinterpret_cast<std::uintptr_t>(owner));
   site.milliseconds = GetTickCount64();
   // The cluster still rides the shader slot; the capture does not.  Sampling the
   // bound view here is what published a shadow cascade as depth.
   (void)gCluster.observe(site);
}

namespace {
bool overlay_process()
{
   static const bool overlay = [] {
      const HMODULE self = GetModuleHandleW(nullptr);
      return self != nullptr && GetProcAddress(self, "PrismShadeOverlayDepthView") != nullptr;
   }();
   return overlay;
}
}

HRESULT STDMETHODCALLTYPE hook_present(IDXGISwapChain *swap, UINT interval, UINT flags)
{
   // Present is the frame boundary, so the published frame number always lands
   // on a frame the overlay can order against its own.
   static bool presentTraced = false;
   if (!presentTraced) {
      presentTraced = true;
      trace("present: hook entered");
   }
   const std::uint64_t frame = gFrame.fetch_add(1, std::memory_order_relaxed) + 1;
   // One copy per present, on the thread that already owns the context, from the
   // surface the selector scored - not from whatever the sky pass happened to
   // bind.  A candidate that has gone unused for a second is dropped so a scene
   // change re-selects instead of publishing a surface nobody renders into.
   static unsigned candidateMisses = 0;
   if (!gCandidate && (candidateMisses++ % 120u) == 0u) {
      tracef("present: no candidate yet misses=%u", candidateMisses);
   }
   if (gDevice && gContext && gCandidate && frame != gSampleFrame) {
      if (frame - gCandidateFrame > 240) {
         gCandidate.Reset();
         gCandidateScore = 0;
      } else {
         gSampleFrame = frame;
         const bool captured = prismshade::windows::proxy_depth_capture(gDevice.Get(),
            gContext.Get(), gCandidate.Get(), frame);
         static unsigned captures = 0;
         if (captures++ < 3) tracef("present: capture=%d frame=%llu score=%d",
            captured ? 1 : 0, static_cast<unsigned long long>(frame), gCandidateScore);
      }
   }
   const auto original = reinterpret_cast<PresentFn>(gOriginalPresent);
   // Effects, menu and presentation run in the overlay process through its
   // explicit engine entry, never inside Present. The client carries depth
   // collection only; this hook must not run GPU work on the render thread.
   if (original != nullptr) return original(swap, interval, flags);
   return DXGI_ERROR_INVALID_CALL;
}

// Exchanges a swapchain's table for ours so Present and the shader hook can be
// installed, and remembers the client's table for teardown.
HRESULT STDMETHODCALLTYPE hook_create_swap_chain(IDXGIFactory *factory, IUnknown *device,
   DXGI_SWAP_CHAIN_DESC *description, IDXGISwapChain **swapchain)
{
   const auto original = reinterpret_cast<CreateSwapChainFn>(gOriginalCreateSwapChain);
   if (original == nullptr) return E_FAIL;
   const HRESULT result = original(factory, device, description, swapchain);
   if (SUCCEEDED(result) && swapchain != nullptr && *swapchain != nullptr) {
      attach_swapchain(*swapchain);
   }
   return result;
}

HRESULT STDMETHODCALLTYPE hook_create_swap_chain_for_hwnd(IDXGIFactory *factory, IUnknown *device,
   HWND window, const DXGI_SWAP_CHAIN_DESC1 *description,
   const DXGI_SWAP_CHAIN_FULLSCREEN_DESC *fullscreen, IDXGIOutput *output,
   IDXGISwapChain1 **swapchain)
{
   const auto original = reinterpret_cast<CreateSwapChainForHwndFn>(gOriginalCreateSwapChainForHwnd);
   if (original == nullptr) return E_FAIL;
   const HRESULT result = original(factory, device, window, description, fullscreen, output, swapchain);
   if (SUCCEEDED(result) && swapchain != nullptr && *swapchain != nullptr) {
      attach_swapchain(*swapchain);
   }
   return result;
}

bool attach_swapchain(IDXGISwapChain *swap)
{
   if (swap == nullptr || overlay_process()) return false;
   if (gAttached.exchange(true)) return true;

   // Present first: a frame counter has to exist before the first sample.
   if (!gSwapchainObjectTable) {
      DXGI_SWAP_CHAIN_DESC shape{};
      if (SUCCEEDED(swap->GetDesc(&shape))) {
         gSwapWidth = shape.BufferDesc.Width;
         gSwapHeight = shape.BufferDesc.Height;
      }
      void **table = copy_table(swap);
      if (table == nullptr) {
         gAttached = false;
         return false;
      }
      gSwapchainObjectTable = object_table(swap);
      gSwapchainObject = swap;
      gOriginalPresent = gSwapchainObjectTable[kPresentSlot];
      table[kPresentSlot] = reinterpret_cast<void *>(&hook_present);
      InterlockedExchangePointer(reinterpret_cast<void *volatile *>(swap), static_cast<void *>(table));
      gSwapchainTable = table;
   }

   ComPtr<ID3D11Device> device;
   DXGI_SWAP_CHAIN_DESC chainDesc{};
   if (SUCCEEDED(swap->GetDesc(&chainDesc))) trace("attach: chain readable");
   if (FAILED(swap->GetDevice(__uuidof(ID3D11Device),
         reinterpret_cast<void **>(device.GetAddressOf()))) || !device) {
      return true;
   }
   ComPtr<ID3D11DeviceContext> context;
   device->GetImmediateContext(context.GetAddressOf());
   if (!context) return true;

   void **table = copy_table(context.Get());
   if (table == nullptr) { trace("attach: table copy failed"); return true; }
   void **object = object_table(context.Get());
   tracef("attach: slots setShader=0x%llx om33=0x%llx om34=0x%llx",
      static_cast<unsigned long long>(reinterpret_cast<std::uintptr_t>(object[kSetShaderSlot])),
      static_cast<unsigned long long>(reinterpret_cast<std::uintptr_t>(object[kOMSetSlot])),
      static_cast<unsigned long long>(reinterpret_cast<std::uintptr_t>(object[kOMSetUAVSlot])));
   gOriginalSetShader = object[kSetShaderSlot];
   table[kSetShaderSlot] = reinterpret_cast<void *>(&hook_set_shader);
   gOriginalOMSet = object[kOMSetSlot];
   table[kOMSetSlot] = reinterpret_cast<void *>(&hook_om_set_targets);
   gOriginalOMSetUAV = object[kOMSetUAVSlot];
   if (gOriginalOMSetUAV != nullptr) table[kOMSetUAVSlot] = reinterpret_cast<void *>(&hook_om_set_targets_uavs);
   InterlockedExchangePointer(reinterpret_cast<void *volatile *>(context.Get()), static_cast<void *>(table));
   gContextTable = table;
   gContextObjectTable = object;
   gDevice = device;
   gContext = context;
   gCluster.reset();
   reset_considered_depth();
   return true;
}

// Hooks one factory object.  The client's first factory is the one it uses.
bool attach_factory(IDXGIFactory *factory)
{
   if (factory == nullptr || gFactoryTable != nullptr || overlay_process()) return false;
   void **table = copy_table(factory);
   if (table == nullptr) return false;
   void **object = object_table(factory);
   gOriginalCreateSwapChain = object[kCreateSwapChainSlot];
   gOriginalCreateSwapChainForHwnd = object[kCreateSwapChainForHwndSlot];
   table[kCreateSwapChainSlot] = reinterpret_cast<void *>(&hook_create_swap_chain);
   table[kCreateSwapChainForHwndSlot] = reinterpret_cast<void *>(&hook_create_swap_chain_for_hwnd);
   InterlockedExchangePointer(reinterpret_cast<void *volatile *>(factory), static_cast<void *>(table));
   gFactoryTable = table;
   gFactoryObjectTable = object;
   gFactoryObject = factory;
   return true;
}

template <typename Function>
Function real_export(const char *name)
{
   if (gRealDxgi == nullptr) return nullptr;
   return reinterpret_cast<Function>(reinterpret_cast<void *>(
      GetProcAddress(gRealDxgi, name)));
}

}

namespace prismshade::windows {

// The entry points exist for the loader and for a test host that loads this
// module directly; the hooks install themselves from the DXGI calls below.
bool proxy_attach_swapchain(void *swapchain)
{
   if (swapchain == nullptr || overlay_process()) return false;
   return attach_swapchain(static_cast<IDXGISwapChain *>(swapchain));
}

bool proxy_start(HMODULE self)
{
   std::lock_guard<std::mutex> lock(gStartLock);

   if (gRealDxgi != nullptr) return true;
   (void)self;
   wchar_t path[MAX_PATH]{};
   const UINT length = GetSystemDirectoryW(path, MAX_PATH);
   if (length == 0 || length + 12 >= static_cast<UINT>(MAX_PATH)) return false;
   // The system copy by full path: loading "dxgi.dll" by name would find this
   // module again and recurse.
   wchar_t full[MAX_PATH + 16]{};
   std::memcpy(full, path, static_cast<std::size_t>(length) * sizeof(wchar_t));
   const wchar_t suffix[] = L"\\dxgi.dll";
   std::memcpy(full + length, suffix, sizeof(suffix));
   gRealDxgi = LoadLibraryW(full);
   if (gRealDxgi == nullptr) {
      return false;
   }
   return true;
}

// The real dxgi is loaded on the first export call, never in DllMain: a
// LoadLibrary under the loader lock deadlocks a client that loads this proxy as
// a dependency, which is exactly how Roblox loads its dxgi.
bool proxy_ready()
{
   if (gRealDxgi != nullptr) return true;
   return proxy_start(GetModuleHandleW(nullptr));
}

void proxy_stop()
{
   // The factory table is swapped first and was never put back: unloading with it
   // in place leaves the client's factory vtable pointing into freed memory.
   if (gFactoryObjectTable != nullptr && gFactoryObject != nullptr) {
      InterlockedExchangePointer(reinterpret_cast<void *volatile *>(gFactoryObject),
         static_cast<void *>(gFactoryObjectTable));
      gFactoryObjectTable = nullptr;
      gFactoryObject = nullptr;
   }
   if (gFactoryTable != nullptr) {
      VirtualFree(gFactoryTable, 0, MEM_RELEASE);
      gFactoryTable = nullptr;
   }
   if (gContextObjectTable != nullptr && gContext) {
      InterlockedExchangePointer(reinterpret_cast<void *volatile *>(gContext.Get()),
         static_cast<void *>(gContextObjectTable));
      gContextObjectTable = nullptr;
   }
   if (gContextTable != nullptr) {
      VirtualFree(gContextTable, 0, MEM_RELEASE);
      gContextTable = nullptr;
   }
   if (gSwapchainObjectTable != nullptr && gSwapchainObject.Get() != nullptr) {
      InterlockedExchangePointer(reinterpret_cast<void *volatile *>(gSwapchainObject.Get()),
         static_cast<void *>(gSwapchainObjectTable));
      gSwapchainObjectTable = nullptr;
      gSwapchainObject.Reset();
   }
   if (gSwapchainTable != nullptr) {
      VirtualFree(gSwapchainTable, 0, MEM_RELEASE);
      gSwapchainTable = nullptr;
   }
   prismshade::windows::proxy_effects_shutdown();
   gLastConsideredView.Reset();
   gLastConsideredScore = 0;
   gLastConsideredChainWidth = 0;
   gLastConsideredChainHeight = 0;
   gCandidate.Reset();
   gCandidateScore = 0;
   gCandidateFrame = 0;
   gSampleFrame = 0;
   gDevice.Reset();
   gContext.Reset();
   proxy_depth_close();
   gCluster.reset();
   gAttached = false;
}

}

bool proxy_ready() {
   return prismshade::windows::proxy_start(GetModuleHandleW(nullptr));
}

// The DXGI entry points a client imports.  Each one forwards to the system
// library and hooks the factory it hands back, which is the only way to see the
// swapchain the client creates.  The names here are internal: dxgi.h already
// declares the public ones, so the exported names are attached by dxgi.def.
extern "C" {

HRESULT WINAPI proxy_create_factory(REFIID riid, void **factory)
{
   using Fn = HRESULT(WINAPI *)(REFIID, void **);
   if (!proxy_ready()) return E_FAIL;
   const Fn real = real_export<Fn>("CreateDXGIFactory");
   if (real == nullptr) return E_FAIL;
   const HRESULT result = real(riid, factory);
   if (SUCCEEDED(result) && factory != nullptr && *factory != nullptr) {
      attach_factory(static_cast<IDXGIFactory *>(*factory));
   }
   return result;
}

HRESULT WINAPI proxy_create_factory1(REFIID riid, void **factory)
{
   using Fn = HRESULT(WINAPI *)(REFIID, void **);
   if (!proxy_ready()) return E_FAIL;
   const Fn real = real_export<Fn>("CreateDXGIFactory1");
   if (real == nullptr) return E_FAIL;
   const HRESULT result = real(riid, factory);
   if (SUCCEEDED(result) && factory != nullptr && *factory != nullptr) {
      attach_factory(static_cast<IDXGIFactory *>(*factory));
   }
   return result;
}

HRESULT WINAPI proxy_create_factory2(UINT flags, REFIID riid, void **factory)
{
   using Fn = HRESULT(WINAPI *)(UINT, REFIID, void **);
   if (!proxy_ready()) return E_FAIL;
   const Fn real = real_export<Fn>("CreateDXGIFactory2");
   if (real == nullptr) return E_FAIL;
   const HRESULT result = real(flags, riid, factory);
   if (SUCCEEDED(result) && factory != nullptr && *factory != nullptr) {
      attach_factory(static_cast<IDXGIFactory *>(*factory));
   }
   return result;
}

HRESULT WINAPI proxy_get_debug_interface1(UINT flags, REFIID riid, void **debug)
{
   using Fn = HRESULT(WINAPI *)(UINT, REFIID, void **);
   if (!proxy_ready()) return E_NOINTERFACE;
   const Fn real = real_export<Fn>("DXGIGetDebugInterface1");
   if (real == nullptr) return E_NOINTERFACE;
   return real(flags, riid, debug);
}

HRESULT WINAPI proxy_declare_adapter_removal_support()
{
   using Fn = HRESULT(WINAPI *)();
   if (!proxy_ready()) return E_NOINTERFACE;
   const Fn real = real_export<Fn>("DXGIDeclareAdapterRemovalSupport");
   if (real == nullptr) return E_NOINTERFACE;
   return real();
}

// Roblox resolves D3D11 through the dxgi proxy, as PrismShade's proxy does; a
// dxgi.dll that omits these names leaves the client with no device at all.
HMODULE ensure_d3d11()
{
   static std::mutex lock;
   static HMODULE module = nullptr;
   std::lock_guard<std::mutex> guard(lock);

   if (module == nullptr) {
      wchar_t path[MAX_PATH]{};
      const UINT length = GetSystemDirectoryW(path, MAX_PATH);

      if (length != 0 && length + 12 < MAX_PATH) {
         std::memcpy(path + length, L"\\d3d11.dll", sizeof(L"\\d3d11.dll"));
         module = LoadLibraryW(path);
      }
   }

   return module;
}

HRESULT WINAPI proxy_d3d11_create_device(IDXGIAdapter *adapter, D3D_DRIVER_TYPE driver_type,
   HMODULE software, UINT flags, const D3D_FEATURE_LEVEL *levels, UINT level_count, UINT sdk_version,
   ID3D11Device **device, D3D_FEATURE_LEVEL *level, ID3D11DeviceContext **context)
{
   using Fn = decltype(&D3D11CreateDevice);
   HMODULE module = ensure_d3d11();

   if (module == nullptr) return E_FAIL;
   const Fn real = reinterpret_cast<Fn>(GetProcAddress(module, "D3D11CreateDevice"));

   if (real == nullptr) return E_FAIL;

   return real(adapter, driver_type, software, flags, levels, level_count, sdk_version, device, level,
               context);
}

HRESULT WINAPI proxy_d3d11_create_device_and_swapchain(IDXGIAdapter *adapter, D3D_DRIVER_TYPE driver_type,
   HMODULE software, UINT flags, const D3D_FEATURE_LEVEL *levels, UINT level_count, UINT sdk_version,
   const DXGI_SWAP_CHAIN_DESC *description, IDXGISwapChain **swapchain, ID3D11Device **device,
   D3D_FEATURE_LEVEL *level, ID3D11DeviceContext **context)
{
   using Fn = decltype(&D3D11CreateDeviceAndSwapChain);
   HMODULE module = ensure_d3d11();

   if (module == nullptr) return E_FAIL;
   const Fn real = reinterpret_cast<Fn>(GetProcAddress(module, "D3D11CreateDeviceAndSwapChain"));

   if (real == nullptr) return E_FAIL;

   const HRESULT result = real(adapter, driver_type, software, flags, levels, level_count, sdk_version,
                                description, swapchain, device, level, context);

   if (SUCCEEDED(result) && swapchain != nullptr && *swapchain != nullptr) {
      attach_swapchain(*swapchain);
   }

   return result;
}

// Test seam: runs one sample with whatever depth is bound right now, so the
// shared-surface handoff can be exercised without a real sky pass.  Exported
// only for the self-test; the client never calls it.
// Entry the depth host calls inside the client after LoadLibrary.  Present and
// the shader slot are exchanged on copies of the client's own tables, so this
// writes no code page and allocates nothing in an image region.
extern "C" __declspec(dllexport) void PrismShadeReleaseTargets(void)
{
   prismshade::windows::proxy_effects_release_targets();
}

extern "C" __declspec(dllexport) int PrismShadeDrawMenu(void *backbuffer)
{
   prismshade::windows::proxy_effects_menu(static_cast<ID3D11Texture2D *>(backbuffer));
   return 1;
}

extern "C" __declspec(dllexport) int PrismShadeInitEngine(void *swapchain, void *device, void *context)
{
   return prismshade::windows::proxy_effects_init(static_cast<IDXGISwapChain *>(swapchain),
      static_cast<ID3D11Device *>(device), static_cast<ID3D11DeviceContext *>(context)) ? 1 : 0;
}

extern "C" __declspec(dllexport) void PrismShadeShutdownEngine()
{
   prismshade::windows::proxy_effects_shutdown();
}

__declspec(dllexport) int PrismShadeDrawFrame(void *swapchain, void *device, void *context,
   void *depth, unsigned long long frame)
{
   // Called by the overlay from its own frame loop. No hook, no vtable write, and
   // no work triggered from inside a Present: the engine initialises on the first
   // frame the overlay draws.
   prismshade::windows::proxy_effects_present(static_cast<IDXGISwapChain *>(swapchain),
      static_cast<ID3D11Device *>(device), static_cast<ID3D11DeviceContext *>(context),
      static_cast<ID3D11Texture2D *>(depth), frame);
   return 1;
}

__declspec(dllexport) int PrismShadeDrawFrameTo(void *target, void *depth, unsigned long long frame)
{
   prismshade::windows::proxy_effects_render_to(static_cast<ID3D11Texture2D *>(target),
      static_cast<ID3D11Texture2D *>(depth), frame);
   return 1;
}

__declspec(dllexport) int PrismShadeUsesDepth(void)
{
   return prismshade::windows::proxy_effects_uses_depth() ? 1 : 0;
}

__declspec(dllexport) int PrismShadeAttachSwapchain(void *swapchain)
{
   // Started here, not in DllMain: creating a thread under the loader lock is
   // the deadlock hazard the loader documents against.
   static HANDLE worker = nullptr;
   if (worker == nullptr) {
      worker = CreateThread(nullptr, 0, attach_worker, nullptr, 0, nullptr);
      if (worker != nullptr) CloseHandle(worker);
   }
   return prismshade::windows::proxy_attach_swapchain(swapchain) ? 1 : 0;
}

__declspec(dllexport) int PrismShadeProxySampleNow()
{
   return sample_bound_depth() ? 1 : 0;
}

}

// The loader's entry point.  Only proxy_start runs here: it touches nothing but
// LoadLibraryW, which is safe under the loader lock, and the hooks install
// themselves from the client's own DXGI calls afterwards.
BOOL WINAPI DllMain(HINSTANCE module, DWORD reason, LPVOID)
{
   if (reason == DLL_PROCESS_ATTACH) {
      DisableThreadLibraryCalls(module);
      wchar_t folder[MAX_PATH] = {};
      if (GetTempPathW(MAX_PATH, folder) != 0) {
         std::wstring path = std::wstring(folder) + L"prismshade-proxy-loaded.txt";
         HANDLE file = CreateFileW(path.c_str(), FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                   nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
         if (file != INVALID_HANDLE_VALUE) {
            DWORD written = 0;
            WriteFile(file, "attach\r\n", 8, &written, nullptr);
            CloseHandle(file);
         }
      }
   }
   return TRUE;
}
