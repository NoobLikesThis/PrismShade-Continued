// The producer: the module the mapper delivers into the client.
//
// What it may not do is what killed every previous build: touching the client's
// own objects.  Flipping a context's vptr is a write into a heap object the
// client's integrity check walks, and every run that did it lost the client
// inside the same second (the last one left "attach: slots setShader=…" in the
// trace and then nothing).  So nothing here writes a vtable, a vptr or a byte of
// Roblox's image.  The hooks are inline patches in d3d11.dll and dxgi.dll - code
// that belongs to Windows, not to the game - installed with the vendored MinHook
// length decoder.
//
// Depth is read out of the depth view the client itself binds, at Present, on the
// render thread that owns the context, and published into the named section the
// external host already opens.

#include <windows.h>
#include <d3d11.h>

#include <cstdint>
#include <cwchar>

#include "../../third_party/minhook/include/MinHook.h"
#include "../proxy/MSProxyDepth.h"

namespace {

IDXGISwapChain *gSwap = nullptr;
ID3D11Device *gDevice = nullptr;
ID3D11DeviceContext *gContext = nullptr;
ID3D11Texture2D *gCandidate = nullptr;
ID3D11DepthStencilView *gCandidateView = nullptr;
std::uint64_t gCandidateFrame = 0;
std::uint64_t gFrame = 0;
unsigned gSwapWidth = 0;
unsigned gSwapHeight = 0;
bool gAttached = false;

using PresentFn = HRESULT(STDMETHODCALLTYPE *)(IDXGISwapChain *, UINT, UINT);
using OMSetFn = void(STDMETHODCALLTYPE *)(ID3D11DeviceContext *, UINT,
   ID3D11RenderTargetView *const *, ID3D11DepthStencilView *);
using OMSetUavFn = void(STDMETHODCALLTYPE *)(ID3D11DeviceContext *, UINT, UINT,
   ID3D11UnorderedAccessView *const *, const UINT *);

PresentFn gOriginalPresent = nullptr;
OMSetFn gOriginalOMSet = nullptr;
OMSetUavFn gOriginalOMSetUav = nullptr;

bool usable_depth(ID3D11Texture2D *texture)
{
   D3D11_TEXTURE2D_DESC desc{};
   texture->GetDesc(&desc);
   if (desc.Width != gSwapWidth || desc.Height != gSwapHeight) return false;
   if ((desc.BindFlags & D3D11_BIND_DEPTH_STENCIL) == 0) return false;
   switch (desc.Format) {
   case DXGI_FORMAT_D32_FLOAT:
   case DXGI_FORMAT_D24_UNORM_S8_UINT:
   case DXGI_FORMAT_D32_FLOAT_S8X24_UINT:
      break;
   default:
      return false;
   }
   // MSAA depth cannot be copied as one plane; a single-sample surface is the
   // one that samples cleanly.  The selector only ever took the latter.
   return desc.SampleDesc.Count == 1;
}

// Score is unused as a number now - the shape gate above is exact - but the
// candidate is kept on the view the client binds, so nothing is guessed.
void consider_depth(ID3D11DepthStencilView *view, std::uint64_t frame)
{
   if (view == nullptr || gDevice == nullptr) return;
   ID3D11Resource *resource = nullptr;
   view->GetResource(&resource);
   if (resource == nullptr) return;
   ID3D11Texture2D *texture = nullptr;
   if (SUCCEEDED(resource->QueryInterface(__uuidof(ID3D11Texture2D),
         reinterpret_cast<void **>(&texture))) && texture != nullptr) {
      if (usable_depth(texture)) {
         if (gCandidate != texture) {
            if (gCandidate != nullptr) gCandidate->Release();
            gCandidate = texture;
            texture->AddRef();
            gCandidateFrame = frame;
         }
         if (gCandidateView != view) {
            if (gCandidateView != nullptr) gCandidateView->Release();
            gCandidateView = view;
            view->AddRef();
         }
      }
      texture->Release();
   }
   resource->Release();
}

HRESULT STDMETHODCALLTYPE hook_present(IDXGISwapChain *swap, UINT interval, UINT flags)
{
   const std::uint64_t frame = ++gFrame;
   if (gDevice != nullptr && gContext != nullptr && gCandidate != nullptr) {
      prismshade::windows::proxy_depth_capture(gDevice, gContext, gCandidate, frame);
   }
   if (gOriginalPresent != nullptr) return gOriginalPresent(swap, interval, flags);
   return S_OK;
}

void STDMETHODCALLTYPE hook_om_set(ID3D11DeviceContext *context, UINT count,
   ID3D11RenderTargetView *const *views, ID3D11DepthStencilView *depth)
{
   consider_depth(depth, gFrame);
   if (gOriginalOMSet != nullptr) gOriginalOMSet(context, count, views, depth);
}

void STDMETHODCALLTYPE hook_om_set_uav(ID3D11DeviceContext *context, UINT start, UINT count,
   ID3D11UnorderedAccessView *const *views, const UINT *initial)
{
   if (gOriginalOMSetUav != nullptr) gOriginalOMSetUav(context, start, count, views, initial);
}

unsigned long long read_handoff()
{
   wchar_t folder[MAX_PATH]{};
   if (GetTempPathW(MAX_PATH, folder) == 0) return 0;
   wchar_t path[MAX_PATH]{};
   _snwprintf_s(path, MAX_PATH, _TRUNCATE, L"%lsprismshade-attach-%lu.txt", folder,
      static_cast<unsigned long>(GetCurrentProcessId()));
   HANDLE file = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
      OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
   if (file == INVALID_HANDLE_VALUE) return 0;
   char text[64]{};
   DWORD read = 0;
   const BOOL ok = ReadFile(file, text, sizeof(text) - 1, &read, nullptr);
   CloseHandle(file);
   if (!ok || read == 0) return 0;
   text[read] = 0;
   return _strtoui64(text, nullptr, 16);
}

bool attach(IDXGISwapChain *swap)
{
   if (swap == nullptr) return false;
   DXGI_SWAP_CHAIN_DESC shape{};
   if (FAILED(swap->GetDesc(&shape))) return false;
   gSwapWidth = shape.BufferDesc.Width;
   gSwapHeight = shape.BufferDesc.Height;
   if (FAILED(swap->GetDevice(__uuidof(ID3D11Device),
         reinterpret_cast<void **>(&gDevice))) || gDevice == nullptr) {
      return false;
   }
   gDevice->GetImmediateContext(&gContext);
   if (gContext == nullptr) return false;
   gSwap = swap;

   if (MH_Initialize() != MH_OK) return false;
   void **swapTable = *reinterpret_cast<void ***>(swap);
   void **contextTable = *reinterpret_cast<void ***>(gContext);
   if (MH_CreateHook(swapTable[8], reinterpret_cast<void *>(&hook_present),
         reinterpret_cast<void **>(&gOriginalPresent)) != MH_OK) return false;
   if (MH_CreateHook(contextTable[33], reinterpret_cast<void *>(&hook_om_set),
         reinterpret_cast<void **>(&gOriginalOMSet)) == MH_OK) {
      MH_EnableHook(contextTable[33]);
   }
   if (MH_CreateHook(contextTable[34], reinterpret_cast<void *>(&hook_om_set_uav),
         reinterpret_cast<void **>(&gOriginalOMSetUav)) == MH_OK) {
      MH_EnableHook(contextTable[34]);
   }
   MH_EnableHook(swapTable[8]);
   return true;
}

}

// The mapper resolves this export and calls it on the thread it hijacked; the
// image's static CRT has already run, so the calls above are backed by code
// inside the image.
extern "C" __declspec(dllexport) unsigned long __stdcall DxCacheStartThread(void *)
{
   const unsigned long long value = read_handoff();
   if (value == 0) return 0;
   if (gAttached) return 1;
   gAttached = attach(reinterpret_cast<IDXGISwapChain *>(
      static_cast<std::uintptr_t>(value)));
   return gAttached ? 1UL : 0UL;
}
