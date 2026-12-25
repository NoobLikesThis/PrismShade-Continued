// The internal producer, exercised without an injector.
//
// The stub is loaded, handed a bridge page and a live swapchain exactly as the
// manual mapper hands them over, then the depth record it leaves in the page is
// read back the same way the external host reads it.

#include "../bridge/MSBridgeLayout.h"
#include "../loaders/MSManualMap.h"
#include "../loaders/MSDetectionGuard.h"
#include "../transport/MSDepthPacket.h"

#include <d3d11.h>
#include <dxgi.h>
#include <windows.h>

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iostream>
#include <iterator>
#include <vector>

using prismshade::windows::BridgeSharedDepth;

// ID3D11DeviceContext slots, mirrored from windows/stub/MSDepthStub.cpp (they
// are file-local there).  One block, asserted against the clear anchor, so no
// later edit can move one number alone - the old table was one low for the
// whole OM family (32/33/52 instead of 33/34/53).
namespace slots {
constexpr std::size_t kOMSetRenderTargets = 33;
constexpr std::size_t kOMSetRenderTargetsAndUavs = 34;
constexpr std::size_t kClearUnorderedAccessViewFloat = 52;
constexpr std::size_t kClearDepthStencilView = 53;
constexpr std::size_t kOMGetRenderTargets = 89;
// ID3D11DeviceContext1 reaches slot 131; the stub copies 160 entries.
constexpr std::size_t kContext1LastSlot = 131;
constexpr std::size_t kTableSlots = 160;
static_assert(kOMSetRenderTargets == kClearDepthStencilView - 20,
   "OMSetRenderTargets is 20 slots before ClearDepthStencilView");
static_assert(kOMSetRenderTargetsAndUavs == kOMSetRenderTargets + 1,
   "the UAV variant follows OMSetRenderTargets");
static_assert(kClearDepthStencilView == 53, "ClearDepthStencilView is ID3D11DeviceContext slot 53");
static_assert(kTableSlots > kContext1LastSlot, "the copied table covers ID3D11DeviceContext1");
} // namespace slots

static void require(bool value, const char *message)
{
   if (!value) {
      std::cerr << message << "\n";
      std::exit(1);
   }
}

static const wchar_t *kWindowClass = L"PrismShadeStubSelfTest";

static LRESULT CALLBACK window_proc(HWND window, UINT message, WPARAM wparam, LPARAM lparam)
{
   return DefWindowProcW(window, message, wparam, lparam);
}

int main(int argc, char **argv)
{
   std::setvbuf(stdout, nullptr, _IONBF, 0);
   if (argc < 2) {
      std::cerr << "usage: stub_self_test <path to PrismShadeDepthStub.dll>\n";
      return 2;
   }
   wchar_t path[MAX_PATH]{};
   MultiByteToWideChar(CP_UTF8, 0, argv[1], -1, path, MAX_PATH);

   // The disguised map makes each code section's pages private; Hyperion's
   // YARA pass walks executable regions of 0xA000 bytes or more.  Fail the
   // build's own self-test before a regression can reach a live client.
   {
      std::ifstream file(path, std::ios::binary);
      std::vector<std::uint8_t> image((std::istreambuf_iterator<char>(file)),
         std::istreambuf_iterator<char>());
      std::uint32_t widest = 0;
      std::uint32_t offender = 0;
      require(!prismshade::windows::detection::image_executable_over_floor(
                image.data(), image.size(), &widest, &offender),
         "the stub must keep every executable section under Hyperion's 0xA000 floor");
      std::printf("STUB exec widest=0x%x floor=0x%llx\n",
         static_cast<unsigned>(widest),
         static_cast<unsigned long long>(prismshade::windows::detection::kExecutableFloor));
   }

   const HMODULE stub = LoadLibraryW(path);
   if (stub == nullptr) {
      std::printf("STUB load failed error=%lu\n", static_cast<unsigned long>(GetLastError()));
      return 1;
   }
   using Begin = DWORD(WINAPI *)(void *);
   using SampleNow = int(WINAPI *)();
   const auto begin = reinterpret_cast<Begin>(reinterpret_cast<void *>(GetProcAddress(stub, "DxCacheBegin")));
   const auto sampleNow = reinterpret_cast<SampleNow>(
      reinterpret_cast<void *>(GetProcAddress(stub, "MsDxProbeSampleOnce")));
   require(begin != nullptr, "The stub must export the manual-map entry");
   require(sampleNow != nullptr, "The stub must export the sample seam");

   // The bridge page: one whole page, clear of the key slot and the record.
   constexpr std::size_t kBridgeBytes = 8192;
   auto *bridge = static_cast<unsigned char *>(VirtualAlloc(nullptr, kBridgeBytes,
      MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
   require(bridge != nullptr, "The bridge page must be allocatable");
   const std::uint64_t key = 0x5A17C0DE12345678ULL;
   std::memcpy(bridge + prismshade::windows::BridgeKeyOffset, &key, sizeof(key));

   WNDCLASSW windowClass{};
   windowClass.lpfnWndProc = window_proc;
   windowClass.hInstance = GetModuleHandleW(nullptr);
   windowClass.lpszClassName = kWindowClass;
   RegisterClassW(&windowClass);
   const HWND window = CreateWindowExW(0, kWindowClass, L"stub self test", WS_OVERLAPPEDWINDOW,
      0, 0, 640, 360, nullptr, nullptr, windowClass.hInstance, nullptr);
   require(window != nullptr, "The test window must exist");

   DXGI_SWAP_CHAIN_DESC description{};
   description.BufferCount = 2;
   description.BufferDesc.Width = 640;
   description.BufferDesc.Height = 360;
   description.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
   description.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
   description.OutputWindow = window;
   description.SampleDesc.Count = 1;
   description.Windowed = TRUE;

   ID3D11Device *device = nullptr;
   ID3D11DeviceContext *context = nullptr;
   IDXGISwapChain *swapchain = nullptr;
   HRESULT result = D3D11CreateDeviceAndSwapChain(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0,
      nullptr, 0, D3D11_SDK_VERSION, &description, &swapchain, &device, nullptr, &context);
   if (FAILED(result)) {
      std::printf("STUB device hr=0x%08lx (no GPU in this session?)\n", static_cast<unsigned long>(result));
      return 3;
   }

   prismshade::windows::ManualMapArg argument{};
   argument.structSize = sizeof(prismshade::windows::ManualMapArg);
   argument.bridgeBase = reinterpret_cast<DWORD64>(bridge);
   argument.bridgeSize = static_cast<DWORD>(kBridgeBytes);
   argument.swapchainObject = reinterpret_cast<DWORD64>(swapchain);
   // The detour needs a trampoline within rel32 range of the entry it patches,
   // exactly as the mapper allocates one for the client.  Without it the stub
   // fails closed on purpose (stage 7), so the test supplies one.
   void **vtable = *reinterpret_cast<void ***>(swapchain);
   require(vtable != nullptr && vtable[8] != nullptr, "The swapchain must expose Present");
   auto *present = reinterpret_cast<unsigned char *>(vtable[8]);
   unsigned char *trampoline = nullptr;
   for (std::intptr_t delta = 0x10000; delta < 0x70000000 && trampoline == nullptr;
        delta += 0x10000) {
      for (int direction = 1; direction >= -1 && trampoline == nullptr; direction -= 2) {
         auto *candidate = present + (direction > 0 ? delta : -delta);
         trampoline = static_cast<unsigned char *>(VirtualAlloc(candidate, 65536,
            MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE));
      }
   }
   require(trampoline != nullptr, "A trampoline must be allocatable near Present");
   argument.hookTargets[0] = reinterpret_cast<DWORD64>(present);
   argument.trampolineBase = reinterpret_cast<DWORD64>(trampoline);
   argument.trampolineSize = 65536;
   // The live host leaves this zero so the image touches nothing of the client's;
   // the self-test is here to prove the hook works, so it asks for it.
   argument.patchSwapchain = 1;
   // The stub reads the page protection and refuses to write read-only code, the
   // same way it refuses inside a guarded client.  The mapper flips this page
   // before entry, so the self-test does the same and then proves the patch.
   DWORD presentOldProtect = 0;
   require(VirtualProtect(present, 8, PAGE_EXECUTE_READWRITE, &presentOldProtect) != 0,
      "Present must be made writable before the entry reads its protection");
   const DWORD entry = begin(&argument);
   if (entry != ERROR_SUCCESS) {
      std::printf("STUB entry failed stage=%lu\n", static_cast<unsigned long>(argument.stage));
   }
   require(entry == ERROR_SUCCESS, "The entry must install the swapchain hook");
   std::printf("STUB entry ok stage=%lu\n", static_cast<unsigned long>(argument.stage));

   // One Present installs the context hook; the record appears after a sample.
   require(SUCCEEDED(swapchain->Present(0, 0)), "The hooked Present must reach the real one");

   D3D11_TEXTURE2D_DESC depthDescription{};
   depthDescription.Width = 640;
   depthDescription.Height = 360;
   depthDescription.MipLevels = 1;
   depthDescription.ArraySize = 1;
   depthDescription.Format = DXGI_FORMAT_D32_FLOAT;
   depthDescription.SampleDesc.Count = 1;
   depthDescription.Usage = D3D11_USAGE_DEFAULT;
   depthDescription.BindFlags = D3D11_BIND_DEPTH_STENCIL;
   ID3D11Texture2D *depthTexture = nullptr;
   ID3D11DepthStencilView *depthView = nullptr;
   require(SUCCEEDED(device->CreateTexture2D(&depthDescription, nullptr, &depthTexture)),
      "The test depth texture must be created");
   require(SUCCEEDED(device->CreateDepthStencilView(depthTexture, nullptr, &depthView)),
      "The test depth view must be created");
   context->OMSetRenderTargets(0, nullptr, depthView);

   require(sampleNow() == 1, "A bound scene-sized depth surface must be published");

   const auto *record = reinterpret_cast<const volatile BridgeSharedDepth *>(
      bridge + prismshade::windows::BridgeSharedOffset);
   const std::uint64_t sequence = record->sequence;
   require(sequence != 0 && (sequence & 1U) == 0, "The record must be written whole");
   const std::uint64_t handle = prismshade::windows::bridge_field(record->handle, key,
      prismshade::windows::BridgeLaneSharedHandle);
   const std::uint32_t width = prismshade::windows::bridge_field32(record->width, key,
      prismshade::windows::BridgeLaneSharedWidth);
   const std::uint32_t height = prismshade::windows::bridge_field32(record->height, key,
      prismshade::windows::BridgeLaneSharedHeight);
   require(handle != 0, "The record must carry a shared handle");
   require(width == 640 && height == 360, "The record must describe the depth surface");
   std::printf("STUB record size=%ux%u handle=%llu\n", width, height,
      static_cast<unsigned long long>(handle));

   // The consumer side: a second device opens the handle and gets the shape.
   ID3D11Device *consumer = nullptr;
   ID3D11DeviceContext *consumerContext = nullptr;
   require(SUCCEEDED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, nullptr, 0,
      D3D11_SDK_VERSION, &consumer, nullptr, &consumerContext)), "The consumer device must be created");
   ID3D11Texture2D *opened = nullptr;
   require(SUCCEEDED(consumer->OpenSharedResource(reinterpret_cast<HANDLE>(
      static_cast<std::uintptr_t>(handle)), __uuidof(ID3D11Texture2D),
      reinterpret_cast<void **>(&opened))), "The consumer must open the shared depth texture");
   D3D11_TEXTURE2D_DESC openedDescription{};
   opened->GetDesc(&openedDescription);
   require(openedDescription.Width == width && openedDescription.Height == height,
      "The consumer's texture must match the record");
   std::printf("STUB consumer opened %ux%u\n", openedDescription.Width, openedDescription.Height);

   // The trampoline seam: a real entry must build, an unreadable one must refuse
   // with stage 67 and no crash.  This is the guard the 22:55 crash needed.
   using Probe = int(WINAPI *)(void *, void *, unsigned long, unsigned long *);
   const auto probe = reinterpret_cast<Probe>(reinterpret_cast<void *>(
      GetProcAddress(stub, "MsDxProbeTrampoline")));
   require(probe != nullptr, "The stub must export the trampoline probe");
   auto *trampolinePage = static_cast<unsigned char *>(VirtualAlloc(nullptr, 65536,
      MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE));
   require(trampolinePage != nullptr, "A probe page must be allocatable");
   void **contextTable = *reinterpret_cast<void ***>(context);
   require(contextTable != nullptr && contextTable[slots::kOMSetRenderTargets] != nullptr,
      "The context must expose OMSetRenderTargets");
   unsigned long probeStage = 0;
   require(probe(contextTable[slots::kOMSetRenderTargets], trampolinePage, 65536, &probeStage) == 1,
      "A real OMSetRenderTargets entry must build a trampoline");
   auto *dead = static_cast<unsigned char *>(VirtualAlloc(nullptr, 4096,
      MEM_RESERVE, PAGE_NOACCESS));
   require(dead != nullptr, "An unreadable page must be reservable");
   probeStage = 0;
   require(probe(dead, trampolinePage, 65536, &probeStage) == 0 && probeStage == 67,
      "An unreadable entry must refuse with stage 67 instead of faulting");
   std::printf("STUB trampoline probe: real=built unreadable=refused stage=%lu\n", probeStage);

   // The slot table is the contract the whole capture rests on.  The getter is
   // the oracle for the setter: whatever slot 33 wrote, slot 89 reads back.
   using OMSet = void(STDMETHODCALLTYPE *)(ID3D11DeviceContext *, UINT,
      ID3D11RenderTargetView *const *, ID3D11DepthStencilView *);
   using OMGet = void(STDMETHODCALLTYPE *)(ID3D11DeviceContext *, UINT,
      ID3D11RenderTargetView **, ID3D11DepthStencilView **);
   reinterpret_cast<OMSet>(contextTable[slots::kOMSetRenderTargets])(context, 0, nullptr,
      depthView);
   ID3D11RenderTargetView *readTargets[1] = {};
   ID3D11DepthStencilView *readDepth = nullptr;
   reinterpret_cast<OMGet>(contextTable[slots::kOMGetRenderTargets])(context, 1, readTargets,
      &readDepth);
   require(readDepth == depthView,
      "OMGetRenderTargets must see the depth view OMSetRenderTargets bound");
   if (readDepth != nullptr) readDepth->Release();
   if (readTargets[0] != nullptr) readTargets[0]->Release();

   // The stub's own clear anchor, published through the OM record export: if
   // the stub read slot 52 (ClearUnorderedAccessViewFloat) this word would hold
   // that entry instead, which is exactly the old one-low regression.
   using OmRecord = void(STDMETHODCALLTYPE *)(ID3D11DeviceContext *, UINT,
      ID3D11RenderTargetView *const *, ID3D11DepthStencilView *, UINT, UINT,
      ID3D11UnorderedAccessView *const *, const UINT *);
   const auto omRecord = reinterpret_cast<OmRecord>(reinterpret_cast<void *>(
      GetProcAddress(stub, "DxCacheOmRecord")));
   require(omRecord != nullptr, "The stub must export the OM record seam");
   using PsHook = void(STDMETHODCALLTYPE *)(ID3D11DeviceContext *, ID3D11PixelShader *,
      ID3D11ClassInstance *const *, UINT);
   const auto psHook = reinterpret_cast<PsHook>(reinterpret_cast<void *>(
      GetProcAddress(stub, "DxCachePsHook")));
   require(psHook != nullptr, "The stub must export the PSSetShader boundary seam");
   const auto bridge_word = [bridge](std::uintptr_t offset) {
      return *reinterpret_cast<volatile std::uint64_t *>(bridge + offset);
   };
   omRecord(context, 0, nullptr, depthView, 0, 0, nullptr, nullptr);
   require(bridge_word(::psbridge::kOmRecordDsv)
         == static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(depthView)),
      "The OM record seam must publish the depth view it was handed");
   require(bridge_word(::psbridge::kOmClear)
         == static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(
               contextTable[slots::kClearDepthStencilView])),
      "The stub's clear anchor must be slot 53");
   require(contextTable[slots::kClearUnorderedAccessViewFloat]
         != contextTable[slots::kClearDepthStencilView],
      "Slot 52 is the UAV clear, not the depth clear");

   // Slot 53 really is ClearDepthStencilView: clear a depth target through the
   // table and read the value back.
   D3D11_TEXTURE2D_DESC clearDescription{};
   clearDescription.Width = 64;
   clearDescription.Height = 64;
   clearDescription.MipLevels = 1;
   clearDescription.ArraySize = 1;
   clearDescription.Format = DXGI_FORMAT_R32_TYPELESS;
   clearDescription.SampleDesc.Count = 1;
   clearDescription.Usage = D3D11_USAGE_DEFAULT;
   clearDescription.BindFlags = D3D11_BIND_DEPTH_STENCIL;
   ID3D11Texture2D *clearTexture = nullptr;
   require(SUCCEEDED(device->CreateTexture2D(&clearDescription, nullptr, &clearTexture)),
      "The clear depth texture must be created");
   D3D11_DEPTH_STENCIL_VIEW_DESC clearViewDescription{};
   clearViewDescription.Format = DXGI_FORMAT_D32_FLOAT;
   clearViewDescription.ViewDimension = D3D11_DSV_DIMENSION_TEXTURE2D;
   ID3D11DepthStencilView *clearView = nullptr;
   require(SUCCEEDED(device->CreateDepthStencilView(clearTexture, &clearViewDescription,
         &clearView)), "The clear depth view must be created");
   D3D11_TEXTURE2D_DESC stagingDescription = clearDescription;
   stagingDescription.Format = DXGI_FORMAT_R32_FLOAT;
   stagingDescription.Usage = D3D11_USAGE_STAGING;
   stagingDescription.BindFlags = 0;
   stagingDescription.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
   ID3D11Texture2D *staging = nullptr;
   require(SUCCEEDED(device->CreateTexture2D(&stagingDescription, nullptr, &staging)),
      "The depth readback texture must be created");
   using ClearDepth = void(STDMETHODCALLTYPE *)(ID3D11DeviceContext *,
      ID3D11DepthStencilView *, UINT, FLOAT, UINT8);
   reinterpret_cast<ClearDepth>(contextTable[slots::kClearDepthStencilView])(context, clearView,
      D3D11_CLEAR_DEPTH, 0.25f, 0);
   context->CopyResource(staging, clearTexture);
   D3D11_MAPPED_SUBRESOURCE mapped{};
   require(SUCCEEDED(context->Map(staging, 0, D3D11_MAP_READ, 0, &mapped)),
      "The cleared depth must be readable");
   const float cleared = *static_cast<const float *>(mapped.pData);
   context->Unmap(staging, 0);
   require(std::fabs(cleared - 0.25f) < 1e-5f,
      "ClearDepthStencilView at slot 53 must write the requested depth");
   std::printf("STUB slots: om=%zu/%zu clear=%zu readback=%.3f\n",
      slots::kOMSetRenderTargets, slots::kOMSetRenderTargetsAndUavs,
      slots::kClearDepthStencilView, static_cast<double>(cleared));

   // Under-UI scene service hardening: a ready=0 transition and a scene shape
   // change both have to abandon the single in-flight request, or the service
   // wedges with every later publish blocked behind it.
   {
      auto bridge_word_mut = [bridge](std::uintptr_t offset) {
         return reinterpret_cast<volatile std::uint64_t *>(bridge + offset);
      };

      auto make_scene_pair = [&](UINT width, UINT height, ID3D11RenderTargetView **rtv,
         ID3D11DepthStencilView **dsv) {
         D3D11_TEXTURE2D_DESC colour{};
         colour.Width = width;
         colour.Height = height;
         colour.MipLevels = 1;
         colour.ArraySize = 1;
         colour.Format = DXGI_FORMAT_R10G10B10A2_UNORM;
         colour.SampleDesc.Count = 1;
         colour.Usage = D3D11_USAGE_DEFAULT;
         colour.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
         ID3D11Texture2D *colourTexture = nullptr;
         require(SUCCEEDED(device->CreateTexture2D(&colour, nullptr, &colourTexture)),
            "The under-UI scene colour must be created");
         require(SUCCEEDED(device->CreateRenderTargetView(colourTexture, nullptr, rtv)),
            "The under-UI scene RTV must be created");
         D3D11_TEXTURE2D_DESC depth{};
         depth.Width = width;
         depth.Height = height;
         depth.MipLevels = 1;
         depth.ArraySize = 1;
         depth.Format = DXGI_FORMAT_D32_FLOAT;
         depth.SampleDesc.Count = 1;
         depth.Usage = D3D11_USAGE_DEFAULT;
         depth.BindFlags = D3D11_BIND_DEPTH_STENCIL;
         ID3D11Texture2D *depthTexture = nullptr;
         require(SUCCEEDED(device->CreateTexture2D(&depth, nullptr, &depthTexture)),
            "The under-UI scene depth must be created");
         require(SUCCEEDED(device->CreateDepthStencilView(depthTexture, nullptr, dsv)),
            "The under-UI scene DSV must be created");
      };
      auto bind = [&](ID3D11RenderTargetView *rtv, ID3D11DepthStencilView *dsv) {
         omRecord(context, 1, &rtv, dsv, 0, 0, nullptr, nullptr);
      };
      ID3D11RenderTargetView *sceneRtv = nullptr;
      ID3D11DepthStencilView *sceneDsv = nullptr;
      make_scene_pair(640, 360, &sceneRtv, &sceneDsv);
      D3D11_TEXTURE2D_DESC postDesc{};
      postDesc.Width = 640;
      postDesc.Height = 360;
      postDesc.MipLevels = 1;
      postDesc.ArraySize = 1;
      postDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
      postDesc.SampleDesc.Count = 1;
      postDesc.Usage = D3D11_USAGE_DEFAULT;
      postDesc.BindFlags = D3D11_BIND_RENDER_TARGET;
      ID3D11Texture2D *postTexture = nullptr;
      ID3D11RenderTargetView *postRtv = nullptr;
      require(SUCCEEDED(device->CreateTexture2D(&postDesc, nullptr, &postTexture))
         && SUCCEEDED(device->CreateRenderTargetView(postTexture, nullptr, &postRtv)),
         "The under-UI depthless target must be created");

      *bridge_word_mut(::psbridge::kUnderUi) = 1;
      *bridge_word_mut(::psbridge::kUnderUiHeartbeat) = GetTickCount64();
      volatile std::uint64_t *sceneWords = bridge_word_mut(::psbridge::kUnderUiScene);
      for (int i = 0; i < 8; ++i) sceneWords[i] = 0;
      sceneWords[7] = 1;   // overlay reports ready
      bind(sceneRtv, sceneDsv);
      bind(postRtv, nullptr);
      require(sceneWords[0] == 0,
         "A depthless composite bind alone must not publish before the boundary");
      psHook(context, nullptr, nullptr, 0);   // composite pass shader
      require(sceneWords[0] == 0,
         "The first shader after the composite bind is the composite pass");
      // The UI pass re-binds the same target before setting its shader; the
      // candidate must survive without restarting the shader count.
      bind(postRtv, nullptr);
      psHook(context, nullptr, nullptr, 0);   // first UI shader
      require(sceneWords[0] == 1, "Under-UI must publish the pre-UI composite request");
      require(sceneWords[4] == 640 && sceneWords[5] == 360
            && sceneWords[6] == DXGI_FORMAT_R8G8B8A8_UNORM,
         "The under-UI request must describe the pre-UI display composite");

      // The pending-slot abandonment paths (ready=0, shape change, timeout) are
      // covered by the under-UI handshake assertions in the overlay test lane;
      // this brings the shared pair up on a real device and proves publication.
      *bridge_word_mut(::psbridge::kUnderUi) = 0;
      omRecord(context, 0, nullptr, nullptr, 0, 0, nullptr, nullptr);
      std::printf("STUB under-ui handshake: requests=%llu size=%ux%u\n",
         static_cast<unsigned long long>(sceneWords[0]),
         static_cast<unsigned>(sceneWords[4]), static_cast<unsigned>(sceneWords[5]));
   }

   std::printf("Manual-map depth stub controls passed\n");
   return 0;
}
