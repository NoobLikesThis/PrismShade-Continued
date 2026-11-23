// The internal producer, exercised without an injector.
//
// The stub is loaded, handed a bridge page and a live swapchain exactly as the
// manual mapper hands them over, then the depth record it leaves in the page is
// read back the same way the external host reads it.

#include "../loaders/MSManualMap.h"
#include "MSStubNames.h"
#include "../transport/MSDepthPacket.h"

#include <d3d11.h>
#include <dxgi.h>
#include <windows.h>

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iostream>

using prismshade::windows::BridgeSharedDepth;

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

   const HMODULE stub = LoadLibraryW(path);
   if (stub == nullptr) {
      std::printf("STUB load failed error=%lu\n", static_cast<unsigned long>(GetLastError()));
      return 1;
   }
   using Begin = DWORD(WINAPI *)(void *);
   using SampleNow = int(WINAPI *)();
   const auto begin = reinterpret_cast<Begin>(reinterpret_cast<void *>(GetProcAddress(stub, PS_STUB_BEGIN_NAME)));
   const auto sampleNow = reinterpret_cast<SampleNow>(
      reinterpret_cast<void *>(GetProcAddress(stub, PS_STUB_SAMPLE_NAME)));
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
      GetProcAddress(stub, PS_STUB_TRAMPOLINE_NAME)));
   require(probe != nullptr, "The stub must export the trampoline probe");
   auto *trampolinePage = static_cast<unsigned char *>(VirtualAlloc(nullptr, 65536,
      MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE));
   require(trampolinePage != nullptr, "A probe page must be allocatable");
   void **contextTable = *reinterpret_cast<void ***>(context);
   require(contextTable != nullptr && contextTable[33] != nullptr,
      "The context must expose OMSetRenderTargets");
   unsigned long probeStage = 0;
   require(probe(contextTable[33], trampolinePage, 65536, &probeStage) == 1,
      "A real OMSetRenderTargets entry must build a trampoline");
   auto *dead = static_cast<unsigned char *>(VirtualAlloc(nullptr, 4096,
      MEM_RESERVE, PAGE_NOACCESS));
   require(dead != nullptr, "An unreadable page must be reservable");
   probeStage = 0;
   require(probe(dead, trampolinePage, 65536, &probeStage) == 0 && probeStage == 67,
      "An unreadable entry must refuse with stage 67 instead of faulting");
   std::printf("STUB trampoline probe: real=built unreadable=refused stage=%lu\n", probeStage);

   std::printf("Manual-map depth stub controls passed\n");
   return 0;
}
