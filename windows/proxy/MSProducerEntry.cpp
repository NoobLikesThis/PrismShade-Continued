// The producer: the module the mapper delivers into the client.
//
// Mechanism taken from the version that works: clone the immediate context's
// vtable into a plain read-write page, replace exactly one entry - PSSetShader,
// slot 9 - with a thunk that lives in a code cave inside a system DLL, then
// repoint the object's vptr at the clone once, from outside any render call, and
// leave it there.  Nothing of the client's code is patched, no debug register is
// written, and the thunk's address reads as RX memory inside a loaded module.
//
// Every earlier route is measured dead in HANDOFF.md: patched pages, debug
// registers and writes inside Present each end the session.  The one thing that
// survives is a re-entry of the immediate context from a mid-frame shader call,
// which is where depth is read: OMGetRenderTargets hands over the depth view the
// client itself bound, and the copy lands in our own shared surface.

#include <windows.h>
#include <tlhelp32.h>
#include <d3d11.h>
#include <d3d11_4.h>
#include <tlhelp32.h>

#include <cstdint>
#include <cstring>
#include <cwchar>
#include <intrin.h>

#include "../proxy/MSProxyDepth.h"
#include "../transport/MSDepthPacket.h"
#include "../loaders/MSManualMap.h"
#include "hde64.h"

// Defined in MSProxyDepth.cpp: validates the attach handoff's pointer against
// the optional pid and creation time, and accepts a file that carries only the
// pointer.
namespace prismshade::windows {
bool proxy_handoff_pointer(const char *text, std::uintptr_t &pointer);
}

namespace {

constexpr std::size_t kSetShaderSlot = 9;   // ID3D11DeviceContext::PSSetShader
// The context interface runs past 100 entries (PSSetConstantBuffers1,
// the Clear* family, the Copy/Resolve family).  Copying 64 left the rest
// of the clone reading past its own page, and the first call to any of
// those went to whatever followed - which is what a flipped object does
// when its table is short.  160 is the documented ceiling on every shipped
// ID3D11DeviceContextN (114 slots on the widest), so no slot is left null.
constexpr std::size_t kCloneEntries = 160;

IDXGISwapChain *gSwap = nullptr;
ID3D11Device *gDevice = nullptr;
ID3D11DeviceContext *gContext = nullptr;
void **gClone = nullptr;           // the cloned vtable, read-write page
void *gCave = nullptr;             // thunk inside a system DLL's .text
std::uint64_t gFrame = 0;
std::uint64_t gLastCopy = 0;
unsigned gSwapWidth = 0;
unsigned gSwapHeight = 0;
bool gAttached = false;
HANDLE gHit = nullptr;

// ── held texture and pump ────────────────────────────────────────────────
// The view the clear entry hands over points at the client's own persistent scene
// target: it outlives the frame and every later frame renders into it.  A
// reference is kept at the first take so a pump can keep copying it after the
// patch window has been put back byte for byte.
ID3D11Texture2D *gCachedDepth = nullptr;
ID3D11Multithread *gMultithread = nullptr;
volatile LONG gPumpTicks = 0;
volatile LONG gPumpCopies = 0;
volatile LONG gPumpFaults = 0;
volatile LONG gPumpGate = 0;
volatile LONG gPumpStarted = 0;
void start_pump();
void start_cave_executor();
// Defined with the cave walker far below; declared here for the pump stub.
void *find_cave(SIZE_T need = 16);

using PSSetShaderFn = void(STDMETHODCALLTYPE *)(ID3D11DeviceContext *, ID3D11PixelShader *,
   ID3D11ClassInstance *const *, UINT);
using OMGetFn = void(STDMETHODCALLTYPE *)(ID3D11DeviceContext *, UINT,
   ID3D11RenderTargetView **, ID3D11DepthStencilView **);

PSSetShaderFn gOriginalPSSetShader = nullptr;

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


// ── present feeder ───────────────────────────────────────────────────────────
// MV's client half is a depth feeder: nothing of the game's is repointed, and the
// only page written is the host's own trampoline.  The detour body lives here, in
// the mapped image; the host assembles the trampoline and writes the jump into
// system dxgi's Present, which is the one site that has survived a live session.
using PresentFn = HRESULT(STDMETHODCALLTYPE *)(IDXGISwapChain *, UINT, UINT);
using OMSetFn = void(STDMETHODCALLTYPE *)(ID3D11DeviceContext *, UINT,
   ID3D11RenderTargetView *const *, ID3D11DepthStencilView *);
using OMUavFn = void(STDMETHODCALLTYPE *)(ID3D11DeviceContext *, UINT,
   ID3D11RenderTargetView *const *, ID3D11DepthStencilView *, UINT, UINT,
   ID3D11UnorderedAccessView *const *, const UINT *);
void capture_from_context();
bool flag_present(const wchar_t *name);
struct ManualMapArgTag;
using MapArg = prismshade::windows::ManualMapArg;
bool publish_present_relay(MapArg *arg);
bool publish_om_uav_relay(MapArg *arg);
void STDMETHODCALLTYPE ps_om_set_uav(ID3D11DeviceContext *, UINT,
   ID3D11RenderTargetView *const *, ID3D11DepthStencilView *, UINT, UINT,
   ID3D11UnorderedAccessView *const *, const UINT *);
void STDMETHODCALLTYPE ps_om_set(ID3D11DeviceContext *, UINT,
   ID3D11RenderTargetView *const *, ID3D11DepthStencilView *);
bool publish_om_relay(MapArg *arg);
bool publish_clear_relay(MapArg *arg);
PresentFn gRealPresent = nullptr;
OMSetFn gRealOMSet = nullptr;
volatile LONG gPresentCalls = 0;
void *gArgument = nullptr;
bool gOMRelayPublished = false;

// The game's own device, found by walking memory instead of asking a swapchain:
//   Game+VisualEngine::Pointer -> VisualEngine
//   VisualEngine+RenderView    -> RenderView
//   RenderView+DeviceD3D11     -> ID3D11Device
// Offsets are for stamp 0x4f25c703 (SizeOfImage 0x9368000).  Nothing is patched to
// read them and nothing is called through the context until the copy site runs.
constexpr std::uintptr_t kVisualEnginePointer = 0x80d86e0;   // 4f25c703
constexpr std::uintptr_t kVisualEngineRenderView = 0xc00;
constexpr std::uintptr_t kRenderViewDevice = 0x8;

bool resolve_scene_device()
{
   HMODULE game = GetModuleHandleW(L"RobloxPlayerBeta.exe");
   if (game == nullptr) { trace_line("scene-no-module"); return false; }
   const auto *base = reinterpret_cast<const std::uint8_t *>(game);
   std::uintptr_t engine = 0;
   std::uintptr_t view = 0;
   void *device = nullptr;
   __try {
      engine = *reinterpret_cast<const std::uintptr_t *>(base + kVisualEnginePointer);
      if (engine == 0) { trace_line("scene-no-engine"); return false; }
      view = *reinterpret_cast<const std::uintptr_t *>(engine + kVisualEngineRenderView);
      if (view == 0) { trace_line("scene-no-view"); return false; }
      device = *reinterpret_cast<void *const *>(view + kRenderViewDevice);
   } __except (EXCEPTION_EXECUTE_HANDLER) {
      trace_line("scene-walk-fault");
      return false;
   }
   if (device == nullptr) { trace_line("scene-no-device"); return false; }
   auto *resolved = static_cast<ID3D11Device *>(device);
   ID3D11Device *checked = nullptr;
   if (FAILED(resolved->QueryInterface(__uuidof(ID3D11Device),
         reinterpret_cast<void **>(&checked))) || checked == nullptr) {
      trace_line("scene-device-qi");
      return false;
   }
   if (gContext != nullptr) gContext->Release();
   if (gDevice != nullptr) gDevice->Release();
   gDevice = checked;
   gDevice->GetImmediateContext(&gContext);
   trace_line("scene-device", gContext != nullptr ? 1U : 0U);
   return gContext != nullptr;
}

void attach_lite(IDXGISwapChain *swap)
{
   if (swap == nullptr) return;
   DXGI_SWAP_CHAIN_DESC shape{};
   if (FAILED(swap->GetDesc(&shape))) return;
   gSwapWidth = shape.BufferDesc.Width;
   gSwapHeight = shape.BufferDesc.Height;
   // Every capture is checked against this size; a cascade is not the scene.
   prismshade::windows::proxy_depth_expect(shape.BufferDesc.Width, shape.BufferDesc.Height);
   // The scene walk first: it names the device the game actually renders with,
   // where GetDevice only names whatever the swapchain was created on.
   if (!resolve_scene_device()) {
      if (FAILED(swap->GetDevice(__uuidof(ID3D11Device),
            reinterpret_cast<void **>(&gDevice))) || gDevice == nullptr) return;
      gDevice->GetImmediateContext(&gContext);
   }
   gSwap = swap;
}

// One depth view, copied into the shared surface the overlay reads.  Called from
// the OM detour with the view the client itself just bound, which is the only
// place the view exists: at Present the OM stage has already been cleared.
void capture_from_view(ID3D11DepthStencilView *depth)
{
   static unsigned noDevice = 0, noResource = 0, noTexture = 0;
   // Once the pump is ticking it owns the copy; a second copy from the render
   // thread would race the staging surface and the section write.
   if (gCachedDepth != nullptr
       && GetTickCount() - static_cast<DWORD>(gPumpGate) < 500) return;
   if (gDevice == nullptr || gContext == nullptr || depth == nullptr) {
      if (noDevice++ < 3) trace_line("capture-no-device");
      return;
   }
   ID3D11Resource *resource = nullptr;
   depth->GetResource(&resource);
   if (resource == nullptr) {
      if (noResource++ < 3) trace_line("capture-no-resource");
      return;
   }
   ID3D11Texture2D *texture = nullptr;
   if (SUCCEEDED(resource->QueryInterface(__uuidof(ID3D11Texture2D),
         reinterpret_cast<void **>(&texture))) && texture != nullptr) {
      D3D11_TEXTURE2D_DESC desc{};
      texture->GetDesc(&desc);
      // Multisampled depth is the normal case on this client: 1920x1080 with
      // SampleDesc.Count != 1 is exactly what the 17:35 trace logged as
      // capture-shape and dropped here, before proxy_depth_capture could resolve
      // it.  Only a texture array is refused now.
      const bool shape = desc.Width >= 64 && desc.Height >= 64 && desc.ArraySize == 1;
      if (shape) {
         const bool copied = prismshade::windows::proxy_depth_capture(gDevice, gContext,
            texture, ++gFrame);
         // The scene target is persistent: hold it at the first take and let the
         // pump carry the publishing from here.
         if (copied && gCachedDepth == nullptr) {
            texture->AddRef();
            gCachedDepth = texture;
            // A second thread driving the immediate context is a data race until
            // the runtime serialises it.  This is the switch that makes it legal.
            ID3D11Multithread *threading = nullptr;
            if (SUCCEEDED(gContext->QueryInterface(__uuidof(ID3D11Multithread),
                  reinterpret_cast<void **>(&threading))) && threading != nullptr) {
               threading->SetMultithreadProtected(TRUE);
               gMultithread = threading;
               trace_line("pump-multithread", 1);
            } else {
               trace_line("pump-multithread-off", 1);
            }
            trace_line("pump-cache", static_cast<unsigned>(desc.Width) << 16
               | static_cast<unsigned>(desc.Height & 0xFFFF));
            start_pump();
         }
         static unsigned reported = 0, failed = 0;
         if (copied && reported++ < 3) trace_line("capture", reported);
         // One frame on disk, three frames in: something to look at, not a claim.
         static bool snapDone = false;
         if (copied && !snapDone && desc.Width >= 640 && desc.Height >= 480) {
            snapDone = true;
            wchar_t folder[MAX_PATH]{};
            if (GetTempPathW(MAX_PATH, folder) != 0) {
               wchar_t path[MAX_PATH]{};
               _snwprintf_s(path, MAX_PATH, _TRUNCATE, L"%lsprismshade-depth-%lu.raw",
                  folder, static_cast<unsigned long>(GetCurrentProcessId()));
               if (prismshade::windows::proxy_depth_snapshot(gContext, texture, path))
                  trace_line("snapshot", 1);
            }
         }
         if (!copied && failed++ < 3)
            trace_line("capture-failed", static_cast<unsigned>(desc.Width) << 16 | desc.Height);
      } else {
         static unsigned shapeTraces = 0;
         if (shapeTraces++ < 3)
            trace_line("capture-shape", static_cast<unsigned>(desc.Width) << 16
               | static_cast<unsigned>(desc.Height & 0xFFFF));
      }
      texture->Release();
   } else if (noTexture++ < 3) {
      trace_line("capture-no-texture");
   }
   resource->Release();
}

// Mid-frame entry.  The detour runs on the render thread, inside the client's own
// OMSetRenderTargets call, with the depth view in the fourth argument.
void STDMETHODCALLTYPE ps_om_set(ID3D11DeviceContext *context, UINT count,
   ID3D11RenderTargetView *const *targets, ID3D11DepthStencilView *depth)
{
   {
      static unsigned enters = 0;
      ++enters;
      if (enters < 4) trace_line("om-enter", enters);
      // Liveness for this install: the entry fires or the client is gone.  No
      // Present patch, so this count is the only heartbeat available.
      if (enters % 300 == 0) trace_line("om-heartbeat", enters);
   // The device is normally taken at Present, and this route patches no Present
   // entry: the first OMSetRenderTargets that carries a depth view therefore ran
   // with no device and traced capture-no-device.  The mapper already found the
   // client swapchain, so attach from that instead of waiting for a detour that
   // does not exist here.
   if (gDevice == nullptr && gArgument != nullptr
      && static_cast<MapArg *>(gArgument)->swapchainObject != 0) {
      __try {
         attach_lite(reinterpret_cast<IDXGISwapChain *>(
            static_cast<std::uintptr_t>(static_cast<MapArg *>(gArgument)->swapchainObject)));
      } __except (EXCEPTION_EXECUTE_HANDLER) {
         trace_line("om-attach-fault", 1);
      }
   }
   }
   // No swapchain in the argument on this build: the context names the device,
   // and that is the only other source at the OM entry.
   if (gDevice == nullptr && context != nullptr) {
      ID3D11Device *fromContext = nullptr;
      context->GetDevice(&fromContext);
      if (fromContext != nullptr) {
         gDevice = fromContext;
         context->AddRef();
         gContext = context;
         trace_line("om-device", 1);
      }
   }

   // The client's call first, so the state it asked for is what the frame runs on
   // even if the copy below faults.
   if (gRealOMSet != nullptr) {
      __try {
         gRealOMSet(context, count, targets, depth);
      } __except (EXCEPTION_EXECUTE_HANDLER) {
         trace_line("om-trampoline-fault");
      }
   }
   // One copy per 16 ms.  Ungated this ran for every material in the scene - tens
   // of thousands of copies a second - and the client died around 110 s, the shape
   // of a queue that never drains rather than a bad pointer.
   // Copy-off switch for the bisect: the relay still lands and the client still
   // presents, so a death with the switch set is the jump and a death without it
   // is the copy.
   if (flag_present(L"prismshade-present-nocap.flag")) return;
   static DWORD lastCopy = 0;
   const DWORD now = GetTickCount();
   if (depth != nullptr && (lastCopy == 0 || now - lastCopy >= 16)) {
      lastCopy = now;
      __try {
         capture_from_view(depth);
      } __except (EXCEPTION_EXECUTE_HANDLER) {
         static unsigned faults = 0;
         if (faults++ < 3) trace_line("om-capture-fault");
      }
   }
}

HRESULT STDMETHODCALLTYPE ps_present(IDXGISwapChain *swap, UINT sync, UINT flags)
{
   const LONG call = InterlockedIncrement(&gPresentCalls);
   if (call < 4) trace_line("ps-present", static_cast<unsigned>(call));
   // Heartbeat: the trace stops where the client stops presenting.  Process
   // liveness is useless here - the client can sit in its own corpse for a minute.
   if (call % 300 == 0) trace_line("ps-heartbeat", static_cast<unsigned>(call));
   // Bare switch: forward only.  GetDevice/GetImmediateContext run inside Present
   // in every run so far, and this separates the jump from those two calls.
   if (!flag_present(L"prismshade-present-bare.flag")) {
      if (gContext == nullptr) attach_lite(swap);
      if (call < 4) trace_line("ps-context", gContext != nullptr ? 1U : 0U);
   }
   // The OM entry is published once the context exists: its address lives in the
   // context's own table, so this is the first point where it can be read.
   if (!gOMRelayPublished && gContext != nullptr && gArgument != nullptr
       && !flag_present(L"prismshade-no-om-relay.flag")) {
      gOMRelayPublished = true;
      if (publish_om_relay(static_cast<MapArg *>(gArgument))) trace_line("om-relay-live");
   }
   if (gRealPresent != nullptr) return gRealPresent(swap, sync, flags);
   return S_OK;
}

// The UAV variant is the slot this client actually binds depth through in most
// frames, so both entries are installed; whichever fires feeds the view.
using OMUavCall = void(STDMETHODCALLTYPE *)(ID3D11DeviceContext *, UINT,
   ID3D11RenderTargetView *const *, ID3D11DepthStencilView *, UINT, UINT,
   ID3D11UnorderedAccessView *const *, const UINT *);
OMUavCall gRealOMSetUAV = nullptr;
void STDMETHODCALLTYPE ps_om_set_uav(ID3D11DeviceContext *context, UINT count,
   ID3D11RenderTargetView *const *targets, ID3D11DepthStencilView *depth, UINT firstUav,
   UINT uavCount, ID3D11UnorderedAccessView *const *uavs, const UINT *counts)
{
   {
      static unsigned enters = 0;
      if (enters < 3) { ++enters; trace_line("om-uav-enter", enters); }
   }
   if (gRealOMSetUAV != nullptr) {
      __try {
         gRealOMSetUAV(context, count, targets, depth, firstUav, uavCount, uavs, counts);
      } __except (EXCEPTION_EXECUTE_HANDLER) {
         trace_line("om-uav-trampoline-fault");
      }
   }
   if (flag_present(L"prismshade-present-nocap.flag")) return;
   static DWORD lastCopy = 0;
   const DWORD now = GetTickCount();
   if (depth != nullptr && (lastCopy == 0 || now - lastCopy >= 16)) {
      lastCopy = now;
      __try {
         capture_from_view(depth);
      } __except (EXCEPTION_EXECUTE_HANDLER) {
         static unsigned faults = 0;
         if (faults++ < 3) trace_line("om-uav-capture-fault");
      }
   }
}

// Publishes a relay record the host completes: it decodes nothing itself, it only
// takes the stolen prologue, builds the trampoline, writes the twelve-byte jump
// and leaves the client's objects alone.
bool publish_relay(MapArg *arg, void *entryAddress, void *detour, std::size_t recordAt,
   std::size_t stepsAt, std::size_t trampolineAt, const char *okText, const char *failText)
{
   if (arg == nullptr || arg->bridgeBase == 0 || arg->trampolineBase == 0
       || entryAddress == nullptr || detour == nullptr)
      return false;
   auto *base = reinterpret_cast<unsigned char *>(static_cast<std::uintptr_t>(arg->bridgeBase));
   auto *record = reinterpret_cast<prismshade::windows::BridgeRelayImage *>(base + recordAt);
   auto *steps = reinterpret_cast<prismshade::windows::BridgeRelayStep *>(base + stepsAt);
   auto *entry = static_cast<const unsigned char *>(entryAddress);

   // A second attach to the same client would steal our own jump instead of the
   // client's prologue, build a trampoline that jumps to itself, and take the
   // session with it.  Our jump starts with `mov rax, imm64`, so two bytes are
   // enough to know the entry is already ours.
   __try {
      if (entry[0] == 0x48 && entry[1] == 0xB8) {
         record->sequence = 0;
         trace_line("entry-already-patched");
         return false;
      }
   } __except (EXCEPTION_EXECUTE_HANDLER) {
      trace_line("entry-unreadable");
      return false;
   }
   record->sequence = 1;
   std::uint32_t count = 0;
   std::size_t done = 0;
   bool ok = true;
   // Twelve bytes: the host writes `mov rax, detour ; jmp rax` and replays what it
   // takes, so the target needs at least that much room in whole instructions.
   while (done < 12) {
      hde64s decoded{};
      const unsigned length = hde64_disasm(entry + done, &decoded);
      if (length == 0 || (decoded.flags & F_ERROR) != 0) { ok = false; break; }
      if (decoded.opcode == 0xE8 || (decoded.opcode & 0xFD) == 0xE9) { ok = false; break; }
      if (count >= prismshade::windows::BridgeRelaySteps || done + length > 30) { ok = false; break; }
      steps[count].offset = static_cast<std::uint32_t>(done);
      steps[count].length = static_cast<std::uint8_t>(length);
      steps[count].immediateBytes = static_cast<std::uint8_t>((decoded.flags & 0x3C) >> 2);
      steps[count].ripRelative = (decoded.modrm & 0xC7) == 0x05 ? 1 : 0;
      steps[count].reserved = 0;
      ++count;
      done += length;
   }
   if (ok) {
      record->trampoline = static_cast<std::uint64_t>(arg->trampolineBase + trampolineAt);
      record->entry = reinterpret_cast<std::uint64_t>(entryAddress);
      record->detour = reinterpret_cast<std::uint64_t>(detour);
      record->bytes = static_cast<std::uint32_t>(done);
      record->steps = count;
   }
   record->sequence = ok ? 2 : 0;
   trace_line(ok ? okText : failText, static_cast<unsigned>(done));
   return ok;
}

// ClearDepthStencilView is the call this client actually hands a depth view to:
// slot 33's depth argument is null in a live place and slot 34 is never called.
// The view arrives as the second argument, before the clear, so it is the one the
// frame is about to render into.
using ClearFn = void(STDMETHODCALLTYPE *)(ID3D11DeviceContext *, ID3D11DepthStencilView *,
   UINT, FLOAT, UINT8);
ClearFn gRealClear = nullptr;

// ── pump ──────────────────────────────────────────────────────────────────
// One copy per 16 ms, from an executor the client owns.  A thread created out of
// this image is never scheduled here (the clear watchdog in this file never wrote
// a line), so the tick rides the client's own thread pool instead: the entry
// itself already arrived that way.
__declspec(noinline) void ps_publish_tick()
{
   // Provenance and page state.  The dump from the timer run is an NX fault on
   // this image's own code (`Attempt to execute non-executable address`,
   // IP_ON_HEAP, inside ntdll!TppTimerpExecuteCallback), so the protection of the
   // page this function lives on is written out once a second: a value without an
   // execute bit is the client revoking it, and the tick after that faults.
   {
      static LONG provenance = 0;
      if (InterlockedIncrement(&provenance) == 1) {
         trace_line("pump-caller", static_cast<unsigned>(
            reinterpret_cast<std::uintptr_t>(_ReturnAddress()) & 0xFFFFFFFFu));
      }
      static DWORD lastPage = 0;
      const DWORD pageNow = GetTickCount();
      if (lastPage == 0 || pageNow - lastPage >= 1000) {
         lastPage = pageNow;
         MEMORY_BASIC_INFORMATION info{};
         if (VirtualQuery(reinterpret_cast<void *>(&ps_publish_tick), &info,
               sizeof(info)) != 0)
            trace_line("pump-page", static_cast<unsigned>(info.Protect));
      }
   }
   if (gCachedDepth == nullptr || gDevice == nullptr || gContext == nullptr) return;
   // Bisect switches, read per tick: idle keeps the executors alive and copies
   // nothing, slow drops the tick to 10 Hz.  Both separate a foreign thread being
   // scheduled from the copy work itself.
   const bool idle = flag_present(L"prismshade-pump-idle.flag");
   const DWORD period = flag_present(L"prismshade-pump-slow.flag") ? 100U : 16U;
   const LONG now = static_cast<LONG>(GetTickCount());
   const LONG last = gPumpGate;
   if (last != 0 && now - last < static_cast<LONG>(period)) return;
   if (InterlockedCompareExchange(&gPumpGate, now, last) != last) return;
   const LONG tick = InterlockedIncrement(&gPumpTicks);
   if (idle) {
      if ((tick % 60) == 0) trace_line("pump-idle", static_cast<unsigned>(tick));
      return;
   }
   __try {
      const LONG64 frame = InterlockedIncrement64(
         reinterpret_cast<volatile LONG64 *>(&gFrame));
      if (prismshade::windows::proxy_depth_capture(gDevice, gContext, gCachedDepth,
             static_cast<std::uint64_t>(frame)))
         InterlockedIncrement(&gPumpCopies);
   } __except (EXCEPTION_EXECUTE_HANDLER) {
      InterlockedIncrement(&gPumpFaults);
   }
   // A tick count once a second: the only honest rate this image can report.
   if ((tick % 60) == 0) {
      trace_line("pump-ticks", static_cast<unsigned>(tick));
      trace_line("pump-copies", static_cast<unsigned>(gPumpCopies));
      trace_line("pump-faults", static_cast<unsigned>(gPumpFaults));
   }
}

void CALLBACK ps_pump_timer(void *, unsigned char)
{
   static LONG calls = 0;
   const LONG call = InterlockedIncrement(&calls);
   if (call < 4) trace_line("pump-timer-cb", static_cast<unsigned>(call));
   ps_publish_tick();
}

// Second executor, on the client's pool.  Both tick the same 16 ms gate, so a
// second one running is a no-op rather than a double copy.
DWORD WINAPI ps_pump_loop(void *)
{
   trace_line("pump-work-cb", 1);
   for (;;) {
      ps_publish_tick();
      Sleep(8);
   }
}

// ── cave executor ─────────────────────────────────────────────────────────────
// The last shape that has not been measured.  The loop that runs every 16 ms is
// assembled into a padding run inside an already-loaded system DLL's .text, so the
// address the client reads for this thread's start
// (NtQueryInformationThread/ThreadQuerySetWin32StartAddress) resolves to MEM_IMAGE
// instead of to this image's private allocation.  The timer callback and the pool
// loop both reported this image's address, and both ended the session.
//
// `sub rsp,28h ; loop: mov rax,<tick> ; call rax ; mov ecx,8 ; mov rax,<Sleep> ;
// call rax ; jmp loop` - 35 bytes, no data of its own, every address an immediate,
// so the padding run only has to be 48 bytes and the page goes back to the
// protection it had before.
void start_cave_executor()
{
   void *cave = find_cave(48);
   if (cave == nullptr) { trace_line("pump-cave-none", 1); return; }
   HMODULE kernel = GetModuleHandleW(L"kernel32.dll");
   const std::uintptr_t sleepFn = kernel != nullptr
      ? reinterpret_cast<std::uintptr_t>(GetProcAddress(kernel, "Sleep")) : 0;
   if (sleepFn == 0) { trace_line("pump-cave-no-sleep", 1); return; }
   const std::uintptr_t tick = reinterpret_cast<std::uintptr_t>(&ps_publish_tick);
   std::uint8_t code[48]{};
   std::size_t at = 0;
   code[at++] = 0x48; code[at++] = 0x83; code[at++] = 0xEC; code[at++] = 0x28;
   const std::size_t loop = at;
   code[at++] = 0x48; code[at++] = 0xB8;
   std::memcpy(code + at, &tick, sizeof(tick)); at += sizeof(tick);
   code[at++] = 0xFF; code[at++] = 0xD0;
   code[at++] = 0xB9; code[at++] = 8;
   code[at++] = 0x00; code[at++] = 0x00; code[at++] = 0x00;
   code[at++] = 0x48; code[at++] = 0xB8;
   std::memcpy(code + at, &sleepFn, sizeof(sleepFn)); at += sizeof(sleepFn);
   code[at++] = 0xFF; code[at++] = 0xD0;
   code[at++] = 0xEB;
   code[at] = static_cast<std::uint8_t>(static_cast<std::int8_t>(
      static_cast<std::ptrdiff_t>(loop) - static_cast<std::ptrdiff_t>(at + 1)));
   ++at;
   DWORD old = 0;
   if (!VirtualProtect(cave, at, PAGE_EXECUTE_READWRITE, &old)) {
      trace_line("pump-cave-protect", GetLastError());
      return;
   }
   std::memcpy(cave, code, at);
   FlushInstructionCache(GetCurrentProcess(), cave, at);
   DWORD ignored = 0;
   VirtualProtect(cave, at, old, &ignored);
   trace_line("pump-cave", static_cast<unsigned>(
      reinterpret_cast<std::uintptr_t>(cave) & 0xFFFFFFFFu));
   trace_line("pump-cave-size", static_cast<unsigned>(at));
   DWORD threadId = 0;
   HANDLE thread = CreateThread(nullptr, 0,
      reinterpret_cast<LPTHREAD_START_ROUTINE>(cave), nullptr, 0, &threadId);
   // A thread started from this image never ran at all, so whether this one is
   // scheduled is the first thing the trace has to answer.
   trace_line("pump-cave-thread", thread != nullptr ? 1U : 0U);
   if (thread != nullptr) CloseHandle(thread);
}

// ── process mitigations ───────────────────────────────────────────────────────
// The cave was refused by the client's own policy, not by the cave walker:
// VirtualProtect over a padding run in a system DLL returned 1655
// (ERROR_DYNAMIC_CODE_BLOCKED).  Read back what this process actually runs under,
// so the refusal is a recorded fact instead of an inference.
void trace_mitigations()
{
   using QueryFn = BOOL(WINAPI *)(HANDLE, int, void *, SIZE_T);
   HMODULE kernel = GetModuleHandleW(L"kernel32.dll");
   auto query = kernel != nullptr
      ? reinterpret_cast<QueryFn>(GetProcAddress(kernel, "GetProcessMitigationPolicy"))
      : nullptr;
   if (query == nullptr) { trace_line("mitig-query-none", 1); return; }
   struct Policy { unsigned flags; };
   Policy dynamicCode{};
   // 2 = ProcessDynamicCodePolicy, 6 = extension point, 8 = signature,
   // 10 = image load.  Bit 0 of each is the enforcing flag.
   if (query(GetCurrentProcess(), 2, &dynamicCode, sizeof(dynamicCode)))
      trace_line("mitig-dyncode", dynamicCode.flags);
   else
      trace_line("mitig-dyncode-err", GetLastError());
   Policy extension{};
   if (query(GetCurrentProcess(), 6, &extension, sizeof(extension)))
      trace_line("mitig-extension", extension.flags);
   Policy signature{};
   if (query(GetCurrentProcess(), 8, &signature, sizeof(signature)))
      trace_line("mitig-signature", signature.flags);
   Policy imageLoad{};
   if (query(GetCurrentProcess(), 10, &imageLoad, sizeof(imageLoad)))
      trace_line("mitig-imageload", imageLoad.flags);
}

void start_pump()
{
   trace_mitigations();
   // Off by default.  Measured: the copied count holds 60/s with zero faults, and
   // the client ends the session 7-14 s after sustained execution out of this
   // image starts - the persistent loop and the short timer callback both.  The
   // shipped route stays the one measured window; this is armed by name.
   if (!flag_present(L"prismshade-pump.flag")) return;
   if (InterlockedCompareExchange(&gPumpStarted, 1, 0) != 0) return;
   // The cave executor is a shape of its own: arming the timer as well would make
   // a death unattributable.
   if (flag_present(L"prismshade-pump-cave.flag")) {
      trace_line("pump-executor", 3);
      start_cave_executor();
      return;
   }
   trace_line("pump-executor", 1);
   HANDLE timer = nullptr;
   const BOOL armed = CreateTimerQueueTimer(&timer, nullptr, ps_pump_timer, nullptr,
      50, 16, WT_EXECUTEINTIMERTHREAD);
   trace_line("pump-timer-armed", armed ? 1U : 0U);
   // The persistent loop keeps a frame of this image on a pool thread for the whole
   // session; a short timer callback unwinds to pool code between ticks.  Only the
   // timer is armed unless the loop is asked for by name.
   if (flag_present(L"prismshade-pump-loop.flag")) {
      const BOOL queued = QueueUserWorkItem(ps_pump_loop, nullptr, 0) != FALSE;
      trace_line("pump-work-armed", queued ? 1U : 0U);
   } else {
      trace_line("pump-loop-off", 1);
   }
}


// The render thread stamps the stage it is in; the watchdog keeps writing it out.
// When the client hangs mid-call, the render thread stops advancing and this is
// the only evidence left - the process stays alive, audio keeps playing.
volatile LONG gClearStage = 0;
volatile LONG gClearEnters = 0;

DWORD WINAPI ps_clear_watchdog(void *)
{
   unsigned lastEnters = 0;
   for (;;) {
      Sleep(1000);
      const unsigned enters = static_cast<unsigned>(gClearEnters);
      if (enters == lastEnters && enters != 0) {
         trace_line("watch-stalled", enters);
         trace_line("watch-stage", static_cast<unsigned>(gClearStage));
         trace_line("watch-capture", static_cast<unsigned>(
            prismshade::windows::gCaptureStage));
      }
      lastEnters = enters;
   }
}

void start_watchdog()
{
   static bool started = false;
   if (started) return;
   started = true;
   CreateThread(nullptr, 0, ps_clear_watchdog, nullptr, 0, nullptr);
}

void STDMETHODCALLTYPE ps_clear_depth(ID3D11DeviceContext *context, ID3D11DepthStencilView *view,
   UINT clearFlags, FLOAT depthValue, UINT8 stencil)
{
   // Silent mode: forward and nothing else.  No trace, no copy, no watchdog - the
   // only thing left in the session is the jump in d3d11's code page, so a death
   // here is the patch itself and not the work inside it.
   if (flag_present(L"prismshade-silent.flag")) {
      if (gRealClear != nullptr) {
         __try { gRealClear(context, view, clearFlags, depthValue, stencil); }
         __except (EXCEPTION_EXECUTE_HANDLER) {}
      }
      return;
   }
   start_watchdog();
   {
      static unsigned enters = 0;
      ++enters;
      if (enters < 4) trace_line("clear-enter", enters);
      if (enters % 300 == 0) trace_line("clear-heartbeat", enters);
   }
   gClearStage = 1;
   InterlockedIncrement(&gClearEnters);
   // Present is never patched, so nothing else fills gDevice: the clear call is the
   // only entry point that runs, and the context it is handed can name the device.
   if (gDevice == nullptr && gContext == nullptr && context != nullptr) {
      gContext = context;
      gContext->AddRef();
      ID3D11Device *device = nullptr;
      context->GetDevice(&device);
      if (device != nullptr) {
         gDevice = device;
         trace_line("clear-device", 1);
      }
   }
   // Copy first, clear second.  After the clear the view is the cleared surface -
   // every pixel 1.0 - so a copy taken afterwards can only ever be a blank frame.
   if (!flag_present(L"prismshade-present-nocap.flag") && view != nullptr) {
      static DWORD lastCopy = 0;
      const DWORD now = GetTickCount();
      // 16 ms so a per-frame entry can publish at the display rate; the
      // old 60 ms cap limited the whole route to 16 fps.
      if (lastCopy == 0 || now - lastCopy >= 16) {
         lastCopy = now;
         gClearStage = 3;
         __try {
            capture_from_view(view);
         } __except (EXCEPTION_EXECUTE_HANDLER) {
            static unsigned faults = 0;
            if (faults++ < 3) trace_line("clear-capture-fault");
         }
         gClearStage = 4;
      }
   }
   gClearStage = 2;
   if (gRealClear != nullptr) {
      __try {
         gRealClear(context, view, clearFlags, depthValue, stencil);
      } __except (EXCEPTION_EXECUTE_HANDLER) {
         trace_line("clear-trampoline-fault");
      }
   }
}

// Canary: put the same twelve-byte jump into a d3d11 export the client never
// calls.  If the session still ends on schedule, the client is reacting to a
// modified code page and not to anything the clear hook does.
extern "C" __declspec(noinline) int ps_canary_stub() { return 0; }

void patch_canary()
{
   HMODULE d3d11 = GetModuleHandleW(L"d3d11.dll");
   if (d3d11 == nullptr) { trace_line("canary-no-module"); return; }
   void *target = GetProcAddress(d3d11, "D3D11On12CreateDevice");
   if (target == nullptr) { trace_line("canary-no-export"); return; }
   unsigned char jump[12];
   jump[0] = 0x48; jump[1] = 0xB8;
   const std::uintptr_t stub = reinterpret_cast<std::uintptr_t>(&ps_canary_stub);
   for (int i = 0; i < 8; ++i) jump[2 + i] = static_cast<unsigned char>((stub >> (8 * i)) & 0xFF);
   jump[10] = 0xFF; jump[11] = 0xE0;
   DWORD old = 0;
   if (!VirtualProtect(target, sizeof(jump), PAGE_EXECUTE_READWRITE, &old)) {
      trace_line("canary-protect-failed");
      return;
   }
   memcpy(target, jump, sizeof(jump));
   DWORD ignored = 0;
   VirtualProtect(target, sizeof(jump), PAGE_EXECUTE_READ, &ignored);
   FlushInstructionCache(GetCurrentProcess(), target, sizeof(jump));
   trace_line("canary-patched", static_cast<unsigned>(reinterpret_cast<std::uintptr_t>(target) & 0xFFFF));
}

// Hardware breakpoint route: no byte of any module is written.  DR0 points at the
// clear entry, DR7 arms an execute breakpoint on it for every thread in the process,
// and a vectored handler reads the depth view straight out of RDX.  A patched code
// page is what the client ends the session over - a debug register is not memory.
std::uintptr_t gClearTarget = 0;
volatile LONG gBreakArmed = 0;

LONG CALLBACK ps_clear_break(EXCEPTION_POINTERS *info)
{
   if (info == nullptr || info->ExceptionRecord == nullptr) return EXCEPTION_CONTINUE_SEARCH;
   const DWORD code = info->ExceptionRecord->ExceptionCode;
   const bool guard = code == EXCEPTION_GUARD_PAGE;
   if (!guard && code != EXCEPTION_SINGLE_STEP) return EXCEPTION_CONTINUE_SEARCH;
   if (gClearTarget == 0
       || reinterpret_cast<std::uintptr_t>(info->ExceptionRecord->ExceptionAddress) != gClearTarget)
      return EXCEPTION_CONTINUE_SEARCH;
   auto *context = reinterpret_cast<ID3D11DeviceContext *>(info->ContextRecord->Rcx);
   // ClearDepthStencilView(this, flags, view, stencil): RCX is the context, EDX the
   // clear flags, R8 the depth view and R9 the stencil view.  Reading RDX handed the
   // capture a flags word and every take failed.
   auto *view = reinterpret_cast<ID3D11DepthStencilView *>(info->ContextRecord->R8);
   if (!guard) info->ContextRecord->Dr6 = 0;
   __try {
      if (gDevice == nullptr && context != nullptr) {
         gContext = context;
         gContext->AddRef();
         ID3D11Device *device = nullptr;
         context->GetDevice(&device);
         if (device != nullptr) { gDevice = device; trace_line("bp-device", 1); }
      }
      if (view != nullptr && gContext != nullptr) {
         static unsigned enters = 0;
         ++enters;
         if (enters < 4) trace_line("bp-enter", enters);
         if (enters % 300 == 0) trace_line("bp-heartbeat", enters);
         if (!flag_present(L"prismshade-present-nocap.flag") && enters % 4 == 0)
            capture_from_view(view);
      }
   } __except (EXCEPTION_EXECUTE_HANDLER) {
      trace_line("bp-fault", 1);
   }
   return EXCEPTION_CONTINUE_EXECUTION;
}

void arm_thread(DWORD tid)
{
   HANDLE thread = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT
      | THREAD_SET_CONTEXT, FALSE, tid);
   if (thread == nullptr) return;
   if (SuspendThread(thread) != static_cast<DWORD>(-1)) {
      CONTEXT context{};
      context.ContextFlags = CONTEXT_DEBUG_REGISTERS;
      if (GetThreadContext(thread, &context)) {
         if (context.Dr0 != gClearTarget || (context.Dr7 & 1) == 0) {
            context.Dr0 = gClearTarget;
            context.Dr7 = (context.Dr7 & ~static_cast<DWORD64>(0xF0003)) | 0x1;
            SetThreadContext(thread, &context);
         }
      }
      ResumeThread(thread);
   }
   CloseHandle(thread);
}

void arm_all_threads()
{
   const DWORD pid = GetCurrentProcessId();
   HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
   if (snapshot == INVALID_HANDLE_VALUE) return;
   THREADENTRY32 entry{};
   entry.dwSize = sizeof(entry);
   if (Thread32First(snapshot, &entry)) {
      do {
         if (entry.th32OwnerProcessID != pid) continue;
         if (entry.th32ThreadID == GetCurrentThreadId()) continue;
         arm_thread(entry.th32ThreadID);
      } while (Thread32Next(snapshot, &entry));
   }
   CloseHandle(snapshot);
}

DWORD WINAPI ps_break_keeper(void *)
{
   trace_line("keeper-thread", 1);
   for (;;) {
      if (gClearTarget != 0) arm_all_threads();
      Sleep(2000);
   }
}

bool install_clear_break(MapArg *arg);
void *gDeferredArg;

void WINAPI ps_deferred_break(void *, unsigned char)
{
   trace_line("break-thread", 1);
   const bool ok = install_clear_break(static_cast<MapArg *>(gDeferredArg));
   trace_line("break-armed", ok ? 1U : 0U);
}

// Guard route: the bytes never change.  PAGE_GUARD on the page raises a first-chance
// exception the next time anything there executes, we read the depth view out of the
// registers, and a timer re-arms the guard.  No thread is ever suspended, which is
// the thing that ends a session in seconds.
std::uintptr_t gGuardPage = 0;
DWORD gGuardOriginal = 0;
HANDLE gGuardTimer = nullptr;

void CALLBACK ps_guard_rearm(void *, unsigned char)
{
   if (gGuardPage == 0) return;
   DWORD old = 0;
   VirtualProtect(reinterpret_cast<void *>(gGuardPage), 0x1000,
      gGuardOriginal | PAGE_GUARD, &old);
}

void WINAPI ps_guard_install(void *, unsigned char)
{
   auto *arg = static_cast<MapArg *>(gDeferredArg);
   if (arg == nullptr || arg->bridgeBase == 0) return;
   auto *bridgeBase = reinterpret_cast<unsigned char *>(
      static_cast<std::uintptr_t>(arg->bridgeBase));
   auto *preset = reinterpret_cast<prismshade::windows::BridgeRelayImage *>(
      bridgeBase + prismshade::windows::BridgeClearOffset);
   const std::uintptr_t entry = static_cast<std::uintptr_t>(preset->entry);
   if (entry == 0) { trace_line("guard-entry-missing"); return; }
   if (AddVectoredExceptionHandler(1, ps_clear_break) == nullptr) {
      trace_line("guard-veh-failed");
      return;
   }
   gClearTarget = entry;
   gGuardPage = entry & ~static_cast<std::uintptr_t>(0xFFF);
   MEMORY_BASIC_INFORMATION info{};
   if (VirtualQuery(reinterpret_cast<void *>(gGuardPage), &info, sizeof(info)) == 0) {
      trace_line("guard-query-failed");
      return;
   }
   gGuardOriginal = info.Protect;
   DWORD old = 0;
   if (!VirtualProtect(reinterpret_cast<void *>(gGuardPage), 0x1000,
         gGuardOriginal | PAGE_GUARD, &old)) {
      trace_line("guard-protect-failed", static_cast<unsigned>(GetLastError()));
      return;
   }
   CreateTimerQueueTimer(&gGuardTimer, nullptr,
      reinterpret_cast<WAITORTIMERCALLBACK>(ps_guard_rearm), nullptr, 100, 100, 0);
   trace_line("guard-clear", static_cast<unsigned>(entry & 0xFFFF));
}

// Late arming: the VEH goes in at map time, but nothing touches a thread.  The host
// arms every thread once the renderer is up, because suspending threads during load is
// what ended the sessions that tried to arm immediately.
bool install_clear_break_late(MapArg *arg)
{
   auto *preset = reinterpret_cast<prismshade::windows::BridgeRelayImage *>(
      reinterpret_cast<unsigned char *>(static_cast<std::uintptr_t>(arg->bridgeBase))
      + prismshade::windows::BridgeClearOffset);
   const std::uintptr_t entry = static_cast<std::uintptr_t>(preset->entry);
   if (entry == 0) { trace_line("bp-entry-missing"); return false; }
   if (AddVectoredExceptionHandler(1, ps_clear_break) == nullptr) {
      trace_line("bp-veh-failed");
      return false;
   }
   gClearTarget = entry;
   wchar_t name[96]{};
   _snwprintf_s(name, 96, _TRUNCATE, L"Local\\obj-%lu-b",
      static_cast<unsigned long>(GetCurrentProcessId()));
   HANDLE section = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE,
      0, 4096, name);
   if (section != nullptr) {
      auto *view = static_cast<std::uint64_t *>(MapViewOfFile(section, FILE_MAP_WRITE, 0, 0, 4096));
      if (view != nullptr) view[0] = entry;
   }
   trace_line("bp-ready", static_cast<unsigned>(entry & 0xFFFF));
   return true;
}

bool install_clear_break(MapArg *arg)
{
   auto *bridgeBase = reinterpret_cast<unsigned char *>(
      static_cast<std::uintptr_t>(arg->bridgeBase));
   auto *preset = reinterpret_cast<prismshade::windows::BridgeRelayImage *>(
      bridgeBase + prismshade::windows::BridgeClearOffset);
   const std::uintptr_t entry = static_cast<std::uintptr_t>(preset->entry);
   if (entry == 0) { trace_line("bp-entry-missing"); return false; }
   if (AddVectoredExceptionHandler(1, ps_clear_break) == nullptr) {
      trace_line("bp-veh-failed");
      return false;
   }
   gClearTarget = entry;
   trace_line("bp-clear", static_cast<unsigned>(entry & 0xFFFF));
   arm_all_threads();
   trace_line("bp-armed", 1);
   // Arming happens in the keeper: doing it inline can block on the first thread it
   // suspends, and nothing else on this path would ever run again.
   CreateThread(nullptr, 0, ps_break_keeper, nullptr, 0, nullptr);
   return true;
}

// Vtable route: the context's method table is data, so the depth entry can be
// redirected without ever writing into d3d11's code page.  A patched code page is
// what the client kills itself over a couple of minutes into a session; mapping
// alone survives ten times longer.
// The device probe itself is what kills a client that is still loading: reaching
// through the swapchain for its device while the renderer is coming up ends the
// session in seconds.  So the install waits for a settled frame loop and retries.
bool install_vptr_clear(MapArg *arg);

DWORD WINAPI ps_deferred_install(void *)
{
   Sleep(25000);
   for (int attempt = 0; attempt < 40; ++attempt) {
      if (install_vptr_clear(static_cast<MapArg *>(gDeferredArg))) return 0;
      Sleep(5000);
   }
   trace_line("vptr-gave-up", 1);
   return 0;
}

// Host-supplied object: no COM in here at all.  The table is copied into our own
// page and the only write to client memory is the object's vtable pointer.
bool install_vptr_object(MapArg *arg)
{
   // Every candidate gets the same copy, so whichever object the renderer actually
   // clears through is the one that starts calling us.  One shared table keeps the
   // original clear entry in a single place.
   static void *copy[kCloneEntries]{};
   static bool filled = false;
   if (!filled) {
      for (std::size_t i = 0; i < kCloneEntries; ++i) copy[i] = nullptr;
      filled = true;
   }
   bool any = false;
   for (DWORD index = 0; index < arg->contextCount && index < 8; ++index) {
      auto *object = reinterpret_cast<void *>(
         static_cast<std::uintptr_t>(arg->contextObjects[index]));
      if (object == nullptr) continue;
      auto **original = *reinterpret_cast<void ***>(object);
      if (original == nullptr) continue;
      if (original[53] == reinterpret_cast<void *>(&ps_clear_depth)) continue;
      if (!filled || copy[0] == nullptr) {
         for (std::size_t i = 0; i < kCloneEntries; ++i) copy[i] = original[i];
      }
      gRealClear = reinterpret_cast<ClearFn>(original[53]);
      copy[53] = reinterpret_cast<void *>(&ps_clear_depth);
      DWORD oldProtect = 0;
      if (!VirtualProtect(object, sizeof(void *), PAGE_READWRITE, &oldProtect)) {
         trace_line("vptr-object-protect-failed");
         continue;
      }
      *reinterpret_cast<void ***>(object) = copy;
      DWORD ignored = 0;
      VirtualProtect(object, sizeof(void *), oldProtect, &ignored);
      trace_line("vptr-object", static_cast<unsigned>(
         reinterpret_cast<std::uintptr_t>(original[53]) & 0xFFFF));
      any = true;
   }
   if (!any) trace_line("vptr-no-object");
   return any;
}

// Probe: which of the host's candidates is the context the renderer actually
// calls through.  PSSetShader fires hundreds of times a frame, so a table copy with
// slot 9 pointed here turns a silent object into a counted one.  The count lands in
// %TEMP% so it can be read after the session without a live pipe.
using SetShaderFn = void(STDMETHODCALLTYPE *)(ID3D11DeviceContext *, ID3D11PixelShader *,
   ID3D11ClassInstance *const *, UINT);
SetShaderFn gRealSetShader = nullptr;
volatile LONG gProbeCalls = 0;

void STDMETHODCALLTYPE ps_probe_set_shader(ID3D11DeviceContext *context,
   ID3D11PixelShader *shader, ID3D11ClassInstance *const *instances, UINT count)
{
   const LONG calls = InterlockedIncrement(&gProbeCalls);
   if (calls == 1 || (calls % 240) == 0) {
      wchar_t folder[MAX_PATH]{};
      wchar_t path[MAX_PATH]{};
      if (GetTempPathW(MAX_PATH, folder) != 0
         && _snwprintf_s(path, MAX_PATH, _TRUNCATE, L"%lsprismshade-probe-%lu.txt", folder,
            static_cast<unsigned long>(GetCurrentProcessId())) > 0) {
         HANDLE file = CreateFileW(path, GENERIC_WRITE, FILE_SHARE_READ, nullptr,
            CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
         if (file != INVALID_HANDLE_VALUE) {
            char text[64]{};
            const int length = _snprintf_s(text, sizeof(text), _TRUNCATE, "%ld\n", calls);
            DWORD wrote = 0;
            if (length > 0) WriteFile(file, text, static_cast<DWORD>(length), &wrote, nullptr);
            CloseHandle(file);
         }
      }
   }
   if (gRealSetShader != nullptr) gRealSetShader(context, shader, instances, count);
}

bool install_probe(MapArg *arg)
{
   static void *copy[160]{};
   bool any = false;
   for (DWORD index = 0; index < arg->contextCount && index < 8; ++index) {
      auto *object = reinterpret_cast<void *>(
         static_cast<std::uintptr_t>(arg->contextObjects[index]));
      if (object == nullptr) continue;
      auto **table = *reinterpret_cast<void ***>(object);
      if (table == nullptr || table[9] == nullptr) continue;
      if (table[9] == reinterpret_cast<void *>(&ps_probe_set_shader)) continue;
      if (copy[0] == nullptr) {
         for (int i = 0; i < 160; ++i) copy[i] = table[i];
         gRealSetShader = reinterpret_cast<SetShaderFn>(table[9]);
         copy[9] = reinterpret_cast<void *>(&ps_probe_set_shader);
      }
      DWORD old = 0;
      if (!VirtualProtect(object, sizeof(void *), PAGE_READWRITE, &old)) continue;
      InterlockedExchangePointer(reinterpret_cast<void *volatile *>(object),
         static_cast<void *>(copy));
      DWORD ignored = 0;
      VirtualProtect(object, sizeof(void *), old, &ignored);
      trace_line("probe-object", static_cast<unsigned>(
         reinterpret_cast<std::uintptr_t>(object) & 0xFFFF));
      any = true;
   }
   return any;
}

// Shared-table route: the method table itself lives in d3d11's read-only data, not
// in its code page.  Swapping the single clear entry there reaches every context at
// once, including the cached pointers the renderer holds, and writes a qword of
// data instead of twelve bytes of instructions.
bool install_vtable_slot(MapArg *arg)
{
   bool any = false;
   for (DWORD index = 0; index < arg->contextCount && index < 8; ++index) {
      auto *object = reinterpret_cast<void *>(
         static_cast<std::uintptr_t>(arg->contextObjects[index]));
      if (object == nullptr) continue;
      auto **table = *reinterpret_cast<void ***>(object);
      if (table == nullptr) continue;
      if (table[53] == reinterpret_cast<void *>(&ps_clear_depth)) { any = true; continue; }
      const auto entry = reinterpret_cast<std::uintptr_t>(table[53]);
      if (entry < 0x10000) continue;
      gRealClear = reinterpret_cast<ClearFn>(entry);
      DWORD old = 0;
      if (!VirtualProtect(&table[53], sizeof(void *), PAGE_READWRITE, &old)) {
         trace_line("vtable-slot-protect-failed");
         continue;
      }
      InterlockedExchangePointer(reinterpret_cast<void *volatile *>(&table[53]),
         reinterpret_cast<void *>(&ps_clear_depth));
      DWORD ignored = 0;
      VirtualProtect(&table[53], sizeof(void *), old, &ignored);
      trace_line("vtable-slot", static_cast<unsigned>(
         reinterpret_cast<std::uintptr_t>(table) & 0xFFFF));
      any = true;
   }
   if (!any) trace_line("vtable-slot-none");
   return any;
}

bool install_vptr_clear(MapArg *arg)
{
   auto *swap = reinterpret_cast<IDXGISwapChain *>(
      static_cast<std::uintptr_t>(arg->swapchainObject));
   if (swap == nullptr) { trace_line("vtable-no-swapchain"); return false; }
   ID3D11Device *device = nullptr;
   if (FAILED(swap->GetDevice(__uuidof(ID3D11Device),
         reinterpret_cast<void **>(&device))) || device == nullptr) {
      trace_line("vtable-no-device");
      return false;
   }
   ID3D11DeviceContext *context = nullptr;
   device->GetImmediateContext(&context);
   device->Release();
   if (context == nullptr) { trace_line("vtable-no-context"); return false; }

   // Copy the method table instead of editing it.  The original lives in d3d11's
   // read-only data, which the client guards; a copy lives in our own page and the
   // only write is the object's vtable pointer - a heap pointer, not module memory.
   static bool installed = false;
   if (installed) { context->Release(); return true; }
   auto **original = *reinterpret_cast<void ***>(context);
   static void *copy[kCloneEntries]{};
   for (std::size_t i = 0; i < kCloneEntries; ++i) copy[i] = original[i];
   gRealClear = reinterpret_cast<ClearFn>(original[53]);
   copy[53] = reinterpret_cast<void *>(&ps_clear_depth);
   DWORD oldProtect = 0;
   if (!VirtualProtect(context, sizeof(void *), PAGE_READWRITE, &oldProtect)) {
      context->Release();
      trace_line("vptr-protect-failed");
      return false;
   }
   *reinterpret_cast<void ***>(context) = copy;
   DWORD ignored = 0;
   VirtualProtect(context, sizeof(void *), oldProtect, &ignored);
   installed = true;
   context->Release();
   trace_line("vptr-clear", static_cast<unsigned>(
      reinterpret_cast<std::uintptr_t>(original[53]) & 0xFFFF));
   return true;
}

bool publish_clear_relay(MapArg *arg)
{
   auto *bridgeBase = reinterpret_cast<unsigned char *>(
      static_cast<std::uintptr_t>(arg->bridgeBase));
   auto *preset = reinterpret_cast<prismshade::windows::BridgeRelayImage *>(
      bridgeBase + prismshade::windows::BridgeClearOffset);
   void *entry = reinterpret_cast<void *>(static_cast<std::uintptr_t>(preset->entry));
   if (entry == nullptr) { trace_line("clear-entry-missing"); return false; }
   const bool ok = publish_relay(arg, entry, reinterpret_cast<void *>(&ps_clear_depth),
      prismshade::windows::BridgeClearOffset, prismshade::windows::BridgeClearStepsOffset,
      // 64-byte slots: the host refuses anything else, and 0xE0 is only 32-aligned.
      0x100, "clear-relay", "clear-relay-refused");
   if (ok) gRealClear = reinterpret_cast<ClearFn>(
      static_cast<std::uintptr_t>(arg->trampolineBase + 0x100));
   return ok;
}

bool publish_present_relay(MapArg *arg)
{
   const bool ok = publish_relay(arg, reinterpret_cast<void *>(
         static_cast<std::uintptr_t>(arg != nullptr ? arg->hookTargets[0] : 0)),
      reinterpret_cast<void *>(&ps_present), prismshade::windows::BridgeRelayOffset,
      prismshade::windows::BridgeRelayStepsOffset, 0, "present-relay", "present-relay-refused");
   if (ok) gRealPresent = reinterpret_cast<PresentFn>(
      static_cast<std::uintptr_t>(arg->trampolineBase));
   return ok;
}

// The mid-frame entry is d3d11's own OMSetRenderTargets, resolved by the host as
// client d3d11 base + the slot-33 RVA of its own device.  Nothing in dxgi is
// touched and no hook is needed to learn the address.
bool publish_om_relay(MapArg *arg)
{
   // A device created here deadlocks the entry inside the guarded client (measured:
   // entry-timeout after 30 s, stage 3), so the address comes from the host, which
   // learned it from its own d3d11 device and the module's RVA.  The record is
   // written before the stub dispatches, so it is already there.
   auto *bridgeBase = reinterpret_cast<unsigned char *>(
      static_cast<std::uintptr_t>(arg->bridgeBase));
   auto *preset = reinterpret_cast<prismshade::windows::BridgeRelayImage *>(
      bridgeBase + prismshade::windows::BridgeRelay2Offset);
   void *entry = reinterpret_cast<void *>(static_cast<std::uintptr_t>(preset->entry));
   if (entry == nullptr) { trace_line("om-entry-missing"); return false; }
   const bool ok = publish_relay(arg, entry, reinterpret_cast<void *>(&ps_om_set),
      prismshade::windows::BridgeRelay2Offset, prismshade::windows::BridgeRelay2StepsOffset,
      0x80, "om-relay", "om-relay-refused");
   if (ok) gRealOMSet = reinterpret_cast<OMSetFn>(
      static_cast<std::uintptr_t>(arg->trampolineBase + 0x80));
   return ok;
}

// ── thunk ─────────────────────────────────────────────────────────────────────
// The cave holds `mov rax, address ; jmp rax`, so the call arrives here with the
// context in rcx and the shader arguments untouched.
void capture_from_context();

bool flag_present(const wchar_t *name)
{
   wchar_t folder[MAX_PATH]{};
   if (GetTempPathW(MAX_PATH, folder) == 0) return false;
   wchar_t path[MAX_PATH]{};
   _snwprintf_s(path, MAX_PATH, _TRUNCATE, L"%ls%ls", folder, name);
   return GetFileAttributesW(path) != INVALID_FILE_ATTRIBUTES;
}

void STDMETHODCALLTYPE ps_set_shader(ID3D11DeviceContext *context, ID3D11PixelShader *shader,
   ID3D11ClassInstance *const *instances, UINT count)
{
   if (gHit != nullptr) SetEvent(gHit);
   // Forward-only mode separates "the clone is in use" from "the copy did
   // something the client hates".
   if (!flag_present(L"prismshade-thunk-forward.flag")) capture_from_context();
   if (gOriginalPSSetShader != nullptr) gOriginalPSSetShader(context, shader, instances, count);
}

void capture_from_context()
{
   if (gDevice == nullptr || gContext == nullptr || gSwapWidth == 0) return;
   // Twice a frame is plenty; this call fires for every material in the scene.
   const std::uint64_t now = GetTickCount64();
   if (now - gLastCopy < 5) return;

   // The call goes through the interface, not a hand-picked slot.  Slot 33 is
   // OMSetRenderTargets - reading it as the getter handed a garbage view pointer
   // to the setter, which is what ended every capture run at the first Present.
   ID3D11RenderTargetView *target = nullptr;
   ID3D11DepthStencilView *depth = nullptr;
   static unsigned omTraces = 0;
   if (omTraces < 3) { ++omTraces; trace_line("ps-om"); }
   gContext->OMGetRenderTargets(1, &target, &depth);
   static unsigned gotTraces = 0;
   if (gotTraces < 3) {
      ++gotTraces;
      trace_line("ps-got", (target != nullptr ? 1U : 0U) + (depth != nullptr ? 2U : 0U));
   }
   if (target != nullptr) target->Release();
   if (depth == nullptr) return;
   ID3D11Resource *resource = nullptr;
   depth->GetResource(&resource);
   depth->Release();
   if (resource != nullptr) {
      if (gotTraces <= 3) trace_line("ps-res");
      ID3D11Texture2D *texture = nullptr;
      if (SUCCEEDED(resource->QueryInterface(__uuidof(ID3D11Texture2D),
            reinterpret_cast<void **>(&texture))) && texture != nullptr) {
         D3D11_TEXTURE2D_DESC desc{};
         texture->GetDesc(&desc);
         if (gotTraces <= 3) trace_line("ps-desc", desc.Width);
         const bool shape = desc.Width == gSwapWidth && desc.Height == gSwapHeight
            && desc.SampleDesc.Count == 1;
         if (shape) {
            gLastCopy = now;
            static unsigned copyTraces = 0;
            if (copyTraces < 3) { ++copyTraces; trace_line("ps-copy"); }
            const bool copied = prismshade::windows::proxy_depth_capture(gDevice, gContext,
               texture, ++gFrame);
            static unsigned reported = 0;
            if (copied && reported++ < 3) trace_line("capture", reported);
         }
         texture->Release();
      }
      resource->Release();
   }
}

// ── code cave ─────────────────────────────────────────────────────────────────
// A run of padding in an already-loaded module's .text, made executable again
// after the 12-byte thunk is written.  The address resolves to MEM_IMAGE inside a
// legitimate module, which is the point.
// Every loaded module's executable sections are walked in the process that owns
// them: the run that only tried a fixed list of DLLs found no cave at all and
// returned before the clone.  Padding runs of 0x00 / 0xCC / 0x90 of sixteen bytes
// or more are what a thunk needs.
bool cave_run(const std::uint8_t *begin, SIZE_T size, SIZE_T need, std::uint8_t **found)
{
   SIZE_T run = 0;
   std::uint8_t kind = 0;
   for (SIZE_T offset = 0; offset < size; ++offset) {
      const std::uint8_t value = begin[offset];
      const bool pad = value == 0x00 || value == 0xCC || value == 0x90;
      if (pad && (run == 0 || value == kind)) {
         kind = value;
         if (++run >= need) {
            *found = const_cast<std::uint8_t *>(begin + offset - (need - 1));
            return true;
         }
      } else if (pad) {
         kind = value;
         run = 1;
      } else {
         run = 0;
      }
   }
   return false;
}

void *find_cave(SIZE_T need)
{
   const DWORD pid = GetCurrentProcessId();
   HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPMODULE | TH32CS_SNAPMODULE32, pid);
   if (snapshot == INVALID_HANDLE_VALUE) { trace_line("cave-snapshot-failed"); return nullptr; }
   unsigned scanned = 0;
   void *found = nullptr;
   MODULEENTRY32W entry{};
   entry.dwSize = sizeof(entry);
   if (Module32FirstW(snapshot, &entry)) {
      do {
         // Never this client's own modules: their .text is hashed, and a rewritten
         // byte there is a different failure than the one being measured.
         bool ownModule = false;
         for (const wchar_t *name = entry.szModule; name[0] != 0 && name[1] != 0
              && name[2] != 0; ++name) {
            if ((name[0] == L'o' || name[0] == L'O')
                && (name[1] == L'b' || name[1] == L'B')
                && (name[2] == L'l' || name[2] == L'L')) { ownModule = true; break; }
         }
         if (ownModule) continue;
         const auto *base = reinterpret_cast<const std::uint8_t *>(entry.modBaseAddr);
         if (base == nullptr) continue;
         const auto *dos = reinterpret_cast<const IMAGE_DOS_HEADER *>(base);
         if (dos->e_magic != IMAGE_DOS_SIGNATURE) continue;
         const auto *nt = reinterpret_cast<const IMAGE_NT_HEADERS64 *>(base + dos->e_lfanew);
         if (nt->Signature != IMAGE_NT_SIGNATURE) continue;
         ++scanned;
         const IMAGE_SECTION_HEADER *section = IMAGE_FIRST_SECTION(nt);
         for (unsigned i = 0; i < nt->FileHeader.NumberOfSections; ++i) {
            if ((section[i].Characteristics & IMAGE_SCN_MEM_EXECUTE) == 0) continue;
            std::uint8_t *candidate = nullptr;
            const auto *begin = base + section[i].VirtualAddress;
            if (cave_run(begin, section[i].Misc.VirtualSize, need, &candidate)) {
               found = candidate;
               break;
            }
         }
         if (found != nullptr) break;
      } while (Module32NextW(snapshot, &entry));
   }
   CloseHandle(snapshot);
   trace_line("cave-scanned", scanned);
   if (found == nullptr) trace_line("cave-none");
   return found;
}

void *install_thunk(void *target)
{
   void *cave = find_cave();
   if (cave == nullptr) return nullptr;
   DWORD old = 0;
   if (!VirtualProtect(cave, 32, PAGE_EXECUTE_READWRITE, &old)) return nullptr;
   std::uint8_t code[12] = {0x48, 0xB8, 0, 0, 0, 0, 0, 0, 0, 0, 0xFF, 0xE0};
   const std::uint64_t address = reinterpret_cast<std::uint64_t>(target);
   std::memcpy(code + 2, &address, sizeof(address));
   std::memcpy(cave, code, sizeof(code));
   FlushInstructionCache(GetCurrentProcess(), cave, sizeof(code));
   DWORD ignored = 0;
   VirtualProtect(cave, 32, old, &ignored);
   return cave;
}

// ── attach ────────────────────────────────────────────────────────────────────
bool clone_vtable()
{
   void **original = *reinterpret_cast<void ***>(gContext);
   trace_line("vtable", static_cast<unsigned>(
      reinterpret_cast<std::uintptr_t>(original) & 0xFFFFFFFFu));
   if (original == nullptr) { trace_line("vtable-null"); return false; }
   // The clone sits one qword above the vptr: the complete-object-locator slot the
   // RTTI walk reads stays where the original had it, so the clone is identical
   // except for the single entry replaced below.
   auto *page = static_cast<std::uint8_t *>(VirtualAlloc(nullptr, 4096,
      MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
   if (page == nullptr) { trace_line("clone-alloc-failed", GetLastError()); return false; }
   void **clone = reinterpret_cast<void **>(page + 8);
   for (std::size_t i = 0; i < kCloneEntries; ++i) clone[i] = original[i];
   // Slot 0 is the qword below the vptr: the RTTI locator.
   clone[-1] = original[-1];
   gClone = clone;
   gOriginalPSSetShader = reinterpret_cast<PSSetShaderFn>(original[kSetShaderSlot]);
   clone[kSetShaderSlot] = gCave;
   return true;
}

bool flip_vptr()
{
   if (gContext == nullptr || gClone == nullptr) return false;
   auto **object = reinterpret_cast<void **>(gContext);
   DWORD old = 0;
   if (!VirtualProtect(object, sizeof(void *), PAGE_READWRITE, &old)) {
      trace_line("flip-protect-failed");
      return false;
   }
   InterlockedExchangePointer(reinterpret_cast<void *volatile *>(object),
      static_cast<void *>(gClone));
   DWORD ignored = 0;
   VirtualProtect(object, sizeof(void *), old, &ignored);
   trace_line("flipped");
   return true;
}

// The host reads this and does the one 8-byte write.  Two lines of hex: the
// object to repoint, then the table to point it at.
void write_flip_file()
{
   wchar_t folder[MAX_PATH]{};
   if (GetTempPathW(MAX_PATH, folder) == 0) return;
   wchar_t path[MAX_PATH]{};
   _snwprintf_s(path, MAX_PATH, _TRUNCATE, L"%lsprismshade-flip-%lu.txt", folder,
      static_cast<unsigned long>(GetCurrentProcessId()));
   HANDLE file = CreateFileW(path, GENERIC_WRITE, FILE_SHARE_READ, nullptr, CREATE_ALWAYS,
      FILE_ATTRIBUTE_NORMAL, nullptr);
   if (file == INVALID_HANDLE_VALUE) return;
   char text[64]{};
   const int length = _snprintf_s(text, sizeof(text), _TRUNCATE, "%llx %llx\x0a",
      static_cast<unsigned long long>(reinterpret_cast<std::uintptr_t>(gContext)),
      static_cast<unsigned long long>(reinterpret_cast<std::uintptr_t>(gClone)));
   DWORD wrote = 0;
   if (length > 0) WriteFile(file, text, static_cast<DWORD>(length), &wrote, nullptr);
   CloseHandle(file);
}

bool attach(IDXGISwapChain *swap)
{
   if (swap == nullptr) return false;
   trace_line("attach");
   DXGI_SWAP_CHAIN_DESC shape{};
   if (FAILED(swap->GetDesc(&shape))) { trace_line("desc-failed"); return false; }
   gSwapWidth = shape.BufferDesc.Width;
   gSwapHeight = shape.BufferDesc.Height;
   trace_line("desc", gSwapWidth);
   if (FAILED(swap->GetDevice(__uuidof(ID3D11Device),
         reinterpret_cast<void **>(&gDevice))) || gDevice == nullptr) {
      trace_line("device-failed");
      return false;
   }
   gDevice->GetImmediateContext(&gContext);
   if (gContext == nullptr) { trace_line("context-failed"); return false; }
   trace_line("context");
   gSwap = swap;

   // The thunk is our own compiled function.  Finding a cave means walking every
   // module, and the run that did that was killed mid-scan: the scan takes long
   // enough that the client sees the image while its headers are still intact.
   gCave = reinterpret_cast<void *>(&ps_set_shader);
   trace_line("thunk");
   // Named for the host: it waits on this instead of reading a trace file, so a
   // hit is visible even if the session ends in the same frame.
   wchar_t hitName[64]{};
   _snwprintf_s(hitName, _TRUNCATE, L"Local\\PrismShadeHit-%lu",
      static_cast<unsigned long>(GetCurrentProcessId()));
   gHit = CreateEventW(nullptr, TRUE, FALSE, hitName);
   if (!clone_vtable()) return false;
   trace_line("clone");
   // Lazy flip: the object is repointed from a thread of our own, after the first
   // frames, never from inside a render call.  The run that flipped inline died
   // with the flip as the last line.
   // The flip is done by the host, not from here.  Every inline flip ends the
   // session, and so does a thread started from this image (it never runs); the
   // one shape left is the object being repointed from outside, a couple of
   // seconds after the clone is in place.
   if (flag_present(L"prismshade-probe-protect.flag")) {
      // Nothing written, nothing redirected: one page of a loaded module is made
      // writable and executable and put back.  If this alone ends the session,
      // the client watches protection changes; if it survives, the watch is on
      // what the page holds.
      HMODULE probeModule = GetModuleHandleW(L"user32.dll");
      auto *probe = probeModule != nullptr
         ? reinterpret_cast<std::uint8_t *>(probeModule) + 0x1000 : nullptr;
      DWORD probeOld = 0;
      if (probe != nullptr
          && VirtualProtect(probe, 0x1000, PAGE_EXECUTE_READWRITE, &probeOld)) {
         trace_line("probe-rwx");
         DWORD ignored = 0;
         VirtualProtect(probe, 0x1000, probeOld, &ignored);
         trace_line("probe-restored");
      } else {
         trace_line("probe-failed", GetLastError());
      }
   } else if (flag_present(L"prismshade-patch-table.flag")) {
      // No object write at all: the slot is replaced inside the original table
      // itself.  Every flip of an object ended the session here, so this asks
      // whether the table's own page is watched the same way.
      auto **table = *reinterpret_cast<void ***>(gContext);
      DWORD tableOld = 0;
      if (!VirtualProtect(&table[kSetShaderSlot], sizeof(void *), PAGE_READWRITE, &tableOld)) {
         trace_line("table-protect-failed");
      } else {
         InterlockedExchangePointer(reinterpret_cast<void *volatile *>(
            &table[kSetShaderSlot]), gCave);
         DWORD ignored = 0;
         VirtualProtect(&table[kSetShaderSlot], sizeof(void *), tableOld, &ignored);
         trace_line("table-patched");
      }
   } else if (flag_present(L"prismshade-flip-inline.flag")) {
      // Same 8-byte write, from inside the process.  The host-side write and the
      // write that changes nothing both ended the session; this is the shape the
      // working version uses, with the full 160-entry clone.
      flip_vptr();
   } else {
      write_flip_file();
      trace_line("flip-deferred");
   }
   trace_line("attached");
   return true;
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
   // Consumed once: the same pointer read by a later run names an object that
   // may already be gone, or a recycled one.
   DeleteFileW(path);
   if (!ok || read == 0) return 0;
   text[read] = 0;
   std::uintptr_t pointer = 0;
   if (!prismshade::windows::proxy_handoff_pointer(text, pointer)) return 0;
   return static_cast<unsigned long long>(pointer);
}

bool handoff_readable(IDXGISwapChain *chain)
{
   // The pointer arrives through a file any same-user process can write.  A
   // guarded GetDesc is the only claim that can be checked without knowing the
   // object: a stale or forged address faults here instead of in attach.
   DXGI_SWAP_CHAIN_DESC shape{};
   __try {
      return SUCCEEDED(chain->GetDesc(&shape));
   } __except (EXCEPTION_EXECUTE_HANDLER) {
      return false;
   }
}

}   // namespace

// /ENTRY: no CRT in front of this, and it returns zero - the host treats any
// other result as a failed start and unmaps the image.
extern "C" int __stdcall ProducerStartup(void *argument)
{
   trace_line("entry");
   gArgument = argument;
   // Feeder mode: publish the Present relay and stop.  No clone, no flip, no
   // write anywhere in the client - the host owns the trampoline and the jump.
   if (flag_present(L"prismshade-present-feed.flag")) {
      auto *arg = static_cast<MapArg *>(argument);
      // Never fall through to the clone/flip in feeder mode: an argument this
      // image cannot read must leave the client untouched, not kill it.
      // The loader calls this entry too, with the module handle in the argument
      // slot, so a readable pointer is not the same thing as our page: the size
      // word and the image base have to both name this image before anything is
      // published.  Anything else falls back to the address file.
      // A mapped image is not registered with the loader, so GetModuleHandleW
      // names the client's own module here and any image-base comparison is false
      // by construction.  The size word plus a bridge page the mapper only writes
      // for this image is what a real argument page has.
      const auto matches = [](void *candidate) {
         const auto *probe = static_cast<const MapArg *>(candidate);
         if (candidate == nullptr) return false;
         __try {
            return probe->structSize == sizeof(MapArg) && probe->bridgeBase != 0
               && probe->trampolineBase != 0;
         } __except (EXCEPTION_EXECUTE_HANDLER) {
            return false;
         }
      };
      trace_line("present-arg-size", matches(argument) ? arg->structSize : 0U);
      trace_line("present-expected-size", static_cast<unsigned>(sizeof(MapArg)));
      if (!matches(argument)) {
         wchar_t folder[MAX_PATH]{};
         if (GetTempPathW(MAX_PATH, folder) != 0) {
            wchar_t file[MAX_PATH]{};
            _snwprintf_s(file, MAX_PATH, _TRUNCATE, L"%lsprismshade-maparg-%lu.txt", folder,
               static_cast<unsigned long>(GetCurrentProcessId()));
            HANDLE in = CreateFileW(file, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
               nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
            if (in != INVALID_HANDLE_VALUE) {
               char text[40]{};
               DWORD read = 0;
               if (ReadFile(in, text, sizeof(text) - 1, &read, nullptr) && read > 0) {
                  text[read] = 0;
                  void *fromFile = reinterpret_cast<void *>(
                     static_cast<std::uintptr_t>(_strtoui64(text, nullptr, 16)));
                  if (matches(fromFile)) argument = fromFile;
               }
               CloseHandle(in);
            }
         }
      }
      if (argument != nullptr && matches(argument)) {
         gArgument = argument;
         // Feed mode installs the mid-frame entry only.  Present is not touched:
         // a detour there ends the client within three frames even when it does
         // nothing but forward.
         // One patch by default: the clear entry, which is where a depth view is
         // actually handed over.  The OM entries stay available behind a flag, and
         // the fewer code pages touched the longer the session lasts.
         // Isolation switch: map and seed the records but touch no code page.
         // A session that dies with this on says the patch is not the cause.
         if (flag_present(L"prismshade-canary.flag"))
            patch_canary();
         if (!flag_present(L"prismshade-map-only.flag")) {
            // Code patch by default: the vtable swap gets the client killed within
            // twenty seconds, the code page lasts about two minutes, and mapping
            // with no patch at all survives as long as the session does.
            // Object vtable first: it writes one heap pointer and no module memory.
            // The code patch is kept behind a flag because it ends the session at
            // about two minutes, measured, with the hook doing nothing at all.
            if (flag_present(L"prismshade-code-patch.flag"))
               publish_clear_relay(static_cast<MapArg *>(argument));
            else if (flag_present(L"prismshade-break-late.flag"))
               install_clear_break_late(static_cast<MapArg *>(argument));
            else if (flag_present(L"prismshade-break.flag"))
               install_clear_break(static_cast<MapArg *>(argument));
            else if (flag_present(L"prismshade-vptr.flag"))
               install_vptr_object(static_cast<MapArg *>(argument));
            else if (flag_present(L"prismshade-rehunt.flag")) {
               // The host patches the context objects itself, after the renderer has
               // created them.  All this side does is name its detour and the real
               // entry in the bridge record, and remember the entry to forward to.
               auto *preset = reinterpret_cast<prismshade::windows::BridgeRelayImage *>(
                  reinterpret_cast<unsigned char *>(
                     static_cast<std::uintptr_t>(static_cast<MapArg *>(argument)->bridgeBase))
                  + prismshade::windows::BridgeClearOffset);
               const std::uint64_t entry = preset->entry;
               preset->detour = reinterpret_cast<std::uint64_t>(&ps_clear_depth);
               preset->entry = entry;
               InterlockedIncrement64(reinterpret_cast<volatile LONG64 *>(&preset->sequence));
               if (entry != 0) gRealClear = reinterpret_cast<ClearFn>(entry);
               // The host needs the detour address and cannot find it from outside:
               // the image is unbacked memory with no module to enumerate.  A named
               // section carries it, the same way the depth record does.
               wchar_t name[96]{};
               _snwprintf_s(name, 96, _TRUNCATE, L"Local\\obj-%lu-a",
                  static_cast<unsigned long>(GetCurrentProcessId()));
               HANDLE section = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr,
                  PAGE_READWRITE, 0, 4096, name);
               if (section != nullptr) {
                  auto *view = static_cast<std::uint64_t *>(
                     MapViewOfFile(section, FILE_MAP_WRITE, 0, 0, 4096));
                  if (view != nullptr) {
                     view[0] = entry;
                     view[1] = reinterpret_cast<std::uint64_t>(&ps_clear_depth);
                  }
               }
               trace_line("rehunt-ready", static_cast<unsigned>(entry & 0xFFFF));
            }
            else if (flag_present(L"prismshade-probe.flag"))
               install_probe(static_cast<MapArg *>(argument));
            else if (flag_present(L"prismshade-vtable-slot.flag"))
               install_vtable_slot(static_cast<MapArg *>(argument));
            else {
               // Hardware breakpoint, armed after the client has settled: no byte
               // of d3d11 changes, no page protection changes, and suspending a
               // thread during load is what made the immediate install fatal.
               gDeferredArg = argument;
               // A thread of our own never starts inside this client, and the entry
               // thread cannot block (the map is only delivered when it returns), so
               // the install rides a system timer-queue thread instead.
               // PAGE_GUARD on the clear page wedges the client: the page holds hot
               // neighbours, every execution traps, and re-arming it turns the
               // renderer into an exception storm.  Off unless asked for by name.
               if (flag_present(L"prismshade-guard.flag"))
                  ps_guard_install(nullptr, 0);
               else
                  trace_line("hook-off", 1);
            }
         }
         else
            trace_line("map-only", 1);
         if (flag_present(L"prismshade-om-relay.flag"))
            publish_om_relay(static_cast<MapArg *>(argument));
      }
      return 0;
   }
   const unsigned long long value = read_handoff();
   trace_line("handoff", static_cast<unsigned>(value & 0xFFFFFFFFu));
   if (value != 0 && !gAttached) {
      auto *chain = reinterpret_cast<IDXGISwapChain *>(static_cast<std::uintptr_t>(value));
      if (handoff_readable(chain)) {
         gAttached = attach(chain);
      } else {
         trace_line("handoff-unreadable", 1);
      }
      trace_line("attach-result", gAttached ? 1U : 0U);
   }
   return 0;
}

extern "C" __declspec(dllexport) unsigned long __stdcall DxCacheStartThread(void *)
{
   return static_cast<unsigned long>(ProducerStartup(nullptr));
}
