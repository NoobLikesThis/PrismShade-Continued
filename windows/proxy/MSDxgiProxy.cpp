#include <windows.h>
#include <psapi.h>
#pragma comment(lib, "psapi.lib")
#include <string>
#include <cstdarg>
#include <cstdio>
#include "MSDxgiProxy.h"

#include "MSSkyCluster.h"
#include "MSProxyDepth.h"

#include <d3d11.h>
#include <dxgi.h>
#include <dxgi1_2.h>
#include <wrl/client.h>

#include <atomic>
#include <cstdint>
#include <cstring>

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
std::atomic<bool> gStarted{false};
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

void **gSwapchainTable = nullptr;
void **gSwapchainObjectTable = nullptr;
void *gOriginalPresent = nullptr;

void **gFactoryTable = nullptr;
void **gFactoryObjectTable = nullptr;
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
void consider_depth(ID3D11DepthStencilView *view)
{
   if (view == nullptr || !gDevice) return;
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
   const UINT chainWidth = gSwapWidth.load(std::memory_order_relaxed);
   const UINT chainHeight = gSwapHeight.load(std::memory_order_relaxed);
   swapWidth = chainWidth != 0 ? chainWidth : description.Width;
   swapHeight = chainHeight != 0 ? chainHeight : description.Height;
   const int score = depth_score(description, swapWidth, swapHeight);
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

// The host's section is the first choice; this is the fallback that needs no
// host at all.  The last attempt attached a 640x360 chain - Roblox keeps small
// ones for thumbnails - and every depth view it bound scored as an exact shape
// match at that size, which is why the map was a postage stamp.  The scan looks
// for chains by their table (Present must be live dxgi code), reads each one's
// desc and keeps the largest, so the scene chain wins over a thumbnail.
struct Candidate {
   IDXGISwapChain *chain = nullptr;
   unsigned long long area = 0;
};

bool table_is_dxgi_code(void **table)
{
   if (table == nullptr || gRealDxgi == nullptr) return false;
   MODULEINFO info{};
   if (!GetModuleInformation(GetCurrentProcess(), gRealDxgi, &info, sizeof(info))) return false;
   const auto base = reinterpret_cast<std::uintptr_t>(info.lpBaseOfDll);
   const auto end = base + info.SizeOfImage;
   const auto present = reinterpret_cast<std::uintptr_t>(table[8]);
   return present >= base && present < end;
}

void consider_chain(void *object, Candidate &best)
{
   if (object == nullptr) return;
   __try {
      auto *chain = static_cast<IDXGISwapChain *>(object);
      void **table = *reinterpret_cast<void ***>(chain);
      if (!table_is_dxgi_code(table)) return;
      DXGI_SWAP_CHAIN_DESC description{};
      if (FAILED(chain->GetDesc(&description))) return;
      const unsigned long long area = static_cast<unsigned long long>(description.BufferDesc.Width)
         * description.BufferDesc.Height;
      if (area > best.area) {
         best.chain = chain;
         best.area = area;
      }
   } __except (EXCEPTION_EXECUTE_HANDLER) {
   }
}

Candidate scan_for_chain()
{
   Candidate best;
   const std::uint64_t deadline = GetTickCount64() + 4000;
   std::uintptr_t address = 0x10000;
   SYSTEM_INFO system{};
   GetSystemInfo(&system);
   const auto limit = reinterpret_cast<std::uintptr_t>(system.lpMaximumApplicationAddress);
   std::size_t scanned = 0;
   while (address < limit && best.chain == nullptr && GetTickCount64() < deadline) {
      MEMORY_BASIC_INFORMATION info{};
      if (VirtualQuery(reinterpret_cast<void *>(address), &info, sizeof(info)) == 0) {
         address += 0x10000;
         continue;
      }
      const auto base = reinterpret_cast<std::uintptr_t>(info.BaseAddress);
      const auto size = static_cast<std::uintptr_t>(info.RegionSize);
      const DWORD protect = info.Protect & 0xFF;
      const bool readable = info.State == MEM_COMMIT && (info.Protect & PAGE_GUARD) == 0
         && (protect == PAGE_READWRITE || protect == PAGE_READONLY || protect == PAGE_WRITECOPY);
      if (readable && size <= 256ull * 1024 * 1024) {
         const std::size_t step = sizeof(void *);
         for (std::uintptr_t at = base; at + step <= base + size; at += step) {
            ++scanned;
            consider_chain(*reinterpret_cast<void **>(at), best);
            if (best.chain != nullptr) break;
         }
      }
      address = base + size;
   }
   tracef("scan: done scanned=%llu chain=%p area=%llu",
      static_cast<unsigned long long>(scanned), static_cast<void *>(best.chain), best.area);
   return best;
}

DWORD WINAPI attach_worker(void *)
{
   const std::uint64_t deadline = GetTickCount64() + 30000;
   while (GetTickCount64() < deadline) {
      wchar_t name[96]{};
      attach_request_name(name);
      HANDLE section = OpenFileMappingW(FILE_MAP_READ, FALSE, name);
      if (section != nullptr) {
         trace("worker: request section found");
         auto *request = static_cast<const AttachRequest *>(
            MapViewOfFile(section, FILE_MAP_READ, 0, 0, sizeof(AttachRequest)));
         if (request != nullptr) {
            const std::uint64_t magic = request->magic;
            const std::uint64_t swapchain = request->swapchain;
            UnmapViewOfFile(request);
            CloseHandle(section);
            if (magic == kAttachMagic && swapchain != 0) {
               tracef("worker: magic ok swapchain=0x%llx", static_cast<unsigned long long>(swapchain));
               // A chain the host found can still be a thumbnail: the last run
               // attached 640x360 and every depth view then matched that shape.
               // Anything smaller than 720p is treated as the wrong chain.
               unsigned long long area = 0;
               __try {
                  DXGI_SWAP_CHAIN_DESC description{};
                  auto *chain = reinterpret_cast<IDXGISwapChain *>(swapchain);
                  if (SUCCEEDED(chain->GetDesc(&description))) {
                     area = static_cast<unsigned long long>(description.BufferDesc.Width)
                        * description.BufferDesc.Height;
                  }
               } __except (EXCEPTION_EXECUTE_HANDLER) {
                  area = 0;
               }
               tracef("worker: handed chain area=%llu", area);
               if (area < 1280ull * 720ull) {
                  trace("worker: handed chain too small, scanning instead");
                  break;
               }
               const bool attached = attach_swapchain(reinterpret_cast<IDXGISwapChain *>(swapchain));
               tracef("worker: attach=%d", attached ? 1 : 0);
               if (attached) return 0;
            } else {
               tracef("worker: magic=%llu swapchain=0x%llx not ready",
                  static_cast<unsigned long long>(magic),
                  static_cast<unsigned long long>(swapchain));
            }
         } else {
            CloseHandle(section);
         }
      }
      Sleep(50);
   }
   // No section within the window - the handoff is invisible to this process for
   // whatever reason - so find the chain here instead.  Read-only, bounded to
   // four seconds, and the largest chain wins.
   trace("worker: no section, scanning");
   const Candidate found = scan_for_chain();
   if (found.chain != nullptr && attach_swapchain(found.chain)) {
      tracef("worker: attached by scan chain=%p area=%llu", static_cast<void *>(found.chain),
         found.area);
      return 0;
   }
   trace("worker: scan found nothing attachable");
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

void STDMETHODCALLTYPE hook_set_shader(ID3D11DeviceContext *context, ID3D11PixelShader *shader,
   ID3D11ClassInstance *const *classInstances, UINT classInstanceCount)
{
   const auto original = reinterpret_cast<SetShaderFn>(gOriginalSetShader);
   if (original != nullptr) original(context, shader, classInstances, classInstanceCount);

   // The return address is the client's own code — exactly the call site the
   // sky-pass cluster is built from.
   void *caller = PS_RETURN_ADDRESS();
   if (caller == nullptr) return;
   HMODULE owner = nullptr;
   if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS
         | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
         reinterpret_cast<LPCWSTR>(caller), &owner) || owner == nullptr) {
      return;
   }
   prismshade::windows::ShaderCallSite site{};
   site.module = reinterpret_cast<std::uintptr_t>(owner);
   site.rva = static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(caller)
      - reinterpret_cast<std::uintptr_t>(owner));
   site.milliseconds = GetTickCount64();
   // The cluster still rides the shader slot; the capture does not.  Sampling the
   // bound view here is what published a shadow cascade as depth.
   (void)gCluster.observe(site);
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
   if (original != nullptr) return original(swap, interval, flags);
   return DXGI_ERROR_INVALID_CALL;
}

// Exchanges a swapchain's table for ours so Present and the shader hook can be
// installed, and remembers the client's table for teardown.
bool attach_swapchain(IDXGISwapChain *swap);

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
   if (swap == nullptr) return false;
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
      gOriginalPresent = gSwapchainObjectTable[kPresentSlot];
      table[kPresentSlot] = reinterpret_cast<void *>(&hook_present);
      InterlockedExchangePointer(reinterpret_cast<void *volatile *>(swap), static_cast<void *>(table));
      gSwapchainTable = table;
   }

   ComPtr<ID3D11Device> device;
   if (SUCCEEDED(swap->GetDesc(nullptr))) trace("attach: chain readable");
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
   return true;
}

// Hooks one factory object.  The client's first factory is the one it uses.
bool attach_factory(IDXGIFactory *factory)
{
   if (factory == nullptr || gFactoryTable != nullptr) return false;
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
   if (swapchain == nullptr) return false;
   return attach_swapchain(static_cast<IDXGISwapChain *>(swapchain));
}

bool proxy_start(HMODULE self)
{
   if (gStarted.exchange(true)) return true;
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
   return gRealDxgi != nullptr;
}

void proxy_stop()
{
   if (gContextObjectTable != nullptr && gContext) {
      InterlockedExchangePointer(reinterpret_cast<void *volatile *>(gContext.Get()),
         static_cast<void *>(gContextObjectTable));
      gContextObjectTable = nullptr;
   }
   if (gContextTable != nullptr) {
      VirtualFree(gContextTable, 0, MEM_RELEASE);
      gContextTable = nullptr;
   }
   if (gSwapchainTable != nullptr) {
      VirtualFree(gSwapchainTable, 0, MEM_RELEASE);
      gSwapchainTable = nullptr;
   }
   gDevice.Reset();
   gContext.Reset();
   proxy_depth_close();
   gCluster.reset();
   gAttached = false;
}

}

// The DXGI entry points a client imports.  Each one forwards to the system
// library and hooks the factory it hands back, which is the only way to see the
// swapchain the client creates.  The names here are internal: dxgi.h already
// declares the public ones, so the exported names are attached by dxgi.def.
extern "C" {

HRESULT WINAPI proxy_create_factory(REFIID riid, void **factory)
{
   using Fn = HRESULT(WINAPI *)(REFIID, void **);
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
   const Fn real = real_export<Fn>("DXGIGetDebugInterface1");
   if (real == nullptr) return E_NOINTERFACE;
   return real(flags, riid, debug);
}

HRESULT WINAPI proxy_declare_adapter_removal_support()
{
   using Fn = HRESULT(WINAPI *)();
   const Fn real = real_export<Fn>("DXGIDeclareAdapterRemovalSupport");
   if (real == nullptr) return E_NOINTERFACE;
   return real();
}

// Test seam: runs one sample with whatever depth is bound right now, so the
// shared-surface handoff can be exercised without a real sky pass.  Exported
// only for the self-test; the client never calls it.
// Entry the depth host calls inside the client after LoadLibrary.  Present and
// the shader slot are exchanged on copies of the client's own tables, so this
// writes no code page and allocates nothing in an image region.
__declspec(dllexport) int PrismShadeAttachSwapchain(void *swapchain)
{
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
      prismshade::windows::proxy_start(module);
      // The host created the request section before loading this module, so the
      // swapchain it already found is waiting here; no remote call is needed.
      HANDLE worker = CreateThread(nullptr, 0, attach_worker, nullptr, 0, nullptr);
      if (worker != nullptr) CloseHandle(worker);
   }
   return TRUE;
}
