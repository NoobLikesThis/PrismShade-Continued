// The producer: the module the mapper delivers into the client.
//
// Route history is in HANDOFF.md ("twenty-ninth pass"): vtable writes kill the
// client, MinHook's thread-suspending enable kills it, hardware breakpoints kill
// it (writing Dr0/Dr1 on our own thread was enough), and the win32 allocator and
// VirtualProtect are refused - 1655 on a page being made executable.
//
// So the hook is installed with the ntdll calls underneath those wrappers:
// NtAllocateVirtualMemory for the trampoline, NtProtectVirtualMemory for the
// protection change, and one interlocked 8-byte store for the jump itself, so no
// thread is ever suspended.  Nothing is written into the client's objects and
// nothing of the client's code is touched; the patch lands in dxgi.dll and
// d3d11.dll.
//
// Entry: /ENTRY:ProducerStartup, static CRT, returns 0.  The host treats any other
// result as a failed start and unmaps the image.

#include <windows.h>
#include <d3d11.h>

#include <cstdint>
#include <cstring>
#include <cwchar>

#include "../../third_party/minhook/src/hde/hde64.h"
#include "../proxy/MSProxyDepth.h"

namespace {

IDXGISwapChain *gSwap = nullptr;
ID3D11Device *gDevice = nullptr;
ID3D11DeviceContext *gContext = nullptr;
ID3D11Texture2D *gCandidate = nullptr;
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

using NtAllocateFn = LONG(NTAPI *)(HANDLE, PVOID *, ULONG_PTR, PSIZE_T, ULONG, ULONG);
using NtProtectFn = LONG(NTAPI *)(HANDLE, PVOID *, PSIZE_T, ULONG, PULONG);

NtAllocateFn gNtAllocate = nullptr;
NtProtectFn gNtProtect = nullptr;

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

// The ntdll calls, resolved once.  These are the functions VirtualAlloc and
// VirtualProtect sit on top of; the client refuses the wrappers, so the hook
// installer goes underneath them.
void load_nt()
{
   if (gNtAllocate != nullptr) return;
   HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
   if (ntdll == nullptr) return;
   gNtAllocate = reinterpret_cast<NtAllocateFn>(GetProcAddress(ntdll, "NtAllocateVirtualMemory"));
   gNtProtect = reinterpret_cast<NtProtectFn>(GetProcAddress(ntdll, "NtProtectVirtualMemory"));
}

// Change the protection of one region through ntdll.  Returns false with the NT
// status in `statusOut` so the trace names the refusal.
bool protect_region(void *address, SIZE_T size, DWORD protection, DWORD *oldProtection,
   LONG *statusOut)
{
   if (gNtProtect == nullptr) { if (statusOut != nullptr) *statusOut = -1; return false; }
   void *base = address;
   SIZE_T length = size;
   ULONG previous = 0;
   const LONG status = gNtProtect(GetCurrentProcess(), &base, &length, protection, &previous);
   if (statusOut != nullptr) *statusOut = status;
   if (oldProtection != nullptr) *oldProtection = previous;
   return status >= 0;
}

bool install_hook(void *target, void *detour, void **trampolineOut)
{
   if (target == nullptr || detour == nullptr) { trace_line("hook-null"); return false; }
   load_nt();
   if (gNtAllocate == nullptr || gNtProtect == nullptr) { trace_line("hook-ntdll-missing"); return false; }

   unsigned length = 0;
   hde64s decoded{};
   while (length < 8) {
      const unsigned step = hde64_disasm(static_cast<const std::uint8_t *>(target) + length,
         &decoded);
      if (step == 0 || (decoded.flags & F_ERROR) != 0) { trace_line("hook-decode-failed"); return false; }
      length += step;
      if (length > 32) { trace_line("hook-too-long"); return false; }
   }

   void *trampolineAddress = nullptr;
   SIZE_T trampolineSize = 4096;
   const LONG allocateStatus = gNtAllocate(GetCurrentProcess(), &trampolineAddress, 0,
      &trampolineSize, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
   if (allocateStatus < 0 || trampolineAddress == nullptr) {
      trace_line("hook-nt-alloc-failed", static_cast<unsigned>(allocateStatus));
      return false;
   }
   std::uint8_t *trampoline = static_cast<std::uint8_t *>(trampolineAddress);
   for (unsigned i = 0; i < length; ++i) trampoline[i] =
      static_cast<const std::uint8_t *>(target)[i];
   trampoline[length] = 0xFF;
   trampoline[length + 1] = 0x25;
   *reinterpret_cast<std::uint32_t *>(trampoline + length + 2) = 0;
   *reinterpret_cast<std::uint64_t *>(trampoline + length + 6) =
      reinterpret_cast<std::uint64_t>(target) + length;

   LONG protectStatus = 0;
   if (!protect_region(trampoline, 4096, PAGE_EXECUTE_READ, nullptr, &protectStatus)) {
      trace_line("hook-nt-tramp-protect-failed", static_cast<unsigned>(protectStatus));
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
   if (!protect_region(target, length, PAGE_EXECUTE_READWRITE, &oldProtect, &protectStatus)) {
      trace_line("hook-nt-target-protect-failed", static_cast<unsigned>(protectStatus));
      return false;
   }
   // Tail first: those bytes are behind the jump once the head lands.
   if (length > 8) {
      std::memcpy(static_cast<std::uint8_t *>(target) + 8, patch + 8, length - 8);
   }
   std::uint64_t head = 0;
   std::memcpy(&head, patch, 8);
   InterlockedExchange64(reinterpret_cast<volatile LONG64 *>(target),
      static_cast<LONG64>(head));
   FlushInstructionCache(GetCurrentProcess(), target, length);
   DWORD ignored = 0;
   LONG restoreStatus = 0;
   protect_region(target, length, oldProtect, &ignored, &restoreStatus);
   *trampolineOut = trampoline;
   trace_line("hook-installed", length);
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
   return desc.SampleDesc.Count == 1;
}

void consider_depth(ID3D11DepthStencilView *view)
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
            static unsigned reported = 0;
            if (reported++ < 3) trace_line("depth-view");
         }
      }
      texture->Release();
   }
   resource->Release();
}

bool bare_hook()
{
   wchar_t folder[MAX_PATH]{};
   if (GetTempPathW(MAX_PATH, folder) == 0) return false;
   wchar_t path[MAX_PATH]{};
   _snwprintf_s(path, MAX_PATH, _TRUNCATE, L"%lsprismshade-bare-hook.flag", folder);
   return GetFileAttributesW(path) != INVALID_FILE_ATTRIBUTES;
}

HRESULT STDMETHODCALLTYPE hook_present(IDXGISwapChain *swap, UINT interval, UINT flags)
{
   // A run that only forwards answers one question: does the client die because
   // its Present page changed, or because the detour did something with the
   // arguments.  With the flag set the detour does nothing at all.
   if (bare_hook()) {
      static unsigned bare = 0;
      if (bare < 5) trace_line("bare-forward", ++bare);
      if (gOriginalPresent != nullptr) return gOriginalPresent(swap, interval, flags);
      return S_OK;
   }
   const std::uint64_t frame = ++gFrame;
   if (gDevice != nullptr && gContext != nullptr && gCandidate != nullptr) {
      const bool copied = prismshade::windows::proxy_depth_capture(gDevice, gContext,
         gCandidate, frame);
      static unsigned reported = 0;
      if (copied && reported++ < 3) trace_line("capture", reported);
   }
   if (gOriginalPresent != nullptr) return gOriginalPresent(swap, interval, flags);
   return S_OK;
}

void STDMETHODCALLTYPE hook_om_set(ID3D11DeviceContext *context, UINT count,
   ID3D11RenderTargetView *const *views, ID3D11DepthStencilView *depth)
{
   consider_depth(depth);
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

// /ENTRY: no CRT in front of this, and it returns zero.
extern "C" int __stdcall ProducerStartup()
{
   trace_line("entry");
   const unsigned long long value = read_handoff();
   trace_line("handoff", static_cast<unsigned>(value & 0xFFFFFFFFu));
   if (value != 0 && !gAttached) {
      gAttached = attach(reinterpret_cast<IDXGISwapChain *>(
         static_cast<std::uintptr_t>(value)));
      trace_line("attach-result", gAttached ? 1U : 0U);
   }
   return 0;
}

extern "C" __declspec(dllexport) unsigned long __stdcall DxCacheStartThread(void *)
{
   return static_cast<unsigned long>(ProducerStartup());
}
