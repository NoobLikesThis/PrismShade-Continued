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

HMODULE gRealDxgi = nullptr;
std::atomic<bool> gStarted{false};
std::atomic<bool> gAttached{false};
std::atomic<std::uint64_t> gFrame{0};

// The direct PSSetShader/Present slots, flat rather than bound to one capture,
// because every write happens on the client's render thread and the reader is
// the same thread.
ComPtr<ID3D11Device> gDevice;
ComPtr<ID3D11DeviceContext> gContext;
void **gContextTable = nullptr;
void **gContextObjectTable = nullptr;
void *gOriginalSetShader = nullptr;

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
   if (!gCluster.observe(site)) return;
   sample_bound_depth();
}

HRESULT STDMETHODCALLTYPE hook_present(IDXGISwapChain *swap, UINT interval, UINT flags)
{
   // Present is the frame boundary, so the published frame number always lands
   // on a frame the overlay can order against its own.
   gFrame.fetch_add(1, std::memory_order_relaxed);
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
   if (FAILED(swap->GetDevice(__uuidof(ID3D11Device),
         reinterpret_cast<void **>(device.GetAddressOf()))) || !device) {
      return true;
   }
   ComPtr<ID3D11DeviceContext> context;
   device->GetImmediateContext(context.GetAddressOf());
   if (!context) return true;

   void **table = copy_table(context.Get());
   if (table == nullptr) return true;
   void **object = object_table(context.Get());
   gOriginalSetShader = object[kSetShaderSlot];
   table[kSetShaderSlot] = reinterpret_cast<void *>(&hook_set_shader);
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
   }
   return TRUE;
}
