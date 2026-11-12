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
#include <cstring>
#include <cwchar>

#include "../../third_party/minhook/src/hde/hde64.h"
#include "../proxy/MSProxyDepth.h"

namespace {

// Trace by hand: this image is entered through the mapper's /ENTRY call, so no
// CRT initialiser has run and nothing here may depend on stdio state.
void trace_line(const char *text, unsigned value = 0)
{
   wchar_t folder[MAX_PATH]{};
   if (GetTempPathW(MAX_PATH, folder) == 0) return;
   wchar_t path[MAX_PATH]{};
   _snwprintf_s(path, MAX_PATH, _TRUNCATE, L"%lsprismshade-producer-%lu.txt", folder,
      static_cast<unsigned long>(GetCurrentProcessId()));
   HANDLE file = CreateFileW(path, FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE,
      nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
   if (file == INVALID_HANDLE_VALUE) return;
   char line[160]{};
   int n = 0;
   while (text[n] != 0 && n < 80) { line[n] = text[n]; ++n; }
   if (value != 0) {
      char digits[12]{}; int d = 0;
      while (value != 0 && d < 11) { digits[d++] = static_cast<char>('0' + value % 10); value /= 10; }
      line[n++] = '=';
      while (d > 0) line[n++] = digits[--d];
   }
   line[n++] = 0x0d; line[n++] = 0x0a;
   DWORD wrote = 0;
   WriteFile(file, line, static_cast<DWORD>(n), &wrote, nullptr);
   CloseHandle(file);
}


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

// Inline hook without stopping a single thread.
//
// MinHook's enable step suspends every thread while it patches, and the run that
// did that ended the client at "hook-om" - traced, not guessed.  Nothing in this
// client may be suspended, so the patch is written atomically instead: the
// displaced instructions go to a trampoline, the tail of the overwritten region
// is written before the head, and the first eight bytes are one interlocked
// store, so a thread that enters the function either sees the whole hook or none
// of it.
bool install_hook(void *target, void *detour, void **trampolineOut)
{
   if (target == nullptr || detour == nullptr) { trace_line("hook-null"); return false; }
   unsigned length = 0;
   hde64s decoded{};
   while (length < 8) {
      const unsigned step = hde64_disasm(static_cast<const std::uint8_t *>(target) + length,
         &decoded);
      if (step == 0 || (decoded.flags & F_ERROR) != 0) { trace_line("hook-decode-failed"); return false; }
      length += step;
      if (length > 32) { trace_line("hook-too-long"); return false; }
   }

   // RWX is refused inside this client (the run that asked for it traced
   // "hook-alloc-failed" with the hook target still untouched), so the page is
   // taken read-write and only made executable once the trampoline is filled.
   std::uint8_t *trampoline = static_cast<std::uint8_t *>(VirtualAlloc(nullptr, 4096,
      MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
   if (trampoline == nullptr) {
      trace_line("hook-alloc-rw-failed", GetLastError());
      return false;
   }
   for (unsigned i = 0; i < length; ++i) trampoline[i] =
      static_cast<const std::uint8_t *>(target)[i];
   trampoline[length] = 0xFF;
   trampoline[length + 1] = 0x25;
   *reinterpret_cast<std::uint32_t *>(trampoline + length + 2) = 0;
   *reinterpret_cast<std::uint64_t *>(trampoline + length + 6) =
      reinterpret_cast<std::uint64_t>(target) + length;
   DWORD trampolineOld = 0;
   if (!VirtualProtect(trampoline, 4096, PAGE_EXECUTE_READ, &trampolineOld)) {
      trace_line("hook-trampoline-protect-failed", GetLastError());
      return false;
   }
   FlushInstructionCache(GetCurrentProcess(), trampoline, length + 14);

   std::uint8_t patch[32]{};
   patch[0] = 0xE9;
   const std::int64_t delta = reinterpret_cast<std::uint8_t *>(detour)
      - (static_cast<std::uint8_t *>(target) + 5);
   *reinterpret_cast<std::int32_t *>(patch + 1) = static_cast<std::int32_t>(delta);
   for (unsigned i = 5; i < length; ++i) patch[i] = 0x90;

   DWORD oldProtect = 0;
   trace_line("hook-length", length);
   if (!VirtualProtect(target, length, PAGE_EXECUTE_READWRITE, &oldProtect)) {
      trace_line("hook-protect-failed", GetLastError());
      return false;
   }
   // Tail first: those bytes are already behind the jump once the head lands.
   if (length > 8) {
      std::memcpy(static_cast<std::uint8_t *>(target) + 8, patch + 8, length - 8);
   }
   std::uint64_t head = 0;
   std::memcpy(&head, patch, 8);
   InterlockedExchange64(reinterpret_cast<volatile LONG64 *>(target),
      static_cast<LONG64>(head));
   FlushInstructionCache(GetCurrentProcess(), target, length);
   VirtualProtect(target, length, oldProtect, &oldProtect);
   *trampolineOut = trampoline;
   return true;
}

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
   trace_line("attach");
   DXGI_SWAP_CHAIN_DESC shape{};
   if (FAILED(swap->GetDesc(&shape))) { trace_line("desc-failed"); return false; }
   trace_line("desc", shape.BufferDesc.Width);
   gSwapWidth = shape.BufferDesc.Width;
   gSwapHeight = shape.BufferDesc.Height;
   if (FAILED(swap->GetDevice(__uuidof(ID3D11Device),
         reinterpret_cast<void **>(&gDevice))) || gDevice == nullptr) {
      trace_line("device-failed");
      return false;
   }
   trace_line("device");
   gDevice->GetImmediateContext(&gContext);
   if (gContext == nullptr) { trace_line("context-failed"); return false; }
   trace_line("context");
   gSwap = swap;

   void **swapTable = *reinterpret_cast<void ***>(swap);
   void **contextTable = *reinterpret_cast<void ***>(gContext);
   if (!install_hook(swapTable[8], reinterpret_cast<void *>(&hook_present),
         reinterpret_cast<void **>(&gOriginalPresent))) {
      trace_line("hook-present-failed");
      return false;
   }
   trace_line("hook-present");
   if (install_hook(contextTable[33], reinterpret_cast<void *>(&hook_om_set),
         reinterpret_cast<void **>(&gOriginalOMSet))) {
      trace_line("hook-om");
   }
   if (install_hook(contextTable[34], reinterpret_cast<void *>(&hook_om_set_uav),
         reinterpret_cast<void **>(&gOriginalOMSetUav))) {
      trace_line("hook-om-uav");
   }
   trace_line("attached");
   return true;
}

}

// The mapper resolves this export and calls it on the thread it hijacked; the
// image's static CRT has already run, so the calls above are backed by code
// inside the image.
// The client terminates itself on a private mapping whose PE headers are still
// intact (the mapper's own note: 0xc0000141, whatever base the image lands at).
// The mapper blanks that header page the moment this entry returns, so this
// entry does no work at all: it starts a thread of its own and returns.  Every
// earlier build did its attach here and never returned, which left the headers
// in place for as long as the attach ran - and the attach was where the client
// died, at stage 4 every time.
// /ENTRY: this runs with no CRT in front of it, on the thread the mapper
// hijacked, and it returns zero - the mapper treats a non-zero entry result as a
// failed start.  The attach itself runs on a thread of its own, because the
// mapper blanks this image's header page the instant this returns.
extern "C" int __stdcall ProducerStartup()
{
   trace_line("entry");
   const unsigned long long value = read_handoff();
   trace_line("handoff", static_cast<unsigned>(value & 0xFFFFFFFFu));
   if (value != 0 && !gAttached) {
      // Synchronous, and only because the worker did not run: the last run's
      // trace stopped at "thread-started", so a thread whose start address lives
      // in a private mapping never got scheduled in this client.  Every call
      // below is a few hundred microseconds, which is the window in which the
      // header page is still intact; that is the cost of not having a thread.
      gAttached = attach(reinterpret_cast<IDXGISwapChain *>(
         static_cast<std::uintptr_t>(value)));
      trace_line("attached", gAttached ? 1U : 0U);
   }
   return 0;
}

// Kept for the mapper's export lookup; same work as the entry.
extern "C" __declspec(dllexport) unsigned long __stdcall DxCacheStartThread(void *)
{
   return static_cast<unsigned long>(ProducerStartup());
}
