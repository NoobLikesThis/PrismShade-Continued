#include "MSDepthCapture.h"
#include "MSDepthPublisher.h"
#include "MSSharedDepth.h"
#include "MSColorPublisher.h"
#include "../platform/MSProcessLog.h"
#include "../platform/MSCaptureCompatibility.h"

// MinHook shim exports live in a C translation unit.
extern "C" {
   BOOL PsShimInstalled(void);
   SIZE_T PsQuery(void *address, MEMORY_BASIC_INFORMATION *info, SIZE_T size);
   LPVOID PsAlloc(void *address, SIZE_T size, DWORD protect);
   BOOL PsFree(void *address);
}


// Raw step log for live bring-up builds only.  A hardened build must not write
// C:\Users\Public\ps_rt.log from inside the target: the file path and the step
// strings are a static signature, and the write itself is observable.
#ifdef PRISMSHADE_RUNTIME_DIAG
static LARGE_INTEGER diagFreq{};
static LARGE_INTEGER diagStart{};
static unsigned long long diag_elapsed_ms()
{
   if (diagFreq.QuadPart == 0) QueryPerformanceFrequency(&diagFreq);
   if (diagStart.QuadPart == 0) QueryPerformanceCounter(&diagStart);
   LARGE_INTEGER now{};
   QueryPerformanceCounter(&now);
   return static_cast<unsigned long long>((now.QuadPart - diagStart.QuadPart) * 1000 / diagFreq.QuadPart);
}
static void diag_step_impl(const char *msg)
{
   HANDLE f = CreateFileA(crash_log_path(),
      GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
      nullptr, OPEN_ALWAYS, 0, nullptr);
   if (f == INVALID_HANDLE_VALUE) return;
   SetFilePointer(f, 0, nullptr, FILE_END);
   char line[384]{};
   unsigned used = 0;
   unsigned long long elapsed = diag_elapsed_ms();
   char digits[24];
   int digitCount = 0;
   if (elapsed == 0) digits[digitCount++] = '0';
   while (elapsed != 0) { digits[digitCount++] = static_cast<char>('0' + (elapsed % 10)); elapsed /= 10; }
   line[used++] = '+';
   while (digitCount > 0) line[used++] = digits[--digitCount];
   line[used++] = 'm'; line[used++] = 's'; line[used++] = ' ';
   for (const char *p = msg; *p && used + 1 < sizeof(line); ++p) line[used++] = *p;
   line[used] = 0;
   DWORD n = 0;
   WriteFile(f, line, static_cast<DWORD>(lstrlenA(line)), &n, nullptr);
   CloseHandle(f);
}

// "tag=0x<hex>" into the same raw step log; used to report MinHook statuses.
static void diag_value_impl(const char *tag, unsigned long long value)
{
   char line[160]{};
   unsigned used = 0;
   for (const char *p = tag; *p && used + 2 < sizeof(line); ++p) line[used++] = *p;
   line[used++] = '=';
   line[used++] = '0';
   line[used++] = 'x';
   static const char hex[] = "0123456789abcdef";
   bool started = false;
   for (int shift = 60; shift >= 0; shift -= 4) {
      const unsigned digit = static_cast<unsigned>((value >> shift) & 0xF);
      if (!started && digit == 0 && shift != 0) continue;
      started = true;
      if (used + 2 >= sizeof(line)) break;
      line[used++] = hex[digit];
   }
   line[used++] = '\n';
   line[used] = '\0';
   diag_step_impl(line);
}
// "tag=aa bb cc" — raw bytes, used to see what a hook patch actually replaced.
static void diag_bytes_impl(const char *tag, const void *data, unsigned count)
{
   char line[256]{};
   unsigned used = 0;
   for (const char *p = tag; *p && used + 3 < sizeof(line); ++p) line[used++] = *p;
   line[used++] = '=';
   static const char hex[] = "0123456789abcdef";
   const auto *bytes = static_cast<const unsigned char *>(data);
   for (unsigned i = 0; i < count && used + 3 < sizeof(line); ++i) {
      if (i) line[used++] = ' ';
      line[used++] = hex[bytes[i] >> 4];
      line[used++] = hex[bytes[i] & 0xF];
   }
   line[used++] = '\n';
   line[used] = '\0';
   diag_step_impl(line);
}
#define diag_step(message) diag_step_impl(message)
#define diag_value(tag, value) diag_value_impl(tag, value)
#define diag_bytes(tag, data, count) diag_bytes_impl(tag, data, count)
#else
#define diag_step(message) ((void)0)
#define diag_value(tag, value) ((void)0)
#define diag_bytes(tag, data, count) ((void)0)
#endif

#include <d3d11.h>
#include <dxgi1_2.h>
#include <dxgi.h>
#include <wrl/client.h>
#include "MinHook.h"

#include <array>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <memory>
#include <vector>
#include <tlhelp32.h>

namespace prismshade::windows {

using Microsoft::WRL::ComPtr;
using Present = HRESULT (STDMETHODCALLTYPE *)(IDXGISwapChain *, UINT, UINT);
using Draw = void (STDMETHODCALLTYPE *)(ID3D11DeviceContext *, UINT, UINT);
using DrawIndexed = void (STDMETHODCALLTYPE *)(ID3D11DeviceContext *, UINT, UINT, INT);
using DrawInstanced = void (STDMETHODCALLTYPE *)(ID3D11DeviceContext *, UINT, UINT, UINT, UINT);
using DrawIndexedInstanced = void (STDMETHODCALLTYPE *)(ID3D11DeviceContext *, UINT, UINT, UINT, INT, UINT);

// ── crash report ─────────────────────────────────────────────────────────────
// Writes the faulting module and RIP from an exception filter.  It runs only
// while the process is already dying, so a healthy client never touches the
// disk, and the module name is what separates a fault in our detour from a
// client-side integrity kill.  A vectored handler is used so the client's own
// crash handler still sees the exception.
static const char *crash_log_path()
{
   static char path[MAX_PATH + 16]{};
   if (path[0] != 0) return path;
   char directory[MAX_PATH]{};
   const DWORD length = GetTempPathA(MAX_PATH, directory);
   if (length == 0 || length >= MAX_PATH) return "dxc.log";
   snprintf(path, sizeof(path), "%sdxc.log", directory);
   return path;
}

static void crash_write(const char *line)
{
   HANDLE file = CreateFileA(crash_log_path(), GENERIC_WRITE,
      FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_ALWAYS, 0, nullptr);
   if (file == INVALID_HANDLE_VALUE) return;
   SetFilePointer(file, 0, nullptr, FILE_END);
   DWORD written = 0;
   WriteFile(file, line, static_cast<DWORD>(lstrlenA(line)), &written, nullptr);
   CloseHandle(file);
}

static void crash_hex(const char *tag, unsigned long long value)
{
   char line[96]{};
   unsigned used = 0;
   for (const char *p = tag; *p && used + 20 < sizeof(line); ++p) line[used++] = *p;
   line[used++] = '=';
   line[used++] = '0';
   line[used++] = 'x';
   static const char hex[] = "0123456789abcdef";
   bool started = false;
   for (int shift = 60; shift >= 0; shift -= 4) {
      const unsigned digit = static_cast<unsigned>((value >> shift) & 0xF);
      if (!started && digit == 0 && shift != 0) continue;
      started = true;
      line[used++] = hex[digit];
   }
   line[used++] = '\n';
   crash_write(line);
}

static void crash_module(const char *tag, unsigned long long address)
{
   HMODULE owner = nullptr;
   if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS
      | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
      reinterpret_cast<LPCWSTR>(static_cast<ULONG_PTR>(address)), &owner)) return;
   wchar_t path[MAX_PATH]{};
   if (!GetModuleFileNameW(owner, path, MAX_PATH)) return;
   const wchar_t *file = path;
   for (const wchar_t *p = path; *p; ++p) if (*p == L'\\') file = p + 1;
   char line[MAX_PATH + 32]{};
   unsigned used = 0;
   for (const char *p = tag; *p && used < sizeof(line) - 1; ++p) line[used++] = *p;
   line[used++] = '=';
   for (const wchar_t *p = file; *p && used < sizeof(line) - 2; ++p)
      line[used++] = (*p < 128) ? static_cast<char>(*p) : '?';
   line[used++] = '\n';
   crash_write(line);
}

static LONG WINAPI capture_crash(EXCEPTION_POINTERS *info)
{
   if (info == nullptr || info->ExceptionRecord == nullptr) return EXCEPTION_CONTINUE_SEARCH;
   const auto *record = info->ExceptionRecord;
   crash_module("crash-module", reinterpret_cast<unsigned long long>(record->ExceptionAddress));
   crash_hex("crash-code", static_cast<unsigned long long>(record->ExceptionCode));
   crash_hex("crash-address", reinterpret_cast<unsigned long long>(record->ExceptionAddress));
   if (record->NumberParameters >= 2) {
      crash_hex("crash-info0", static_cast<unsigned long long>(record->ExceptionInformation[0]));
      crash_hex("crash-info1", static_cast<unsigned long long>(record->ExceptionInformation[1]));
   }
   if (info->ContextRecord != nullptr) {
      crash_hex("crash-rip", static_cast<unsigned long long>(info->ContextRecord->Rip));
      crash_hex("crash-rsp", static_cast<unsigned long long>(info->ContextRecord->Rsp));
      crash_hex("crash-rcx", static_cast<unsigned long long>(info->ContextRecord->Rcx));
   }
   return EXCEPTION_CONTINUE_SEARCH;
}

static LONG CALLBACK capture_crash_vector(EXCEPTION_POINTERS *info)
{
   capture_crash(info);
   return EXCEPTION_CONTINUE_SEARCH;
}

static void install_capture_crash_report()
{
   static volatile LONG installed = 0;
   if (InterlockedExchange(&installed, 1) != 0) return;
   AddVectoredExceptionHandler(1, capture_crash_vector);
}

static Present originalPresent = nullptr;
using Present1 = HRESULT (STDMETHODCALLTYPE *)(IDXGISwapChain *, UINT, UINT,
   const DXGI_PRESENT_PARAMETERS *);
static Present1 originalPresent1 = nullptr;
static volatile LONG present1Calls = 0;
static HRESULT forward_present(IDXGISwapChain *swap, UINT interval, UINT flags);

// MinHook self-check: prove create, enable and an indirect call through the
// trampoline all work in this process before a jump is written into a graphics
// module.  A local target removes the graphics module from the experiment.
static int(__cdecl *probeOriginal)(int) = nullptr;
static volatile int probeSink = 0;
__declspec(noinline) static int __cdecl probe_target(int value) { return value + 1; }
__declspec(noinline) static int __cdecl probe_detour(int value)
{
   probeSink = 1;
   return probeOriginal ? probeOriginal(value) + 100 : -1;
}
static Draw originalDraw = nullptr;
static DrawIndexed originalIndexed = nullptr;
static DrawInstanced originalInstanced = nullptr;
static DrawIndexedInstanced originalIndexedInstanced = nullptr;
static std::atomic<bool> enabled{false};
// Teardown gate.  Present runs on the target's render threads while capture
// is torn down from another thread; a detour still executing when its
// trampoline disappears jumps into freed code.  Every entry is counted,
// stop() drains the count, and entries after the flag go straight through.
static std::atomic<long> inFlight{0};
static std::atomic<bool> stopping{false};
struct InFlightGuard
{
   InFlightGuard() { inFlight.fetch_add(1, std::memory_order_acq_rel); }
   ~InFlightGuard() { inFlight.fetch_sub(1, std::memory_order_acq_rel); }
   InFlightGuard(const InFlightGuard &) = delete;
   InFlightGuard &operator=(const InFlightGuard &) = delete;
};
static std::atomic<bool> collecting{true};
static prismshade::windows::SrwMutex lifecycle;
static prismshade::windows::SrwMutex observations;
static bool installed = false;
static bool running = false;
static std::array<void *, 5> hookTargets{};
static std::array<void *, 5> injectedTargets{};
static std::atomic<bool> targetsInjected{false};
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

// MinHook writes a jump over a function's first bytes. A thread already inside
// those bytes when the jump lands there executes a half-built instruction and
// faults somewhere unrelated (seen as an AV in d3d11 at the Draw hook site,
// not on the entry). The target renders on its own threads, so every hook apply
// and removal runs with the rest of the process suspended.
class ThreadFreezer {
public:
   ThreadFreezer()
   {
      const DWORD self = GetCurrentThreadId();
      const DWORD pid = GetCurrentProcessId();
      Handle snapshot(CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0));
      if (!snapshot) return;
      THREADENTRY32 entry{};
      entry.dwSize = sizeof(entry);
      if (!Thread32First(snapshot.get(), &entry)) return;
      do {
         if (entry.th32OwnerProcessID != pid || entry.th32ThreadID == self) continue;
         if (frozen_.size() >= kMaxFrozenThreads) break;
         Handle thread(OpenThread(THREAD_SUSPEND_RESUME, FALSE, entry.th32ThreadID));
         if (!thread) continue;
         if (SuspendThread(thread.get()) == static_cast<DWORD>(-1)) continue;
         frozen_.push_back(std::move(thread));
      } while (Thread32Next(snapshot.get(), &entry));
      // SuspendThread can return before the thread has actually stopped.
      if (!frozen_.empty()) Sleep(1);
   }
   ~ThreadFreezer()
   {
      for (auto &thread : frozen_) ResumeThread(thread.get());
   }
   ThreadFreezer(const ThreadFreezer &) = delete;
   ThreadFreezer &operator=(const ThreadFreezer &) = delete;

private:
   static constexpr std::size_t kMaxFrozenThreads = 256;
   std::vector<Handle> frozen_;
};

// The sampler without the lock, so Present can call it while it already holds
// `observations`.  Everything else goes through observe() below.
static void sample_depth(ID3D11DeviceContext *context, std::uint64_t vertices)
{
   if (context == nullptr) return;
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

static void observe(ID3D11DeviceContext *context, std::uint64_t vertices)
{
   if (!enabled || !collecting.load(std::memory_order_relaxed) || context->GetType() != D3D11_DEVICE_CONTEXT_IMMEDIATE) return;
   std::unique_lock<prismshade::windows::SrwMutex> guard(observations, std::try_to_lock);
   if (!guard) return;
   sample_depth(context, vertices);
}

// Hook-count override delivered by the injector, so one build can be bisected
// across runs without a rebuild.
static volatile LONG hookLimitOverride = 5;
static volatile LONG stopStageOverride = 0;
static volatile LONG bodyStageOverride = 4;

void capture_set_body_stage(int stage)
{
   if (stage >= 1 && stage <= 4) bodyStageOverride = stage;
}

void capture_set_stop_stage(int stage)
{
   if (stage >= 0 && stage <= 7) stopStageOverride = stage;
}

void capture_set_hook_limit(int limit)
{
   if (limit >= 0 && limit <= 5) hookLimitOverride = limit;
}

static void observe_safely(ID3D11DeviceContext *context, std::uint64_t vertices) noexcept
{
   capture_progress_stage(4131);
   observe(context, vertices);
   capture_progress_stage(4132);
}

static void STDMETHODCALLTYPE draw(ID3D11DeviceContext *context, UINT count, UINT start)
{
   if (!originalDraw) return;
   capture_progress_stage(4111);
   observe_safely(context, count);
   capture_progress_stage(4112);
   originalDraw(context, count, start);
}
static void STDMETHODCALLTYPE indexed(ID3D11DeviceContext *context, UINT count, UINT start, INT base)
{
   if (!originalIndexed) return;
   capture_progress_stage(4121);
   observe_safely(context, count);
   capture_progress_stage(4122);
   originalIndexed(context, count, start, base);
}
static void STDMETHODCALLTYPE instanced(ID3D11DeviceContext *context, UINT vertices, UINT instances, UINT start, UINT first)
{
   if (!originalInstanced) return;
   capture_progress_stage(4123);
   observe_safely(context, static_cast<std::uint64_t>(vertices) * instances);
   capture_progress_stage(4124);
   originalInstanced(context, vertices, instances, start, first);
}
static void STDMETHODCALLTYPE indexed_instanced(ID3D11DeviceContext *context, UINT vertices, UINT instances, UINT start, INT base, UINT first)
{
   if (!originalIndexedInstanced) return;
   capture_progress_stage(4125);
   observe_safely(context, static_cast<std::uint64_t>(vertices) * instances);
   capture_progress_stage(4126);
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

// Live bring-up flag, read by the detour and by capture_start().  Publishers
// and the capture body stay off until injected threads are proven survivable.
static volatile LONG bringUpPublishersOff = 0;

// Defined below the detour; the table repair needs them at detour entry.
static volatile unsigned long long trampolinePage;
static volatile unsigned long long swappedObject;
// How Present was installed.  The vtable and atomic routes leave nothing for
// MinHook to re-enable, so a restart must redo the install itself.
static bool presentExternallyHooked = false;
static bool presentVtableHooked = false;

// Self-heal for a table that moved under us: the client recreates or re-points
// its swapchain table on resize and device changes, and the moment that happens
// every frame stops reaching the detour.  Re-pointing is one atomic store into
// memory the client already writes, so it is safe to do from the detour itself.
static volatile LONG tableRepairs = 0;

static void ensure_object_table()
{
   if (swappedObject == 0 || trampolinePage == 0) return;
   auto **slot = reinterpret_cast<void **>(static_cast<std::uintptr_t>(swappedObject));
   void *expected = reinterpret_cast<void *>(
      static_cast<std::uintptr_t>(trampolinePage) + 0x800);
   if (*slot == expected) return;
   InterlockedExchange64(reinterpret_cast<volatile LONG64 *>(slot),
      static_cast<LONG64>(reinterpret_cast<std::uintptr_t>(expected)));
   InterlockedIncrement(&tableRepairs);
   diag_value("recover-table", static_cast<unsigned long long>(tableRepairs));
}

static HRESULT STDMETHODCALLTYPE present(IDXGISwapChain *swap, UINT interval, UINT flags)
{
   // A detour must never run before its trampoline exists; if the Present hook
   // failed, the original call would jump to zero.
   if (!originalPresent) return DXGI_ERROR_INVALID_CALL;
   const InFlightGuard inFlightGuard;
   if (stopping.load(std::memory_order_acquire)) return forward_present(swap, interval, flags);
   // The repair re-points the client's swapchain table, so it belongs behind the
   // stopping check and inside the in-flight count: a call that entered before
   // the restore but repaired after it would re-install a table that stop has
   // already handed back.
   ensure_object_table();
   publisher_mark_detour();
   capture_progress_stage(4100);
   if (bodyStageOverride == 1) {
      capture_progress_stage(4110);
      const HRESULT minimal = forward_present(swap, interval, flags);
      capture_progress_stage(4111);
      return minimal;
   }
   // The body runs in bridge bring-up too: publishers are what killed the
   // client, not the sampling, and publish_depth now stores into the injector's
   // page instead of waking a worker thread.
   // No try/catch in this detour.  A C++ handler needs a registered SEH entry
   // for the manual-mapped image on the thread that faults, and the detour runs
   // on the client's render threads: every guarded version died before its
   // first statement was reached, while the hand-written thunk at the same hook
   // point survived.
   if (enabled && (flags & DXGI_PRESENT_TEST) == 0) {
      std::unique_lock<prismshade::windows::SrwMutex> guard(observations, std::try_to_lock);
      if (guard) {
         ComPtr<ID3D11Device> device;
         ComPtr<ID3D11DeviceContext> context;
         ComPtr<ID3D11Texture2D> color;
         const bool candidatesCollected = collecting.exchange(false);
         capture_progress_stage(4101);
         const HRESULT gotDevice = swap->GetDevice(__uuidof(ID3D11Device),
            reinterpret_cast<void **>(device.GetAddressOf()));
         capture_progress_stage(4102);
         const HRESULT gotBuffer = SUCCEEDED(gotDevice)
            ? swap->GetBuffer(0, __uuidof(ID3D11Texture2D), reinterpret_cast<void **>(color.GetAddressOf()))
            : gotDevice;
         capture_progress_stage(gotDevice == S_OK && gotBuffer == S_OK ? 1903 : 1913);
         if (SUCCEEDED(gotDevice) && SUCCEEDED(gotBuffer)) {
            device->GetImmediateContext(context.GetAddressOf());
            capture_progress_stage(4104);
            // Depth is read from the render targets bound at Present time, so
            // the scene pass is sampled without a single Draw hook.  The Draw
            // slots cannot be resolved from this process: PrismShade's dxgi is
            // loaded here, so every context vtable entry belongs to PrismShade and
            // MinHook refuses those addresses as not executable.
            sample_depth(context.Get(), 8);
            if (bodyStageOverride == 2) {
               capture_progress_stage(4110);
               const HRESULT comOnly = forward_present(swap, interval, flags);
               capture_progress_stage(4111);
               return comOnly;
            }
            drain_readbacks(context.Get());
            capture_progress_stage(4105);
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
            capture_progress_stage(4106);
            if (logFile && now - lastColorLog >= 2000) {
               lastColorLog = now;
               std::fprintf(logFile, "COLOR source=%ux%u format=%u samples=%u frame=%llu\n",
                  colorDesc.Width, colorDesc.Height, static_cast<unsigned int>(colorDesc.Format),
                  colorDesc.SampleDesc.Count, static_cast<unsigned long long>(presentIndex));
               std::fflush(logFile);
            }
            capture_progress_stage(4107);
            if (candidatesCollected && now - lastCopy >= 100) {
               lastCopy = now;
               DepthHeader header{};
               header.process = GetCurrentProcessId();
               header.frame = presentIndex;
               header.capturedMilliseconds = now;
               if (best) {
                  // Real depth leaves the process here: one shared GPU copy per
                  // frame instead of a readback, so the overlay samples the
                  // client's own depth instead of a reconstruction.
                  if (shared_depth_publish(device.Get(), context.Get(), best->depth.Get(), presentIndex))
                     capture_progress_stage(4107 + 0);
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
            capture_progress_stage(4108);
            collecting = now - lastCopy >= 80;
         } else {
            collecting = true;
         }
         capture_progress_stage(4109);
         candidates = {};
      }
   }
   capture_progress_stage(4110);
   const HRESULT presented = forward_present(swap, interval, flags);
   capture_progress_stage(4111);
   return presented;
   // replaced by the sequenced call above
}

static MH_STATUS lastHookStatus = MH_OK;
template<class Function>
static bool hook(const char *name, void *target, Function replacement, Function &original)
{
   (void)name;
   void *trampoline = nullptr;
   void *detour = nullptr;
   static_assert(sizeof(detour) == sizeof(replacement));
   std::memcpy(&detour, &replacement, sizeof(detour));
   diag_value("hook-entry", reinterpret_cast<unsigned long long>(target));
   diag_bytes(name, target, 24);
   diag_value("hook-begin", reinterpret_cast<unsigned long long>(target));
   static unsigned long hookProbe = 0;
   const unsigned long probe = hookProbe++;
   capture_progress_stage(500 + probe * 2);
   const MH_STATUS status = MH_CreateHook(target, detour, &trampoline);
   capture_progress_stage(501 + probe * 2);
   diag_value("hook-status", static_cast<unsigned long long>(status));
   if (status != MH_OK) {
      lastHookStatus = status;
      diag_value(name, static_cast<unsigned long long>(status));
      diag_value("hook-target", reinterpret_cast<unsigned long long>(target));
      return false;
   }
   diag_value("hook-target", reinterpret_cast<unsigned long long>(target));
   diag_value("hook-trampoline", reinterpret_cast<unsigned long long>(trampoline));
   diag_bytes("tramp", trampoline, 32);
   std::memcpy(&original, &trampoline, sizeof(original));
   return true;
}

// Race-free patch for the live render path.  MinHook writes its jump over a
// function's first bytes while the client keeps rendering, so a thread can
// fetch a half-written instruction; on this target that window cost the process
// within seconds of enabling a hook, while a hand-written thunk at the same
// address survived.  Present's prologue here is a single 5-byte store
// (48 89 5c 24 10), so an aligned 8-byte exchange publishes the jump
// atomically: a thread observes either the original bytes or the whole jump.
// The replaced instruction goes to a nearby trampoline that jumps back.
// A page within reach of a rel32 jump.  Handing the target address itself to
// the allocator can never work: that page is committed, so the call fails with
// a conflicting-address status.  Walk outward from the target and take the
// first free page the allocator accepts.
static unsigned char *alloc_near(void *target)
{
   const auto base = reinterpret_cast<std::uintptr_t>(target);
   // Allocation bases are 64 KB aligned; walking from the raw target address
   // asks for misaligned pages, which the allocator refuses outright.
   const std::uintptr_t anchor = base & ~static_cast<std::uintptr_t>(0xFFFF);
   for (std::uintptr_t delta = 0x10000; delta < 0x40000000ULL; delta += 0x10000) {
      for (int direction = 0; direction < 2; ++direction) {
         const std::uintptr_t candidate = direction == 0 ? anchor + delta : anchor - delta;
         MEMORY_BASIC_INFORMATION info{};
         if (PsQuery(reinterpret_cast<void *>(candidate), &info, sizeof(info)) != 0) continue;
         if (info.State != MEM_FREE) continue;
         void *page = PsAlloc(reinterpret_cast<void *>(candidate), 0x1000, PAGE_EXECUTE_READWRITE);
         if (page == nullptr) continue;
         const auto placed = reinterpret_cast<std::uintptr_t>(page);
         const std::uintptr_t distance = placed > base ? placed - base : base - placed;
         if (distance >= 0x40000000ULL) {
            PsFree(page);
            continue;
         }
         return static_cast<unsigned char *>(page);
      }
   }
   return nullptr;
}

static volatile LONG atomicHookFail = 0;
// The page is carved as 0x800 + slot * 0x200: eight swapchain tables and four
// factory tables (slots 6..9), each 64 pointers at most, plus the atomic-patch
// trampoline at offset 0.  Anything smaller is refused rather than written past.
constexpr unsigned long long kTrampolinePageBytes = 0x800 + 10 * 0x200;
static volatile unsigned long long trampolinePageSize = 0;

static volatile unsigned long long swapchainObject = 0;
static volatile unsigned long long swappedOriginalTable = 0;

void capture_provide_trampoline(unsigned long long base, unsigned long long size)
{
   const bool usable = base != 0 && size >= kTrampolinePageBytes;
   trampolinePage = usable ? base : 0;
   trampolinePageSize = usable ? size : 0;
}

void capture_provide_swapchain(unsigned long long object)
{
   swapchainObject = object;
}

// Every object whose first qword is dxgi's swapchain table.  A client can hold
// more than one: an offscreen one from bring-up and the real window one created
// at join.  Each gets its own table copy so whichever presents is covered.
static unsigned long long adoptObjects[8] = {};
static unsigned adoptCount = 0;

void capture_provide_swapchains(const unsigned long long *objects, unsigned count)
{
   adoptCount = 0;
   if (objects == nullptr) return;
   for (unsigned i = 0; i < count && i < 8; ++i)
      adoptObjects[adoptCount++] = objects[i];
   if (swapchainObject == 0 && adoptCount != 0) swapchainObject = adoptObjects[0];
}

static unsigned long long factoryObjects[4] = {};
static unsigned factoryCount = 0;
static volatile LONG factoryAdopted = 0;
static volatile LONG factoryHooked = 0;
static volatile LONG factoryChains = 0;

void capture_provide_factories(const unsigned long long *objects, unsigned count)
{
   factoryCount = 0;
   if (objects != nullptr) {
      for (unsigned i = 0; i < count && i < 4; ++i)
         if (objects[i] != 0) factoryObjects[factoryCount++] = objects[i];
   }
   // Published at delivery, before any hook attempt: tables=0 means the list
   // never arrived, tables>0 with hooked=0 means factory_hook refused.
   publisher_diag_value(0, static_cast<unsigned long long>(factoryCount));
   publisher_diag_value(1, static_cast<unsigned long long>(factoryHooked));
   publisher_diag_value(2, static_cast<unsigned long long>(factoryAdopted));
   publisher_diag_value(3, 0);
}

// Present1 is a distinct slot (22) on the same object.  A flip-model client
// can spend its whole life there, which leaves a slot-8-only hook silent with
// every counter at zero.  Both slots are patched; whichever the client calls
// forwards to the real entry and runs the same sampling body.
static thread_local bool forwardingPresent1 = false;
static thread_local const DXGI_PRESENT_PARAMETERS *forwardPresent1Params = nullptr;

static HRESULT forward_present(IDXGISwapChain *swap, UINT interval, UINT flags)
{
   if (forwardingPresent1 && originalPresent1 != nullptr)
      return originalPresent1(swap, interval, flags, forwardPresent1Params);
   return originalPresent(swap, interval, flags);
}

static HRESULT STDMETHODCALLTYPE present1(IDXGISwapChain *swap, UINT interval,
   UINT flags, const DXGI_PRESENT_PARAMETERS *params)
{
   if (!originalPresent1) return DXGI_ERROR_INVALID_CALL;
   const bool outer = !forwardingPresent1;
   if (outer) {
      InterlockedIncrement(&present1Calls);
      diag_value("present1-calls", static_cast<unsigned long long>(present1Calls));
      forwardingPresent1 = true;
      forwardPresent1Params = params;
   }
   const HRESULT hr = present(swap, interval, flags);
   if (outer) {
      forwardingPresent1 = false;
      forwardPresent1Params = nullptr;
   }
   return hr;
}

// The external route.  The client's swapchain object keeps its method table in
// a page we own, so the only value this changes is the object's vtable pointer,
// inside memory the client already writes.  No graphics code page is touched,
// and no render thread can fetch a half-written instruction.
static bool vtable_hook(void *object, void *detour, void **original, unsigned slotIndex = 0)
{
   if (object == nullptr || trampolinePage == 0 || original == nullptr) return false;
   auto **objectTable = static_cast<void **>(object);
   void *originalTable = nullptr;
   std::memcpy(&originalTable, objectTable, sizeof(originalTable));
   if (originalTable == nullptr) return false;
   auto *copy = reinterpret_cast<void **>(
      static_cast<std::uintptr_t>(trampolinePage) + 0x800 + slotIndex * 0x200);
   // Already hooked: the object's table is our copy.  Treating it as the
   // original would save the detour as originalPresent and recurse on the first
   // Present.
   if (originalTable == copy) return false;
   auto **source = static_cast<void **>(originalTable);
   // Copy past the interface the probe knows about: a call to a slot left
   // outside the copy would jump into whatever follows the page.
   for (std::size_t slot = 0; slot < 64; ++slot) copy[slot] = source[slot];
   void *savedPresent = copy[8];
   if (savedPresent == nullptr) return false;
   copy[8] = detour;
   std::memcpy(original, &savedPresent, sizeof(savedPresent));
   // Slot 22 belongs to IDXGISwapChain1::Present1.  Patch it in the same copy
   // only when it is a real, different entry; a null slot would jump into the
   // page after the copy.
   void *savedPresent1 = copy[22];
   if (savedPresent1 != nullptr && savedPresent1 != savedPresent) {
      copy[22] = reinterpret_cast<void *>(&present1);
      std::memcpy(&originalPresent1, &savedPresent1, sizeof(savedPresent1));
      diag_value("vtable-slot22", 1);
   } else {
      diag_value("vtable-slot22", 0);
   }
   diag_value("vtable-slot8",
      static_cast<unsigned long long>(reinterpret_cast<std::uintptr_t>(savedPresent)));
   InterlockedExchange64(reinterpret_cast<volatile LONG64 *>(objectTable),
      static_cast<LONG64>(reinterpret_cast<std::uintptr_t>(copy)));
   // Only the primary table is tracked for restore: the extra adopted chains
   // keep their copy, which stays valid for the process, but must not overwrite
   // the one swap stop has to undo.
   if (slotIndex == 0) {
      swappedObject = reinterpret_cast<unsigned long long>(objectTable);
      swappedOriginalTable = reinterpret_cast<unsigned long long>(originalTable);
   }
   return true;
}

// Undo the swap vtable_hook made.  Every failure path after it, and stop, must
// call this: the client's swapchain must never be left pointing at a copy in a
// page the runtime may tear down.
static void restore_object_table()
{
   if (swappedObject == 0 || swappedOriginalTable == 0) return;
   InterlockedExchange64(reinterpret_cast<volatile LONG64 *>(
      static_cast<std::uintptr_t>(swappedObject)),
      static_cast<LONG64>(swappedOriginalTable));
   swappedObject = 0;
   swappedOriginalTable = 0;
}

// CreateSwapChain lands before the first Present on a chain that may not exist
// when the sweep runs.  The factory's own table is copied and slots 9/10 are
// pointed at these detours; every returned chain is adopted right there.
static unsigned factorySlotCursor = 1;

static void adopt_created_chain(IDXGISwapChain *chain)
{
   if (chain == nullptr || trampolinePage == 0) return;
   unsigned slot = factorySlotCursor;
   if (slot >= 7) return;
   factorySlotCursor = slot + 1;
   void *original = nullptr;
   if (vtable_hook(reinterpret_cast<void *>(chain), reinterpret_cast<void *>(&present),
         &original, slot)) {
      InterlockedIncrement(&factoryAdopted);
      publisher_diag_value(0, static_cast<unsigned long long>(adoptCount));
      publisher_diag_value(1, static_cast<unsigned long long>(factoryHooked));
      publisher_diag_value(2, static_cast<unsigned long long>(factoryAdopted));
      publisher_diag_value(3, static_cast<unsigned long long>(factoryChains));
      diag_value("factory-adopted", static_cast<unsigned long long>(factoryAdopted));
      diag_value("factory-chain", reinterpret_cast<unsigned long long>(chain));
   }
}

using CreateSwapChainFn = HRESULT (STDMETHODCALLTYPE *)(void *, IUnknown *,
   DXGI_SWAP_CHAIN_DESC *, IDXGISwapChain **);
using CreateSwapChainHwndFn = HRESULT (STDMETHODCALLTYPE *)(void *, IUnknown *, HWND,
   const DXGI_SWAP_CHAIN_DESC1 *, const DXGI_SWAP_CHAIN_FULLSCREEN_DESC *,
   IDXGIOutput *, IDXGISwapChain1 **);
static CreateSwapChainFn originalCreateSwapChain = nullptr;
static CreateSwapChainHwndFn originalCreateSwapChainForHwnd = nullptr;

static HRESULT STDMETHODCALLTYPE create_swapchain_detour(void *self, IUnknown *device,
   DXGI_SWAP_CHAIN_DESC *desc, IDXGISwapChain **chain)
{
   if (originalCreateSwapChain == nullptr) return E_FAIL;
   const HRESULT hr = originalCreateSwapChain(self, device, desc, chain);
   if (SUCCEEDED(hr) && chain != nullptr) adopt_created_chain(*chain);
   return hr;
}

static HRESULT STDMETHODCALLTYPE create_swapchain_hwnd_detour(void *self, IUnknown *device,
   HWND window, const DXGI_SWAP_CHAIN_DESC1 *desc, const DXGI_SWAP_CHAIN_FULLSCREEN_DESC *full,
   IDXGIOutput *restrict, IDXGISwapChain1 **chain)
{
   if (originalCreateSwapChainForHwnd == nullptr) return E_FAIL;
   const HRESULT hr = originalCreateSwapChainForHwnd(self, device, window, desc, full,
      restrict, chain);
   if (SUCCEEDED(hr) && chain != nullptr)
      adopt_created_chain(reinterpret_cast<IDXGISwapChain *>(*chain));
   return hr;
}

static bool factory_hook(void *factory, unsigned tableIndex)
{
   if (factory == nullptr || trampolinePage == 0) return false;
   auto **objectTable = static_cast<void **>(factory);
   void *originalTable = nullptr;
   std::memcpy(&originalTable, objectTable, sizeof(originalTable));
   if (originalTable == nullptr) return false;
   auto **copy = reinterpret_cast<void **>(
      static_cast<std::uintptr_t>(trampolinePage) + 0x800 + (6 + tableIndex) * 0x200);
   auto **source = static_cast<void **>(originalTable);
   for (std::size_t slot = 0; slot < 32; ++slot) copy[slot] = source[slot];
   copy[9] = reinterpret_cast<void *>(&create_swapchain_detour);
   copy[10] = reinterpret_cast<void *>(&create_swapchain_hwnd_detour);
   std::memcpy(&originalCreateSwapChain, &source[9], sizeof(originalCreateSwapChain));
   std::memcpy(&originalCreateSwapChainForHwnd, &source[10],
      sizeof(originalCreateSwapChainForHwnd));
   InterlockedExchange64(reinterpret_cast<volatile LONG64 *>(objectTable),
      static_cast<LONG64>(reinterpret_cast<std::uintptr_t>(copy)));
   InterlockedIncrement(&factoryHooked);
   InterlockedIncrement(&factoryChains);
   publisher_diag_value(0, static_cast<unsigned long long>(adoptCount));
   publisher_diag_value(1, static_cast<unsigned long long>(factoryHooked));
   publisher_diag_value(2, static_cast<unsigned long long>(factoryAdopted));
   publisher_diag_value(3, static_cast<unsigned long long>(factoryChains));
   diag_value("factory-hooked", static_cast<unsigned long long>(factoryHooked));
   return true;
}


static bool atomic_hook(void *target, void *detour, void **original)
{
   auto *bytes = static_cast<unsigned char *>(target);
   if (bytes[0] != 0x48 || bytes[1] != 0x89 || bytes[2] != 0x5C || bytes[3] != 0x24) {
      atomicHookFail = 1;
      return false;
   }
   // Prefer the page the injector committed next to dxgi: an allocation made
   // from inside the target is not guaranteed to land within rel32 range.
   unsigned char *trampoline = nullptr;
   if (trampolinePage != 0) {
      const auto placed = static_cast<std::uintptr_t>(trampolinePage);
      const auto distance = placed > reinterpret_cast<std::uintptr_t>(bytes)
         ? placed - reinterpret_cast<std::uintptr_t>(bytes)
         : reinterpret_cast<std::uintptr_t>(bytes) - placed;
      if (distance < 0x40000000ULL) trampoline = reinterpret_cast<unsigned char *>(placed);
   }
   if (trampoline == nullptr) trampoline = alloc_near(bytes);
   if (trampoline == nullptr) {
      atomicHookFail = 2;
      return false;
   }
   std::memcpy(trampoline, bytes, 5);
   trampoline[5] = 0xE9;
   const auto back = static_cast<std::int32_t>(reinterpret_cast<std::intptr_t>(bytes + 5)
      - (reinterpret_cast<std::intptr_t>(trampoline) + 10));
   std::memcpy(trampoline + 6, &back, sizeof(back));
   alignas(8) unsigned char patch[8]{};
   patch[0] = 0xE9;
   const auto forward = static_cast<std::int32_t>(reinterpret_cast<std::intptr_t>(detour)
      - (reinterpret_cast<std::intptr_t>(bytes) + 5));
   std::memcpy(patch + 1, &forward, sizeof(forward));
   std::memcpy(patch + 5, bytes + 5, 3);
   std::uint64_t value = 0;
   std::memcpy(&value, patch, sizeof(value));
   InterlockedExchange64(reinterpret_cast<volatile LONG64 *>(bytes), static_cast<LONG64>(value));
   std::memcpy(original, &trampoline, sizeof(trampoline));
   return true;
}

void capture_provide_hook_targets(const unsigned long long *targets)
{
   if (!targets) return;
   std::array<void *, 5> resolved{};
   for (std::size_t i = 0; i < resolved.size(); ++i) {
      if (targets[i] == 0) return;
      resolved[i] = reinterpret_cast<void *>(static_cast<ULONG_PTR>(targets[i]));
   }
   injectedTargets = resolved;
   targetsInjected.store(true, std::memory_order_release);
}

// dxgi!CreateDXGIFactory1 as resolved from the target's own export table.  The
// client maps its own dxgi build, so a translated RVA from this process is not
// valid; this address is.  Providing it also marks targets as delivered, which
// keeps capture_start from building a probe device inside the host.
static unsigned long long factoryHookTarget = 0;

void capture_provide_factory_target(unsigned long long address)
{
   factoryHookTarget = address;
   if (address != 0) targetsInjected.store(true, std::memory_order_release);
}

// Set once the manual mapper has entered.  The probe path below creates a
// window and a D3D11 device, and doing that on the mapper's synthetic stack
// faults inside d3d11.dll (observed at step=cs-d3d11-create, then the target
// dies with 0xc0000005).  When the injector has not delivered hook targets we
// decline instead of crashing the host process.
static std::atomic<bool> injectedEntry{false};

void capture_mark_injected_entry()
{
   injectedEntry.store(true, std::memory_order_release);
}

// Progress word owned by the injector.  Every stamp is a plain store, so it is
// safe on a borrowed thread with no CRT per-thread state of its own.
static volatile unsigned long *progressWord = nullptr;

// Defined by MinHook's hook.c (C linkage) so creation steps can stamp the word.
extern "C" void (*g_psHookTrace)(unsigned long);
// Defined by MinHook's buffer.c: installs the direct-syscall memory primitives.
extern "C" void PsInstallMemoryShim(void **stubs);

static unsigned long long ntQueryStub = 0;

void capture_set_progress(volatile unsigned long *word)
{
   progressWord = word;
   g_psHookTrace = word ? capture_progress_stage : nullptr;
}

void capture_set_nt_stub(unsigned long long address)
{
   ntQueryStub = address;
}

// Bring-up switch for the live depth path: publisher threads are created from
// injected code, which reaches ntdll and takes the client down, so that path
// starts with publishers off until an owned thread path exists.
void capture_set_bringup(bool bringUp)
{
   bringUpPublishersOff = bringUp ? 1 : 0;
}

void capture_progress_stage(unsigned long step)
{
   volatile unsigned long *w = progressWord;
   if (w) *w = step;
}

// Capture stages are reported above 1000 so they can never be confused with the
// runtime's own 1..11 entry stages when the peak is read after a fault.
#define PS_CAPTURE_STAGE(n) do { volatile unsigned long *w = progressWord; if (w) *w = 1000 + (n); } while (false)

// Present thunk for bring-up bisection.  It stamps the stage word and jumps
// through the trampoline with no prologue, no SEH and no COM call: if the
// client dies with this installed, the patch or the relay is at fault, never
// the detour body.  The trailing qword is the trampoline, filled in once
// MH_CreateHook has produced it.
static void *build_stamp_thunk(std::uint32_t stamp, std::size_t *sizeOut)
{
   unsigned char code[64]{};
   std::size_t n = 0;
   const std::uint64_t wordSlot = reinterpret_cast<std::uint64_t>(&progressWord);
   code[n++] = 0x48; code[n++] = 0xB8;                     // mov rax, imm64
   std::memcpy(code + n, &wordSlot, 8); n += 8;
   code[n++] = 0x48; code[n++] = 0x8B; code[n++] = 0x00;   // mov rax, [rax]
   code[n++] = 0x48; code[n++] = 0x85; code[n++] = 0xC0;   // test rax, rax
   code[n++] = 0x74; code[n++] = 0x06;                     // jz +6 (skip the store)
   code[n++] = 0xC7; code[n++] = 0x00;                     // mov dword [rax], imm32
   std::memcpy(code + n, &stamp, 4); n += 4;
   code[n++] = 0xFF; code[n++] = 0x25;                     // jmp [rip+0]
   code[n++] = 0; code[n++] = 0; code[n++] = 0; code[n++] = 0;
   const std::size_t targetOffset = n;
   n += 8;
   void *page = PsAlloc(nullptr, 0x1000, PAGE_EXECUTE_READWRITE);
   if (!page) return nullptr;
   std::memcpy(page, code, n);
   if (sizeOut) *sizeOut = targetOffset + 8;
   return page;
}



// Sites actually created as hooks.  MH_ApplyQueued fails with NOT_CREATED if a
// queued target was never created, so creation, enable and disable all read
// this one count.  The live bring-up keeps Present only: the Draw-family
// slots are still unconfirmed and fault inside d3d11 on a real client.
static std::size_t active_hook_sites(std::size_t available)
{
   // All five sites are wanted in every mode.  Publishers were the reason this
   // dropped to one, and the bridge replaced them: publishing is now a store
   // into the injector's page instead of a thread.
   const std::size_t wanted = static_cast<std::size_t>(hookLimitOverride);
   return available < wanted ? available : wanted;
}

DWORD capture_start()
{
   PS_CAPTURE_STAGE(2000);
   if (!injectedEntry.load(std::memory_order_acquire)) install_capture_crash_report();
   // Temporary bring-up switch: with graphics hooks still killing the target,
   // capture reports "unsupported" and the host process keeps running.
   static volatile LONG kSkipCaptureHooks = 0;
   if (kSkipCaptureHooks) return ERROR_NOT_SUPPORTED;
   PS_CAPTURE_STAGE(20);
   diag_step("step=cs-enter\n");
   std::lock_guard<prismshade::windows::SrwMutex> guard(lifecycle);
   PS_CAPTURE_STAGE(21);
   diag_step("step=cs-locked\n");
   if (enabled) return ERROR_SUCCESS;
   if (running) return ERROR_INVALID_STATE;
   // Bring-up stop point: prove the loader, entry and returning stub are
   // survivable on a live target before any MinHook work runs.
   static volatile LONG kStopAfterLock = 0;
   if (kStopAfterLock) { PS_CAPTURE_STAGE(7001); return ERROR_SUCCESS; }
   diag_step("step=cs-make-log\n");
   // Skip ProcessLog: std::filesystem::create_directories requires full CRT init
   // which is absent under manual-map.  diag_step() raw Win32 log is sufficient.
   logFile = nullptr;
   diag_step("step=cs-log-ready\n");
   if (logFile) std::fprintf(logFile, "STAGE start-entry pid=%lu installed=%u backend=d3d11 diagnostic=raw-depth\n",
      GetCurrentProcessId(), installed ? 1U : 0U);
   diag_step("step=cs-native-machine\n");
   PS_CAPTURE_STAGE(211);
   // The injector resolved the hook targets in a process already known to be
   // AMD64, so the query is only needed when this process builds its own probe
   // device.  Skipping it also keeps GetModuleHandleW off a borrowed thread.
   const bool deliveredTargets = targetsInjected.load(std::memory_order_acquire);
   if (!deliveredTargets) {
      PS_CAPTURE_STAGE(212);
      USHORT nativeMachine = 0;
      const bool nativeObserved = capture_native_machine(nativeMachine);
      const DWORD nativeError = nativeObserved ? ERROR_SUCCESS : GetLastError();
      if (logFile) std::fprintf(logFile, "STAGE hook-architecture native-machine=0x%04x query-succeeded=%u query-error=%lu supported=%u\n",
         nativeMachine, nativeObserved ? 1U : 0U, nativeError, supports_capture_hooks(nativeMachine) ? 1U : 0U);
      if (!nativeObserved || !supports_capture_hooks(nativeMachine)) {
         if (logFile) std::fputs("BYPASS x64 capture hooks require native AMD64 Windows; no graphics hooks installed\n", logFile);
         return ERROR_NOT_SUPPORTED;
      }
   }
   PS_CAPTURE_STAGE(22);
   diag_step("step=cs-arch-ok\n");
   if (installed) {
      diag_step("step=cs-restart-publishers\n");
      if (logFile) std::fputs("STAGE restart-publishers\n", logFile);
      // Present was installed by swapping the object's table (or by the atomic
      // patch), not through MinHook.  Stop restored the table, so site 0 has
      // nothing to re-enable: put Present back the same way it went in.
      if (presentExternallyHooked) {
         void *restartOriginal = nullptr;
         bool reinstalled = false;
         if (presentVtableHooked && swapchainObject != 0)
            reinstalled = vtable_hook(
               reinterpret_cast<void *>(static_cast<std::uintptr_t>(swapchainObject)),
               reinterpret_cast<void *>(&present), &restartOriginal);
         else if (hookTargets[0] != nullptr)
            reinstalled = atomic_hook(hookTargets[0], reinterpret_cast<void *>(&present),
               &restartOriginal);
         if (!reinstalled) {
            if (logFile) std::fputs("FAIL restart-present\n", logFile);
            return ERROR_INVALID_FUNCTION;
         }
         std::memcpy(&originalPresent, &restartOriginal, sizeof(restartOriginal));
      }
      if (!publisher_start() || !color_publisher_start()) {
         restore_object_table();
         publisher_stop();
         color_publisher_stop();
         return ERROR_NOT_ENOUGH_MEMORY;
      }
      for (std::size_t site = presentExternallyHooked ? 1 : 0;
         site < active_hook_sites(hookTargets.size()); ++site)
      MH_QueueEnableHook(hookTargets[site]);
      MH_STATUS applied = MH_OK;
      {
         ThreadFreezer frozen;
         applied = MH_ApplyQueued();
      }
      if (logFile) std::fprintf(logFile, "STAGE restart-hooks status=%d\n", static_cast<int>(applied));
      if (applied != MH_OK) {
         restore_object_table();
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
   if (targetsInjected.load(std::memory_order_acquire)) {
      hookTargets = injectedTargets;
      diag_step("step=cs-injected-targets\n");
   } else {
      if (injectedEntry.load(std::memory_order_acquire)) {
         diag_step("step=cs-probe-declined-injected\n");
         if (logFile) std::fputs("BYPASS probe device declined: entry runs on the mapper"
            " thread and no hook targets were delivered\n", logFile);
         return ERROR_NOT_SUPPORTED;
      }
      diag_step("step=cs-probe-window\n");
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
      diag_step("step=cs-d3d11-create\n");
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
      // Indices are the ID3D11DeviceContextVtbl / IDXGISwapChainVtbl member
      // order from the Windows SDK headers, not guesses: a wrong slot trampolines
      // into a setter that dereferences its argument pointer and faults inside
      // d3d11 on the first frame.
      hookTargets = {swapTable[8], contextTable[13], contextTable[12],
         contextTable[21], contextTable[20]};
      diag_value("vt7", reinterpret_cast<unsigned long long>(swapTable[7]));
      diag_value("vt8", reinterpret_cast<unsigned long long>(swapTable[8]));
      diag_value("vt13", reinterpret_cast<unsigned long long>(contextTable[13]));
      diag_value("vt14", reinterpret_cast<unsigned long long>(contextTable[14]));
      diag_value("vt15", reinterpret_cast<unsigned long long>(contextTable[15]));
      diag_value("vt16", reinterpret_cast<unsigned long long>(contextTable[16]));
   }
   if (ntQueryStub != 0) {
      // The injector delivered four contiguous stubs: query, protect, allocate,
      // free.  Installing them keeps every MinHook memory call off ntdll.
      void *stubs[4] = {
         reinterpret_cast<void *>(static_cast<ULONG_PTR>(ntQueryStub)),
         reinterpret_cast<void *>(static_cast<ULONG_PTR>(ntQueryStub + 16)),
         reinterpret_cast<void *>(static_cast<ULONG_PTR>(ntQueryStub + 32)),
         reinterpret_cast<void *>(static_cast<ULONG_PTR>(ntQueryStub + 48)) };
      PsInstallMemoryShim(stubs);
   }
   if (stopStageOverride == 1) return ERROR_SUCCESS;
   // Bring-up probe: prove the delivered syscall stubs actually work from
   // inside the target before MinHook depends on them.  The MinHook shim
   // exports live in a C translation unit, so the declarations carry C linkage.
   // Bring-up switch, now off: the probe answered (query and allocate both
   // succeed inside a live client, entry result 960), so it stays out of the
   // path that the self-tests exercise.
   static volatile LONG kProbeShim = 0;
   if (kProbeShim && injectedEntry.load(std::memory_order_acquire) && PsShimInstalled()) {
      MEMORY_BASIC_INFORMATION shimProbe{};
      if (PsQuery(reinterpret_cast<void *>(&probe_target), &shimProbe, sizeof(shimProbe)) == 0)
         return 941;
      void *shimAlloc = PsAlloc(nullptr, 0x1000, PAGE_READWRITE);
      if (shimAlloc == nullptr) return 951;
      PsFree(shimAlloc);
      return 960;
   }
   PS_CAPTURE_STAGE(23);
   diag_step("step=cs-mh-init\n");
   const MH_STATUS initialized = MH_Initialize();
   PS_CAPTURE_STAGE(24);
   diag_step("step=cs-mh-init-ok\n");
   // Bisect point: everything above ran without MinHook being initialised.
   if (stopStageOverride == 2) {
      installed = true;
      stopping.store(false, std::memory_order_release);
      running = true;
      enabled = true;
      return ERROR_SUCCESS;
   }
   diag_step("step=cs-before-stage-log\n");
   if (logFile) std::fprintf(logFile, "STAGE hook-initialize status=%d\n", static_cast<int>(initialized));
   diag_step("step=cs-stage-log-done\n");
   if (initialized != MH_OK) {
      PS_CAPTURE_STAGE(889);
      diag_value("mh-init", static_cast<unsigned long long>(initialized));
      return 71;
   }
   if (stopStageOverride == 2) return ERROR_SUCCESS;
   PS_CAPTURE_STAGE(402);
   {
      using QueryVirtualMemory = LONG (NTAPI *)(HANDLE, void *, ULONG, void *, SIZE_T, SIZE_T *);
      QueryVirtualMemory query = nullptr;
      unsigned long long raw = ntQueryStub;
      std::memcpy(&query, &raw, sizeof(query));
      MEMORY_BASIC_INFORMATION probeInfo{};
      SIZE_T returned = 0;
      const LONG status = query ? query(GetCurrentProcess(), &probe_target, 0,
         &probeInfo, sizeof(probeInfo), &returned) : -1;
      PS_CAPTURE_STAGE(status >= 0 ? 403 : 404);
      probeSink = static_cast<int>(returned);
   }
   // Local MinHook self-probe.  Off: enabling a hook on our own function while
   // the host holds its graphics device is what terminates the manual self-test
   // (peak stage 246, no further stage), and the probe proves nothing the
   // capture path does not already exercise on Present.
   static volatile LONG kLocalHookProbe = 0;
   PS_CAPTURE_STAGE(245);
   if (kLocalHookProbe) {
      const MH_STATUS selfCreate = MH_CreateHook(reinterpret_cast<LPVOID>(&probe_target),
         reinterpret_cast<LPVOID>(&probe_detour), reinterpret_cast<LPVOID *>(&probeOriginal));
      PS_CAPTURE_STAGE(246);
      if (selfCreate == MH_OK) {
         const MH_STATUS selfEnable = MH_EnableHook(reinterpret_cast<LPVOID>(&probe_target));
         PS_CAPTURE_STAGE(247);
         if (selfEnable == MH_OK) {
            probeSink = probe_target(1);
            PS_CAPTURE_STAGE(248);
            MH_DisableHook(reinterpret_cast<LPVOID>(&probe_target));
         }
      }
   }
   if (stopStageOverride == 3) return ERROR_SUCCESS;
   // PRISMSHADE_HOOK_LIMIT selects how many of the five sites are hooked, so a
   // faulty one can be isolated without a rebuild.
   //
   // Default is Present only.  Every Draw-family index below is off: hooking
   // contextTable[15] as Draw trampolines into a function that dereferences its
   // second argument as a pointer (`48 0f be 82 c9 00 00 00`, i.e.
   // movsx eax, byte [rdx+0xC9]) and faults on the count this detour passes.  A
   // wrong slot makes the runtime fault inside d3d11 on the first frame, which
   // is worse than capturing no depth, so the crash-prone sites stay opt-in
   // until the real indices are confirmed against a running target.
   const int hookLimit = static_cast<int>(hookLimitOverride);
   // The environment is not walked here: GetEnvironmentVariableW faults
   diag_value("hook-limit", static_cast<unsigned long long>(hookLimit));
   if (stopStageOverride == 4) {
      installed = true;
      stopping.store(false, std::memory_order_release);
      running = true;
      enabled = true;
      return ERROR_SUCCESS;
   }
   bool hooks = true;
   bool atomicPresent = false;
   // Bring-up bisect: Present is driven by the hand-written thunk first.
   // The stamp thunk bypasses the real detour, which would leave the bridge
   // empty on every run; Present is installed as the sampling detour instead.
   const bool usePresentThunk = stopStageOverride == 7;
   void *presentThunk = nullptr;
   std::size_t presentThunkSize = 0;
   if (usePresentThunk && hookLimit > 0 && hookTargets[0] != nullptr) {
      presentThunk = build_stamp_thunk(1900, &presentThunkSize);
      if (!presentThunk) hooks = false;
   }
   do {
      if (!hooks) break;
      if (hookLimit > 0 && usePresentThunk && presentThunk != nullptr && hookTargets[0] != nullptr) {
         void *thunkOriginal = nullptr;
         if (!hook("Present", hookTargets[0], presentThunk, thunkOriginal)) { hooks = false; break; }
         std::memcpy(static_cast<unsigned char *>(presentThunk) + presentThunkSize - 8, &thunkOriginal, 8);
         std::memcpy(&originalPresent, &thunkOriginal, sizeof(thunkOriginal));
      } else if (hookLimit > 0 && hookTargets[0] != nullptr) {
         // In a live client the patch must be atomic; the MinHook path is kept
         // for the local probe device, where no renderer is racing it.
         // The vtable route is for the live client, where a code-page patch is
         // the thing that gets the process killed.  A host of ours (the
         // self-tests) keeps MinHook, which is also what their shutdown path
         // expects: a swapped swapchain table must outlive the process, and
         // teardown releases the swapchain after capture_stop.
         if (injectedEntry.load(std::memory_order_acquire) && bringUpPublishersOff != 0) {
            void *atomicOriginal = nullptr;
            bool hookInstalled = false;
            // Swap the object's table first: it changes one pointer in the
            // client's own heap and leaves dxgi's code page alone.
            // Right-item check.  The delivered Present address is translated from
            // our own dxgi build; the object in the client may belong to a table
            // whose slot 8 is a different function entirely.  The object's own
            // table is the authority, so compare and adopt it when they differ,
            // and leave both numbers in the diag channel.
            if (swapchainObject != 0) {
               auto **liveTable = *reinterpret_cast<void ***>(
                  static_cast<std::uintptr_t>(swapchainObject));
               void *livePresent = liveTable != nullptr ? liveTable[8] : nullptr;
               diag_value("present-provided",
                  static_cast<unsigned long long>(reinterpret_cast<std::uintptr_t>(hookTargets[0])));
               diag_value("present-object",
                  static_cast<unsigned long long>(reinterpret_cast<std::uintptr_t>(livePresent)));
               if (livePresent != nullptr && livePresent != hookTargets[0]) {
                  hookTargets[0] = livePresent;
                  diag_value("present-adopted", 1);
               }
            }
            if (swapchainObject != 0)
               hookInstalled = vtable_hook(
                  reinterpret_cast<void *>(static_cast<std::uintptr_t>(swapchainObject)),
                  reinterpret_cast<void *>(&present), &atomicOriginal);
            if (!hookInstalled
                && !atomic_hook(hookTargets[0], reinterpret_cast<void *>(&present), &atomicOriginal)) {
               lastHookStatus = static_cast<MH_STATUS>(atomicHookFail);
               hooks = false;
               break;
            }
            std::memcpy(&originalPresent, &atomicOriginal, sizeof(atomicOriginal));
            atomicPresent = true;
            presentExternallyHooked = true;
            presentVtableHooked = hookInstalled;
            for (unsigned f = 0; f < factoryCount; ++f)
               factory_hook(reinterpret_cast<void *>(static_cast<std::uintptr_t>(factoryObjects[f])), f);
            if (hookInstalled && adoptCount > 1) {
               unsigned adopted = 1;
               for (unsigned i = 1; i < adoptCount; ++i) {
                  void *extraOriginal = nullptr;
                  if (adoptObjects[i] != 0
                      && vtable_hook(
                         reinterpret_cast<void *>(static_cast<std::uintptr_t>(adoptObjects[i])),
                         reinterpret_cast<void *>(&present), &extraOriginal, i)) {
                     ++adopted;
                     diag_value("vtable-adopt-object",
                        static_cast<unsigned long long>(adoptObjects[i]));
                  }
               }
               diag_value("vtable-adopted", adopted);
               diag_value("vtable-adopt-total", adoptCount);
            }
         } else if (!hook("Present", hookTargets[0], present, originalPresent)) {
            hooks = false;
            break;
         }
      }
      if (hookLimit > 1 && !hook("Draw", hookTargets[1], draw, originalDraw)) { hooks = false; break; }
      if (hookLimit > 2 && !hook("DrawIndexed", hookTargets[2], indexed, originalIndexed)) { hooks = false; break; }
      if (hookLimit > 3 && !hook("DrawInstanced", hookTargets[3], instanced, originalInstanced)) { hooks = false; break; }
      if (hookLimit > 4 && !hook("DrawIndexedInstanced", hookTargets[4], indexed_instanced, originalIndexedInstanced)) { hooks = false; break; }
   } while (false);
   // Anchor hook: CreateDXGIFactory1 comes from the target's own export table,
   // so it is valid for whatever dxgi build the client maps.  For this probe the
   // detour only stamps the stage word and jumps through the trampoline.
   // OFF by default: enabling this patch on the client's own dxgi page is what
   // terminates the process (measured: stage 1850, then exit 0xc0000005), so the
   // shippable path must not touch a graphics code page.
   static volatile LONG kFactoryHook = 0;
   bool factoryHookCreated = false;
   if (kFactoryHook && hookLimit > 0 && factoryHookTarget != 0) {
      std::size_t factoryThunkSize = 0;
      void *factoryThunk = build_stamp_thunk(1870, &factoryThunkSize);
      void *factoryOriginal = nullptr;
      if (factoryThunk != nullptr
         && hook("CreateDXGIFactory1",
            reinterpret_cast<void *>(static_cast<ULONG_PTR>(factoryHookTarget)),
            factoryThunk, factoryOriginal)) {
         std::memcpy(static_cast<unsigned char *>(factoryThunk) + factoryThunkSize - 8,
            &factoryOriginal, 8);
         factoryHookCreated = true;
      } else {
         PS_CAPTURE_STAGE(factoryThunk == nullptr ? 1873 : 1874);
      }
   }
   PS_CAPTURE_STAGE(800);
   if (!hooks) PS_CAPTURE_STAGE(888);
   diag_step(hooks ? "step=cs-hooks-ok\n" : "step=cs-hooks-fail\n");
   diag_step("step=cs-hooks-created\n");
   if (logFile) std::fprintf(logFile, "STAGE publisher-start hooks-created=%u\n", hooks ? 1U : 0U);
   const bool publishersOff = bringUpPublishersOff != 0;
   // With a bridge page set, the page store is the publisher and the pipe
   // workers are deliberately absent; that is success, not a failed start.
   const bool bridgeStore = publisher_bridge_active();
   const bool pub  = publishersOff ? hooks : (hooks && (publisher_start() || bridgeStore));
   PS_CAPTURE_STAGE(810);
   diag_step(pub ? "step=cs-pub-ok\n" : "step=cs-pub-fail\n");
   const bool cpub = publishersOff ? pub : (pub && (color_publisher_start() || bridgeStore));
   PS_CAPTURE_STAGE(820);
   diag_step(cpub ? "step=cs-cpub-ok\n" : "step=cs-cpub-fail\n");
   if (!cpub) {
      const DWORD failure = (factoryHookTarget != 0 && !factoryHookCreated)
         ? 100 + static_cast<DWORD>(lastHookStatus) : 73;
      PS_CAPTURE_STAGE(failure == 73 ? 891 : 892);
      // The swapchain table may already have been swapped: put it back before
      // the page it points into is abandoned.
      restore_object_table();
      publisher_stop();
      color_publisher_stop();
      MH_Uninitialize();
      if (logFile) std::fputs("FAIL hooks-or-publishers\n", logFile);
      return failure;
   }
   // An atomically patched site has no MinHook entry to enable, and queueing it
   // would make MH_ApplyQueued fail on the missing hook.
   for (std::size_t site = atomicPresent ? 1 : 0; site < active_hook_sites(hookTargets.size()); ++site)
      MH_QueueEnableHook(hookTargets[site]);
   diag_step("step=cs-apply-hooks\n");
   if (logFile) std::fputs("STAGE hook-enable begin\n", logFile);
   MH_STATUS applied = MH_OK;
   PS_CAPTURE_STAGE(830);
   // Suspending the host's threads from inside the host is a tamper signature on
   // this target; on the injected path the hooks are applied without the freeze.
   if (!injectedEntry.load(std::memory_order_acquire)) {
      ThreadFreezer frozen;
      diag_step("step=cs-threads-frozen\n");
      applied = MH_ApplyQueued();
   } else {
      applied = MH_ApplyQueued();
   }
   PS_CAPTURE_STAGE(840);
   if (logFile) std::fprintf(logFile, "RESULT hook-enable status=%d\n", static_cast<int>(applied));
   if (applied != MH_OK) {
      PS_CAPTURE_STAGE(890);
      diag_value("mh-apply", static_cast<unsigned long long>(applied));
      restore_object_table();
      publisher_stop();
      color_publisher_stop();
      MH_Uninitialize();
      return 100 + static_cast<DWORD>(applied);
   }
   // Bisect point: MinHook is initialised, every hook is created and enabled.
   if (stopStageOverride == 3) {
      installed = true;
      stopping.store(false, std::memory_order_release);
      running = true;
      enabled = true;
      return ERROR_SUCCESS;
   }
   if (factoryHookCreated) {
      const MH_STATUS factoryStatus = MH_EnableHook(
         reinterpret_cast<LPVOID>(static_cast<ULONG_PTR>(factoryHookTarget)));
      PS_CAPTURE_STAGE(factoryStatus == MH_OK ? 1876 : 1875);
   }
   PS_CAPTURE_STAGE(850);
   // Present is null when the injector could not resolve a valid target.  The
   // unguarded read here was the live crash: stage 1850, then 0xc0000005 from a
   // load of address 0, which read as a graphics fault for several rounds.
   if (hookTargets[0] != nullptr) {
      unsigned char firstByte = 0;
      std::memcpy(&firstByte, hookTargets[0], 1);
      PS_CAPTURE_STAGE(firstByte == 0xE9 || firstByte == 0x48 ? 1860 : 1861);
   } else {
      PS_CAPTURE_STAGE(1862);
   }
   diag_step("step=cs-ready\n");
   installed = true;
      stopping.store(false, std::memory_order_release);
   collecting = true;
   running = true;
   enabled = true;
   if (logFile) std::fputs("STAGE capture-ready restart=0\n", logFile);
   return ERROR_SUCCESS;
}

DWORD capture_stop()
{
   std::lock_guard<prismshade::windows::SrwMutex> lifecycleGuard(lifecycle);
   enabled = false;
   stopping.store(true, std::memory_order_release);
   // Bounded, and skipped entirely when no detour is running: the injector
   // calls this on a remote thread with its own wait budget, and a stop that
   // blocks longer than that budget is reported as a failed cleanup.
   if (inFlight.load(std::memory_order_acquire) != 0) {
      for (int drain = 0; drain < 250 && inFlight.load(std::memory_order_acquire) != 0; ++drain) Sleep(1);
      if (inFlight.load(std::memory_order_acquire) != 0) {
         // A detour is still executing in the publishers or the copy page.
         // Tearing them down now is a use-after-free in the client; leave the
         // hooks in place and let the next stop retry.
         if (logFile) std::fprintf(logFile, "FAIL stop-inflight drained=%ld\n", inFlight.load());
         return ERROR_RETRY;
      }
   }
   if (logFile) std::fprintf(logFile, "STAGE stop-inflight drained=%ld\n", inFlight.load());
   // Put the swapchain's own table back before anything tears the copy page
   // down: release of a live swapchain through a vtable that no longer exists
   // is what faulted at controller shutdown in the manual self-test.
   restore_object_table();
   if (logFile) std::fputs("STAGE stop-entry\n", logFile);
   DWORD result = ERROR_SUCCESS;
   if (installed) {
      // Site 0 has no MinHook entry when Present was installed through the
      // object table or the atomic patch; queueing it would fail.
      for (std::size_t site = presentExternallyHooked ? 1 : 0;
         site < active_hook_sites(hookTargets.size()); ++site)
         MH_QueueDisableHook(hookTargets[site]);
      MH_STATUS applied = MH_OK;
      {
         ThreadFreezer frozen;
         applied = MH_ApplyQueued();
      }
      if (logFile) std::fprintf(logFile, "RESULT hook-disable status=%d\n", static_cast<int>(applied));
      // One failed disable must not wedge capture: finish the teardown and
      // report the status afterwards.
      if (applied != MH_OK) result = ERROR_INVALID_FUNCTION;
   }
   std::lock_guard<prismshade::windows::SrwMutex> observationGuard(observations);
   publisher_stop();
   color_publisher_stop();
   shared_depth_release();
   running = false;
   candidates = {};
   readbacks = {};
   readbackDevice.Reset();
   if (logFile) {
      std::fputs("STOP capture disabled; DLL resident until process exit\n", logFile);
      logFile = nullptr;
   }
   captureLog.reset();
   return result;
}

}
