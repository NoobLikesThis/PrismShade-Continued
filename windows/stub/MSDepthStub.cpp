// The internal half of the merge.
//
// The manual mapper already delivers a payload into the client, and that route
// is not what gets seen: a big runtime with MinHook byte patches, a worker
// thread, a named pipe and a PrismShade bridge inside the game is.  This producer
// is the opposite shape â€” one image, no thread, no pipe, no code-page write.
// It only swaps two vtable pointers the client already owns, copies the bound
// depth surface into a shared texture at the sky pass, and leaves the handle in
// the bridge page the injector committed.  The external host reads that page
// and the overlay opens the surface on its own device, which is exactly how the
// external route already consumes depth.

#include "../loaders/MSManualMap.h"
#include "../bridge/MSBridgeLayout.h"
#include "../transport/MSBridgeRing.h"
#include "../transport/MSDepthPacket.h"
#include "../proxy/MSSkyCluster.h"
#include "MSMsaaResolveBytes.h"
#include "MSUnderUiCopyBytes.h"

#include <d3d11.h>
#include <d3d11_4.h>   // ID3D11Multithread: the legal cross-thread context lock
#include <dxgi.h>
#include <dxgi1_2.h>   // IDXGISwapChain1: GetLastPresentCount is the frame clock
#include <dxgi1_3.h>   // IDXGISwapChain3: GetCurrentBackBufferIndex names the presented buffer

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>

#include <tlhelp32.h>
#include <xmmintrin.h>   // one SSE square root; the stub adds no CRT math import
#include "hde64.h"

#if defined(_MSC_VER)
#include <intrin.h>
#define PS_RETURN_ADDRESS() _ReturnAddress()
#else
#define PS_RETURN_ADDRESS() __builtin_extract_return_addr(__builtin_return_address(0))
#endif

namespace {

namespace pw = prismshade::windows;

// IDXGISwapChain: IUnknown's three, IDXGIObject's four, GetDevice at 7,
// Present at 8.
constexpr std::size_t kPresentSlot = 8;
// ID3D11DeviceContext: IUnknown's three, ID3D11DeviceChild's four,
// VSSetConstantBuffers at 7, PSSetShader at 9.
constexpr std::size_t kSetShaderSlot = 9;
// ID3D11DeviceContext slot order, counted from the SDK declaration after
// IUnknown (0-2) and ID3D11DeviceChild (3-6): OMSetRenderTargets 33,
// OMSetRenderTargetsAndUnorderedAccessViews 34, RSSetViewports 44,
// ClearUnorderedAccessViewFloat 52, ClearDepthStencilView 53, GenerateMips 54.
// OMSetRenderTargets is the one call that carries the depth view the client just
// bound; reading it from the argument is the difference between a sampler that
// survives and one that takes the client down.  It is also the slot MV patches
// (vtable + 0x108) in its own client-side payload.
constexpr std::size_t kOMSetSlot = 33;
// OMSetRenderTargetsAndUnorderedAccessViews: the same depth view in the same
// argument position, for an engine that binds UAVs.
constexpr std::size_t kOMSetUAVSlot = 34;
// ClearDepthStencilView: the one call this client hands a depth view to on every
// frame even when it binds its targets without one.
constexpr std::size_t kClearDepthSlot = 53;
// The host anchors its table search on the same clear entry, so the two spellings
// of that slot are kept together and asserted together.
constexpr std::size_t kOmClearSlot = 53;
// One source of truth for the table indices.  53 is the anchor: the SDK's
// declaration order, the host's own clear slot and the self-test all agree on
// it, and the rest are asserted against it so no later edit can move one
// number alone (the old block was one low for the whole OM family).
static_assert(kClearDepthSlot == 53, "ClearDepthStencilView is ID3D11DeviceContext slot 53");
static_assert(kOmClearSlot == kClearDepthSlot, "the host anchor and the detour name one slot");
static_assert(kOMSetSlot == kClearDepthSlot - 20, "OMSetRenderTargets is 20 slots before the clear");
static_assert(kOMSetUAVSlot == kOMSetSlot + 1, "the UAV variant follows OMSetRenderTargets");
static_assert(kSetShaderSlot == 9, "PSSetShader is ID3D11DeviceContext slot 9");
// ID3D11DeviceContext1 reaches slot 131, and a table copied shorter than the
// interface would send one of those calls into whatever follows it.
constexpr std::size_t kTableSlots = 160;

using SetShaderFn = void(STDMETHODCALLTYPE *)(ID3D11DeviceContext *, ID3D11PixelShader *,
   ID3D11ClassInstance *const *, UINT);
using PresentFn = HRESULT(STDMETHODCALLTYPE *)(IDXGISwapChain *, UINT, UINT);
using OMSetRenderTargetsFn = void(STDMETHODCALLTYPE *)(ID3D11DeviceContext *, UINT,
   ID3D11RenderTargetView *const *, ID3D11DepthStencilView *);
using OMSetRenderTargetsAndUAVsFn = void(STDMETHODCALLTYPE *)(ID3D11DeviceContext *, UINT,
   ID3D11RenderTargetView *const *, ID3D11DepthStencilView *, UINT, UINT,
   ID3D11UnorderedAccessView *const *, const UINT *);
using ClearDepthStencilViewFn = void(STDMETHODCALLTYPE *)(ID3D11DeviceContext *,
   ID3D11DepthStencilView *, UINT, FLOAT, UINT8);

struct Bridge {
   std::uint64_t base = 0;
   std::uint64_t size = 0;
   std::uint64_t key = 0;

   bool usable() const { return base != 0 && size > pw::BridgeSharedOffset + sizeof(pw::BridgeSharedDepth); }
};

Bridge gBridge;
pw::SkyCluster gCluster;
std::atomic<std::uint64_t> gFrame{0};
// Paced producer: the client's own Present counter is the clock, so sampling runs
// on its frame edges instead of on a blind timer.  The period is published with
// every record, which is how the overlay reports the rate the client is really
// hitting rather than a number of our own making.
static std::uint64_t gQpcFrequency = 0;
static std::uint32_t gFramePeriodMicroseconds = 0;
// The back-buffer shape, read once when the producer starts.  GetDesc on a
// swapchain the client is presenting on is not safe from another thread - it
// walks the chain's internal state - so it is never called in the sampling loop.
static std::uint32_t gSwapWidth = 0;
static std::uint32_t gSwapHeight = 0;
static volatile LONG gProducerStop = 0;
static bool gProducerMode = false;
// Set first thing in DxCacheEnd.  Every timer, producer and hook callback tests
// it on entry, so a callback that already fired cannot touch the objects the
// teardown is about to release.
static volatile LONG gShuttingDown = 0;
// Serialises depth publication end to end: the candidate selection, the shared
// surface it copies into and the record it publishes are one critical section,
// shared by the sampler timer, the OM detour and the Present thread.  A spin
// with a yield, not a kernel lock: the section is short and contended by at
// most three threads, and InterlockedCompareExchange is an intrinsic, so this
// image adds no import for it.
static volatile LONG gDepthLock = 0;

struct DepthLock {
   DepthLock() { while (InterlockedCompareExchange(&gDepthLock, 1, 0) != 0) Sleep(0); }
   ~DepthLock() { InterlockedExchange(&gDepthLock, 0); }
   DepthLock(const DepthLock &) = delete;
   DepthLock &operator=(const DepthLock &) = delete;
};

ID3D11Device *gDevice = nullptr;
ID3D11DeviceContext *gContext = nullptr;
void **gContextTable = nullptr;
void **gContextObjectTable = nullptr;
void *gOriginalSetShader = nullptr;
void *gOriginalOMSet = nullptr;
void *gOriginalOMSetUAV = nullptr;
void *gOriginalClear = nullptr;
// The private pool the image creates inside the client, bound here so the
// read-only sampler's timer (and the bring-up work) run on threads ntdll
// started for a pool of ours, never on a client thread.  Declared ahead of
// the sampler because the timer binds the environment.  The environment must
// be static: ntdll reads it while the work is queued, so it outlives the
// submit.  A null environment would hand the work to the process DEFAULT
// pool - a client thread - and the live client answers that with a frozen
// renderer; the bench target's default pool tolerated it, which is why the
// bench never saw that failure.
static PTP_POOL gPrivatePool = nullptr;
static PTP_WORK gPrivateWork = nullptr;
static TP_CALLBACK_ENVIRON gPrivateEnv;
// Set only on the entry-patch (relay) route; the clone route never touches a
// code page and never sets it.  The clear detour keys its copy gate on this.
static bool gRelayGroup = false;
// The read-only sampler's lock: the context's own D3D11 multithread guard, so
// a copy issued from the private pool's timer thread is the same legal
// second-thread access the runtime already arbitrates.
static ID3D11Multithread *gMultithread = nullptr;
// The depth view handed to OMSetRenderTargets, held with one reference of our
// own so the client can release it whenever it likes.  Written on the render
// thread, read on the render thread.
ID3D11DepthStencilView *gCapturedView = nullptr;

void **gSwapchainTable = nullptr;
void **gSwapchainObjectTable = nullptr;
void *gSwapchainObject = nullptr;
void *gOriginalPresent = nullptr;

// Depth candidate bookkeeping.  The reference internal keeps one selected
// surface, its score and a count of frames it went unused; the same three words
// appear in its image at g_selected / g_score / g_missed.
ID3D11Texture2D *gSelected = nullptr;
int gSelectedScore = 0;
volatile LONG gSelectedMissed = 0;   // touched from both hook threads
// Drops the selection once it has gone unused for too many presents.  Its own
// function so the lock's RAII never meets hook_present's __try (C2712).
static void drop_selected_on_miss()
{
   if (gSelected == nullptr || InterlockedIncrement(&gSelectedMissed) <= 5) return;
   ID3D11Texture2D *dropped = nullptr;
   {
      DepthLock lock;
      dropped = gSelected;
      gSelected = nullptr;
      gSelectedScore = 0;
      gSelectedMissed = 0;
   }
   if (dropped != nullptr) dropped->Release();
}
IDXGISwapChain *gSwapchain = nullptr;
// Set from the argument page: score candidates at every Present, which is the
// reference's policy.  The sky-cluster path stays as a cheaper trigger.
static bool gSampleOnPresent = false;
// Bisect knob from the argument page.  1 = heartbeat: publish a bare record on
// every detour entry and touch nothing else, which separates "the hook is not
// running" from "the sampler stopped".
static DWORD gBodyStage = 4;
// The host's stage word, so the patch can leave breadcrumbs the injector reads
// after the fact.  Peak stage is the only surviving evidence of where a client
// died, since the page goes with it.
static volatile DWORD *gStage = nullptr;
// Last refusal from a memory API, published through the arg page's reserved word.
// In a live client the guard interposes VirtualProtect and the number it hands
// back is the only way to tell a guard refusal from a page that cannot commit.
static volatile DWORD64 *gLastError = nullptr;
// NtProtectVirtualMemory stub the mapper plants inside the target (index 1 of the
// table, sixteen bytes after index 0).  A guarded client ends the process on the
// first VirtualProtect call made from injected code, so the page is flipped by a
// raw syscall the kernel answers directly, with no ntdll frame to intercept.
using NtProtectVirtualMemoryFn = LONG(NTAPI *)(HANDLE, void **, SIZE_T *, ULONG, ULONG *);
static NtProtectVirtualMemoryFn gNtProtect = nullptr;
// Hardware-breakpoint route.  A guarded client verifies dxgi's code pages, so
// Present's prologue is never written: Dr0 points at the entry, the handler hands
// the frame to the detour before the first byte executes, and the trampoline
// carries the displaced prologue for the call back into the real Present.  Dr
// registers are per-thread state, so every thread of the client is armed.
static void *gBreakpointEntry = nullptr;
static void *gBreakpointDetour = nullptr;
// Second execution slot.  Dr0 carries Present; Dr1 carries OMSetRenderTargets so
// the depth capture costs no write into dxgi's code - the operation this client
// has ended a session over at every attempt.
static void *gOMBreakpointEntry = nullptr;
static void *gOMBreakpointDetour = nullptr;
// Set by the no-trampoline route: the detour calls the entry directly and puts
// Dr1 back on itself afterwards.
static bool gOMNoTrampoline = false;
static PVOID gBreakpointFilters = nullptr;
using AddVectoredHandlerFn = PVOID(NTAPI *)(ULONG, PVECTORED_EXCEPTION_HANDLER);

// Runs on whichever thread took the breakpoint, before Present's first byte.  The
// context handed back continues at the detour; Present itself is untouched, so a
// decoder or a checksum sees exactly the bytes that shipped.
static LONG NTAPI present_breakpoint_handler(EXCEPTION_POINTERS *info)
{
   if (info == nullptr || info->ExceptionRecord == nullptr || info->ContextRecord == nullptr)
      return EXCEPTION_CONTINUE_SEARCH;
   if (info->ExceptionRecord->ExceptionCode != EXCEPTION_SINGLE_STEP)
      return EXCEPTION_CONTINUE_SEARCH;
   CONTEXT *context = info->ContextRecord;
   const void *hit = reinterpret_cast<void *>(static_cast<std::uintptr_t>(context->Rip));
   void *detour = nullptr;
   if (hit == gBreakpointEntry) detour = gBreakpointDetour;
   else if (gOMBreakpointEntry != nullptr && hit == gOMBreakpointEntry)
      detour = gOMBreakpointDetour;
   if (detour == nullptr) return EXCEPTION_CONTINUE_SEARCH;
   // No-trampoline route: Dr1 is cleared for this thread before the detour runs,
   // so the detour may call the real entry and be let through.  It re-arms itself
   // on the way out.  Nothing of dxgi's prologue is ever copied.
   if (hit == gOMBreakpointEntry && hit != gBreakpointEntry) {
      context->Dr7 &= ~static_cast<DWORD64>(0x4);
      context->Dr1 = 0;
   }
   context->Dr6 = 0;
   context->Rip = static_cast<DWORD64>(reinterpret_cast<std::uintptr_t>(detour));
   return EXCEPTION_CONTINUE_EXECUTION;
}

// Puts Dr1 back on the calling thread after a no-trampoline call into the real
// entry.  GetCurrentThread is a pseudo handle, so no open/close is needed.
static void rearm_om_on_self()
{
   if (gOMBreakpointEntry == nullptr) return;
   CONTEXT context{};
   context.ContextFlags = CONTEXT_DEBUG_REGISTERS;
   HANDLE thread = GetCurrentThread();
   if (GetThreadContext(thread, &context) == FALSE) return;
   context.Dr1 = static_cast<DWORD64>(reinterpret_cast<std::uintptr_t>(gOMBreakpointEntry));
   context.Dr7 &= ~(static_cast<DWORD64>(0xF) << 20);
   context.Dr7 |= 0x4;
   context.Dr6 = 0;
   context.ContextFlags = CONTEXT_DEBUG_REGISTERS;
   SetThreadContext(thread, &context);
}

static bool arm_thread_breakpoint(DWORD threadId, void *address)
{
   HANDLE thread = OpenThread(
      THREAD_GET_CONTEXT | THREAD_SET_CONTEXT | THREAD_QUERY_INFORMATION, FALSE, threadId);
   if (thread == nullptr) return false;
   bool armed = false;
   CONTEXT context{};
   context.ContextFlags = CONTEXT_DEBUG_REGISTERS;
   if (GetThreadContext(thread, &context) != FALSE) {
      context.Dr0 = static_cast<DWORD64>(reinterpret_cast<std::uintptr_t>(address));
      // Execution breakpoint in slot 0: local enable set, RW0 and LEN0 cleared,
      // and the other three slots left exactly as the process had them.
      context.Dr7 &= ~(static_cast<DWORD64>(0x3) | (static_cast<DWORD64>(0xF) << 16));
      context.Dr7 |= 0x1;
      context.Dr6 = 0;
      context.ContextFlags = CONTEXT_DEBUG_REGISTERS;
      armed = SetThreadContext(thread, &context) != FALSE;
   }
   CloseHandle(thread);
   return armed;
}

// arm_all_threads_dr1 deleted 19 Nov with its only caller: Dr1 never delivers a
// trap on this client and the mass suspend that writes it is fatal on its own
// (HANDOFF: armed, no trap, dead 115 s).

static std::size_t arm_all_threads(void *address)
{
   HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
   if (snapshot == INVALID_HANDLE_VALUE) return 0;
   THREADENTRY32 entry{};
   entry.dwSize = sizeof(entry);
   const DWORD self = GetCurrentProcessId();
   std::size_t armed = 0;
   if (Thread32First(snapshot, &entry) != FALSE) {
      do {
         if (entry.th32OwnerProcessID != self) continue;
         if (arm_thread_breakpoint(entry.th32ThreadID, address)) ++armed;
      } while (Thread32Next(snapshot, &entry) != FALSE);
   }
   CloseHandle(snapshot);
   return armed;
}

// Arms the entry and registers the handler once.  A client that creates its
// render thread after this point misses the arm, which is why every rebind and
// every failed lookup re-runs the walk; the frame path itself costs one single-
// step exception per frame, which is the whole reason this route holds 120 fps.
static bool arm_present_breakpoint(void *entry, void *detour)
{
   if (entry == nullptr || detour == nullptr) return false;
   gBreakpointEntry = entry;
   gBreakpointDetour = detour;
   if (gBreakpointFilters == nullptr) {
      HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
      AddVectoredHandlerFn add = ntdll != nullptr
         ? reinterpret_cast<AddVectoredHandlerFn>(
              reinterpret_cast<void *>(GetProcAddress(ntdll, "RtlAddVectoredExceptionHandler")))
         : nullptr;
      if (add == nullptr) return false;
      gBreakpointFilters = add(1, &present_breakpoint_handler);
      if (gBreakpointFilters == nullptr) return false;
   }
   return arm_all_threads(entry) != 0;
}

// arm_om_breakpoint deleted 19 Nov: the Dr1 OM arm published zero records in
// every bench and live cell, and arming Dr1 on every thread is the step that
// killed the live client at stage 62 (HANDOFF).  The 12-byte entry patch with
// the host-built trampoline replaced it (bench: 20 records, format 41).  The
// route reports 133 wherever a stale flag still asks for it.

// Takes the two slots this image arms (Dr0 Present, Dr1 the retired OM arm) off
// one thread, preserving Dr2/Dr3 and their control bits exactly.
static bool disarm_thread_breakpoint(DWORD threadId)
{
   HANDLE thread = OpenThread(
      THREAD_GET_CONTEXT | THREAD_SET_CONTEXT | THREAD_QUERY_INFORMATION, FALSE, threadId);
   if (thread == nullptr) return false;
   bool cleared = false;
   CONTEXT context{};
   context.ContextFlags = CONTEXT_DEBUG_REGISTERS;
   if (GetThreadContext(thread, &context) != FALSE) {
      context.Dr0 = 0;
      context.Dr1 = 0;
      context.Dr6 = 0;
      // Local enables for slots 0 and 1 plus their RW/LEN fields; everything
      // else stays as the client had it.
      context.Dr7 &= ~(static_cast<DWORD64>(0x3)
         | (static_cast<DWORD64>(0xF) << 16) | (static_cast<DWORD64>(0xF) << 20));
      context.ContextFlags = CONTEXT_DEBUG_REGISTERS;
      cleared = SetThreadContext(thread, &context) != FALSE;
   }
   CloseHandle(thread);
   return cleared;
}

static void disarm_all_threads()
{
   HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
   if (snapshot == INVALID_HANDLE_VALUE) return;
   THREADENTRY32 entry{};
   entry.dwSize = sizeof(entry);
   const DWORD self = GetCurrentProcessId();
   if (Thread32First(snapshot, &entry) != FALSE) {
      do {
         if (entry.th32OwnerProcessID != self) continue;
         disarm_thread_breakpoint(entry.th32ThreadID);
      } while (Thread32Next(snapshot, &entry) != FALSE);
   }
   CloseHandle(snapshot);
}

// Teardown for the hardware-breakpoint route: debug registers first, then the
// vectored handler, then the globals the handler reads.  A thread left trapping
// after End would be redirected into a detour whose state is gone, and an armed
// Dr0 is itself something a guard checks.
static void disarm_breakpoints()
{
   disarm_all_threads();
   if (gBreakpointFilters != nullptr) {
      HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
      using RemoveVectoredHandlerFn = ULONG(NTAPI *)(PVOID);
      RemoveVectoredHandlerFn remove = ntdll != nullptr
         ? reinterpret_cast<RemoveVectoredHandlerFn>(
              reinterpret_cast<void *>(GetProcAddress(ntdll, "RtlRemoveVectoredExceptionHandler")))
         : nullptr;
      if (remove != nullptr) remove(gBreakpointFilters);
      gBreakpointFilters = nullptr;
   }
   gBreakpointEntry = nullptr;
   gBreakpointDetour = nullptr;
   gOMBreakpointEntry = nullptr;
   gOMBreakpointDetour = nullptr;
}

// Rebinding bookkeeping.  DXGI can hand the chain to a different Present after
// the first frame; only one site is patched at a time, so the displaced bytes
// and the trampoline slot in use are tracked together.
static unsigned char *gPatchedSite = nullptr;
static unsigned char gSavedBytes[32]{};
static std::size_t gSavedLength = 0;
static unsigned char *gTrampolineCursor = nullptr;
static std::size_t gTrampolineRemaining = 0;


ID3D11Texture2D *gShared = nullptr;
ID3D11Device *gSharedDevice = nullptr;
D3D11_TEXTURE2D_DESC gSharedDescription{};
std::uint64_t gHandle = 0;

// Copies a live COM object's method table into memory this image owns, so one
// slot can be exchanged without writing to any module's code page.
void **copy_table(void *object, std::size_t slots)
{
   void **table = *reinterpret_cast<void ***>(object);
   if (table == nullptr || slots == 0) return nullptr;
   const std::size_t bytes = slots * sizeof(void *);
   auto **copy = static_cast<void **>(VirtualAlloc(nullptr, kTableSlots * sizeof(void *),
      MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
   if (copy == nullptr) return nullptr;
   // Read only the slots the interface actually has.  The old fixed 160-slot
   // memcpy faulted when a shorter table sat near the end of a page and gave up
   // the whole Present hook; the swapchain table has 41 slots in IDXGISwapChain4.
   SIZE_T got = 0;
   if (!ReadProcessMemory(GetCurrentProcess(), table, copy, bytes, &got) || got != bytes) {
      VirtualFree(copy, 0, MEM_RELEASE);
      return nullptr;
   }
   return copy;
}

void publish_record(std::uint64_t handle, std::uint32_t width, std::uint32_t height,
   std::uint32_t format, std::uint64_t frame)
{
   if (!gBridge.usable()) return;
   auto *record = reinterpret_cast<volatile pw::BridgeSharedDepth *>(
      static_cast<std::uintptr_t>(gBridge.base) + pw::BridgeSharedOffset);
   // Two writers share this record (the stub and the runtime), so the sequence
   // transition is a claim: only one writer may move it to odd.  A plain
   // increment let two writers interleave their fields under one even sequence
   // and the reader accepted the mix.  A writer that finds it odd leaves the
   // record to its owner.
   const std::uint64_t before = record->sequence;
   if ((before & 1) != 0) return;
   if (InterlockedCompareExchange64(reinterpret_cast<volatile LONG64 *>(&record->sequence),
          static_cast<LONG64>(before + 1), static_cast<LONG64>(before))
       != static_cast<LONG64>(before))
      return;
   MemoryBarrier();   // claimed: odd, before any field store lands
   record->handle = pw::bridge_field(handle, gBridge.key, pw::BridgeLaneSharedHandle);
   record->frame = pw::bridge_field(frame, gBridge.key, pw::BridgeLaneFrame);
   record->width = pw::bridge_field32(width, gBridge.key, pw::BridgeLaneSharedWidth);
   record->height = pw::bridge_field32(height, gBridge.key, pw::BridgeLaneSharedHeight);
   record->format = pw::bridge_field32(format, gBridge.key, pw::BridgeLaneSharedFormat);
   // Frame period in microseconds, unmasked: the overlay uses it to show the
   // client's own rate, so a stale or missing value must read as zero, not as
   // noise that decodes into a plausible number.
   record->reserved = gFramePeriodMicroseconds;
   MemoryBarrier();   // every field is visible before the sequence goes even
   InterlockedIncrement64(reinterpret_cast<volatile LONG64 *>(&record->sequence));
}

static void emit_absolute_jump(unsigned char *at, const void *target);

// A relative control transfer this decoder cannot relocate: rel8/rel32
// conditional jumps, loop/jrcxz and every relative call/jmp.  A refusal leaves a
// stage behind; a verbatim copy would land at a trampoline-relative address and
// execute whatever is there.
static bool refuses_relocation(const hde64s &decoded)
{
   const unsigned char opcode = decoded.opcode;
   if (opcode == 0xE8 || opcode == 0xE9 || opcode == 0xEB || opcode == 0xE3) return true;
   if (opcode >= 0x70 && opcode <= 0x7F) return true;
   if (opcode == 0x0F && decoded.opcode2 >= 0x80 && decoded.opcode2 <= 0x8F) return true;
   return false;
}

// Copies the displaced prologue into the trampoline page and returns it, without
// writing anything into the target.  The Dr1 route calls back through this, so
// the caller never re-enters a breakpoint that is still armed.
static void *build_call_trampoline(unsigned char *target)
{
   // The trampoline lives in a page this image allocates for itself.  The page
   // the host hands over sits immediately below dxgi's image base (0x7ff8481a0000
   // against dxgi at 0x7ff8481b0000), inside the client's own module region, and
   // every live run that copied a prologue there ended with 0xC0000005 at exactly
   // this point while the same bytes copied fine in the bench.  A private RWX page
   // has no owner to object to it.
   static unsigned char *ownCursor = nullptr;
   static std::size_t ownRemaining = 0;
   if (ownCursor == nullptr) {
      // One request: executable and writable at once.  A live client refused it
      // (stage 49) and the refusal itself was harmless - the client survived and
      // printed the number.  What was not harmless was the repair: reserving
      // read-write and promoting the page afterwards, and copying a prologue
      // into the mapper's page, each ended a live run at stage 76.  Both are
      // gone.  A refused page now means the Dr1 route, which copies nothing and
      // needs no page at all.
      // The external table swap patches nothing, so it never needs this page -
      // and asking a guarded client for an RWX page is itself the signal the
      // 49 in every log is: the refusal, not a missing allocation.  On 18..24 the
      // page is not requested at all, so nothing can fall through to a patch.
      if (gBodyStage >= 18 && gBodyStage <= 24) {
         if (gStage != nullptr) *gStage = 132;   // 132: no trampoline on the swap route
         return nullptr;
      }
      void *page = VirtualAlloc(nullptr, 4096, MEM_COMMIT | MEM_RESERVE,
         PAGE_EXECUTE_READWRITE);
      if (page == nullptr) {
         if (gStage != nullptr) *gStage = 49;   // 49: no page for the trampoline
         return nullptr;
      }
      ownCursor = static_cast<unsigned char *>(page);
      ownRemaining = 4096;
   }
   gTrampolineCursor = ownCursor;
   gTrampolineRemaining = ownRemaining;
   unsigned char *trampoline = gTrampolineCursor;
   const bool usingOwn = true;
   if (target == nullptr) {
      if (gStage != nullptr) *gStage = 51;
      return nullptr;
   }
   if (gTrampolineRemaining < 64) {
      if (gStage != nullptr) *gStage = 52;
      return nullptr;
   }
   // Read the first bytes once into a private buffer and work from that.  A
   // previous build faulted at stage 76 with the client's exit code 0xC0000005,
   // and 76 was the gate before this decode: reading the entry in place is the
   // only step there that can fault on a table slot that is not what it claims.
   unsigned char head[32]{};
   __try {
      std::memcpy(head, target, sizeof(head));
   } __except (EXCEPTION_EXECUTE_HANDLER) {
      if (gStage != nullptr) *gStage = 67;   // 67: the entry itself is unreadable
      return nullptr;
   }
   std::size_t stolen = 0;
   while (stolen < 5) {
      hde64s decoded{};
      const unsigned length = hde64_disasm(head + stolen, &decoded);
      if (length == 0 || (decoded.flags & F_ERROR) != 0) {
         if (gStage != nullptr) *gStage = 53;
         return nullptr;
      }
      stolen += length;
   }
   if (stolen > 30 || stolen > gTrampolineRemaining - 32) {
      if (gStage != nullptr) *gStage = 54;
      return nullptr;
   }
   // Decode-only bisect: the prologue has been read and measured, and nothing is
   // copied or armed.  If this survives the client, the entry read is harmless
   // and the death belongs to the trampoline page or the arm.
   if (gBridge.usable() && gBridge.size > ::psbridge::kBisectDecodePark + 8
       && *reinterpret_cast<volatile std::uint64_t *>(
             static_cast<std::uintptr_t>(gBridge.base)
             + ::psbridge::kBisectDecodePark) == 4) {
      if (gStage != nullptr) *gStage = 69;
      return nullptr;
   }
   __try {
      std::memcpy(trampoline, head, stolen);
   } __except (EXCEPTION_EXECUTE_HANDLER) {
      if (gStage != nullptr) *gStage = 60;
      return nullptr;
   }
   for (std::size_t done = 0; done < stolen;) {
      hde64s decoded{};
      const unsigned length = hde64_disasm(head + done, &decoded);
      if (length == 0 || (decoded.flags & F_ERROR) != 0) {
         if (gStage != nullptr) *gStage = 59;
         return nullptr;
      }
      if ((decoded.modrm & 0xC7) == 0x05) {
         unsigned char *copy = trampoline + done;
         const std::size_t immediate = (decoded.flags & 0x3C) >> 2;
         auto *displacement = reinterpret_cast<std::int32_t *>(copy + length - immediate - 4);
         const std::intptr_t oldNext =
            reinterpret_cast<std::intptr_t>(target + done + length);
         const std::intptr_t newNext = reinterpret_cast<std::intptr_t>(copy + length);
         const std::intptr_t destination = oldNext + *displacement;
         const std::intptr_t rebased = destination - newNext;
         if (rebased < INT32_MIN || rebased > INT32_MAX) {
            if (gStage != nullptr) *gStage = 56;
            return nullptr;
         }
         *displacement = static_cast<std::int32_t>(rebased);
      } else if (refuses_relocation(decoded)) {
         if (gStage != nullptr) *gStage = 57;
         return nullptr;
      }
      done += length;
   }
   emit_absolute_jump(trampoline + stolen, target + stolen);
   FlushInstructionCache(GetCurrentProcess(), trampoline, stolen + 12);
   gTrampolineCursor = trampoline + stolen + 12 + 16;   // keep each copy disjoint
   gTrampolineRemaining = gTrampolineRemaining > stolen + 12 + 16
      ? gTrampolineRemaining - (stolen + 12 + 16) : 0;
   // The bookkeeping follows the page that was actually used; writing it back
   // unconditionally would have pointed the own-page cursor into the mapper's
   // page and handed the next call an address outside its own reservation.
   if (usingOwn) {
      ownCursor = gTrampolineCursor;
      ownRemaining = gTrampolineRemaining;
   }
   return trampoline;
}

// Test seam: builds a trampoline for any target into a caller-owned page, so the
// self-test can prove an unreadable entry refuses with stage 67 instead of
// taking the process down.  Nothing in the live route calls this.
// Export names are the loudest string in a mapped image: a loader can read them
// from the export directory without executing a byte.  Four neutral names, no
// product word anywhere.
extern "C" __declspec(dllexport) int WINAPI MsDxProbeTrampoline(
   void *target, void *page, unsigned long size, unsigned long *stage)
{
   unsigned char *savedCursor = gTrampolineCursor;
   std::size_t savedRemaining = gTrampolineRemaining;
   gTrampolineCursor = static_cast<unsigned char *>(page);
   gTrampolineRemaining = static_cast<std::size_t>(size);
   void *built = build_call_trampoline(static_cast<unsigned char *>(target));
   if (stage != nullptr) *stage = gStage != nullptr ? *gStage : 0;
   gTrampolineCursor = savedCursor;
   gTrampolineRemaining = savedRemaining;
   return built != nullptr ? 1 : 0;
}

bool ensure_surface(const D3D11_TEXTURE2D_DESC &source)
{
   if (gDevice == nullptr) return false;
   const bool usable = gShared != nullptr && gSharedDevice == gDevice
      && gSharedDescription.Width == source.Width && gSharedDescription.Height == source.Height
      && gSharedDescription.Format == DXGI_FORMAT_R32_FLOAT
      && (gSharedDescription.BindFlags & D3D11_BIND_SHADER_RESOURCE) != 0;
   if (usable) return true;

   if (gShared != nullptr) {
      gShared->Release();
      gShared = nullptr;
      gSharedDevice = nullptr;
      gHandle = 0;
   }
   D3D11_TEXTURE2D_DESC description = source;
   description.Usage = D3D11_USAGE_DEFAULT;
   // BindFlags=0 made the surface openable but not viewable: the overlay's
   // OpenSharedResource succeeded, then CreateShaderResourceView on it failed and
   // every frame came back "rejected".  A shared surface the consumer has to
   // sample must be created with SHADER_RESOURCE set, not zero.
   description.BindFlags = D3D11_BIND_SHADER_RESOURCE;
   description.CPUAccessFlags = 0;
   // Legacy shared handle: the overlay's adopt path opens this with
   // OpenSharedResource on its own device.
   description.MiscFlags = D3D11_RESOURCE_MISC_SHARED;
   description.ArraySize = 1;
   description.MipLevels = 1;
   // One shape for every publisher: R32_FLOAT, one sample.  The client's depth
   // may be D32_FLOAT_S8X24 or multisampled, and neither can be shared as-is;
   // a copy into this surface is format-compatible (same R32 typeless group)
   // and the multisampled case resolves instead of copying.
   description.Format = DXGI_FORMAT_R32_FLOAT;
   description.SampleDesc.Count = 1;
   description.SampleDesc.Quality = 0;
   ID3D11Texture2D *created = nullptr;
   if (FAILED(gDevice->CreateTexture2D(&description, nullptr, &created)) || created == nullptr) return false;
   IDXGIResource *resource = nullptr;
   if (FAILED(created->QueryInterface(__uuidof(IDXGIResource),
         reinterpret_cast<void **>(&resource))) || resource == nullptr) {
      created->Release();
      return false;
   }
   HANDLE token = nullptr;
   const HRESULT result = resource->GetSharedHandle(&token);
   resource->Release();
   if (FAILED(result) || token == nullptr) {
      created->Release();
      return false;
   }
   gShared = created;
   gSharedDevice = gDevice;
   gSharedDescription = description;
   gHandle = static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(token));
   return true;
}

// Every pointer below came out of the client, so it is checked before it is used.
// This is the one habit worth taking from the internal build: a wild offset then
// leaves a stage number behind instead of an access violation, and the client
// survives to be asked again.
bool is_readable(const void *address)
{
   if (address == nullptr) return false;
   MEMORY_BASIC_INFORMATION info{};
   if (VirtualQuery(address, &info, sizeof(info)) != sizeof(info)) return false;
   if (info.State != MEM_COMMIT) return false;
   if ((info.Protect & (PAGE_NOACCESS | PAGE_GUARD)) != 0) return false;
   return IsBadReadPtr(address, sizeof(void *)) == FALSE;
}

ID3D11DepthStencilView *captured_view();
static bool safe_sample();
static void advance_relay();
// Declared here because the capture request publishes this entry before the hook
// itself is defined; without it the request carries a stale word and the host
// installs a thunk that points nowhere.
void STDMETHODCALLTYPE hook_set_shader(ID3D11DeviceContext *context, ID3D11PixelShader *shader,
   ID3D11ClassInstance *const *instances, UINT count);

// Counters in the bridge page, written by the detours and read by the host after
// the run.  Without them "the detour never ran" and "it ran without a view" look
// identical from the stage word, which is the only other evidence that survives.
//   0 om33 entries   1 om34 entries   2 clear entries
//   3 views held     4 samples tried  5 samples accepted  6 shader entries
static void relay_count(int index)
{
   if (!gBridge.usable() || gBridge.size <= 0x5E0) return;
   auto *slot = reinterpret_cast<volatile std::uint64_t *>(
      static_cast<std::uintptr_t>(gBridge.base) + 0x5A0
      + static_cast<std::size_t>(index) * 8);
   *slot = *slot + 1;
}

// The pass-order ring. Plain stores into the bridge page the host already owns -
// no allocation, no imports, nothing this image cannot do. A write that would
// leave the page is dropped rather than trusted: a short page is a refused
// order, never a overrun.  The entry is published by the ring's own helper, which
// stores the payload before the sequence word so a half-written entry is
// rejected by the reader rather than logged wrong.
static void record_pass(std::uint32_t kind, std::uint32_t targets, std::uint32_t depth)
{
   if (!gBridge.usable()) return;
   const std::uintptr_t base = static_cast<std::uintptr_t>(gBridge.base);
   if (gBridge.size < pw::bridge::kPassRingOffset + pw::bridge::kPassRingBytes) return;

   auto *header = reinterpret_cast<volatile pw::bridge::PassRingHeader *>(base + pw::bridge::kPassRingOffset);
   const std::uint32_t write = header->write;
   auto *entries = reinterpret_cast<volatile pw::bridge::PassRingEntry *>(
      base + pw::bridge::kPassRingOffset + sizeof(pw::bridge::PassRingHeader));
   volatile pw::bridge::PassRingEntry *entry = &entries[write % pw::bridge::kPassRingCapacity];
   pw::bridge::publish_pass_entry(entry, header, write,
      static_cast<pw::bridge::PassKind>(kind), targets, depth);
}

// Declared before the clear body: that detour is the only patched entry now, so
// it is the one that samples, and the sampler sits further down the file.
bool sample_bound_depth();
static DWORD gLastInlineSample = 0;
static bool gInlineSampling = false;

// ClearDepthStencilView is handed the view this client actually renders depth
// into.  It runs before the depth is written, so the view it holds is the one the
// sampler needs, and holding it costs one reference.
static void STDMETHODCALLTYPE hook_clear_depth_body(ID3D11DeviceContext *context,
   ID3D11DepthStencilView *view, UINT clearFlags, FLOAT depthValue, UINT8 stencil)
{
   const auto original = reinterpret_cast<ClearDepthStencilViewFn>(gOriginalClear);
   if (gShuttingDown != 0) {
      if (original != nullptr) original(context, view, clearFlags, depthValue, stencil);
      return;
   }
   if (gStage != nullptr) *gStage = 108;   // 108: the clear detour is live
   relay_count(2);
   record_pass(static_cast<std::uint32_t>(pw::bridge::PassKind::DepthClear), clearFlags, view != nullptr ? 1U : 0U);
   // The trampoline is the client's own prologue replayed; a bad steal, a
   // relative branch that no longer reaches, or a trampoline page that lost its
   // protection faults on the first call.  Unguarded, that exception walks out of
   // the render thread and ends the session, and the stage left at 108 reads the
   // same as a healthy clear.  Guarded, a fault costs one line in the log and the
   // detour is still entered on the next frame.
   bool returned = false;
   if (original != nullptr) {
      __try {
         original(context, view, clearFlags, depthValue, stencil);
         returned = true;
      } __except (EXCEPTION_EXECUTE_HANDLER) {
         if (gStage != nullptr) *gStage = 118;   // 118: clear trampoline faulted
      }
   }
   if (returned) advance_relay();
   // The copy rides the clear detour on the CLONE route: no code page of the
   // client's is ever patched there, the capture arrives through the context
   // table clone the host installs, and the entry-flip route is what ended
   // every live session that used it (2.2 s after the flip, before the detour
   // was called once - 19:13 and 19:40 GUI runs).  The bench streamed ~2000
   // records through exactly this detour on the clone route.
   // Window mode (bridge 0x3B8) keeps its own gate for the relay route.
   if ((!gRelayGroup && gBodyStage >= 18 && gBodyStage <= 24)
       || (gBridge.usable() && gBridge.size > 0x3B8
          && *reinterpret_cast<volatile std::uint64_t *>(
                static_cast<std::uintptr_t>(gBridge.base) + 0x3B8) != 0)) {
      sample_bound_depth();
   }
   if (view == nullptr || view == captured_view()) return;
   view->AddRef();
   ID3D11DepthStencilView *previous = static_cast<ID3D11DepthStencilView *>(
      InterlockedExchangePointer(reinterpret_cast<void *volatile *>(&gCapturedView), view));
   if (previous != nullptr) previous->Release();
   relay_count(3);
}

// Sampling rides the client's own OMSetRenderTargets, on the thread that owns the
// immediate context.  A second thread copying from that context is the only
// difference between a run that survives and one that takes the client with it,
// and this client has proved the point twice.
// Outer guard over the whole detour.  The replay has its own guard (121), so a
// fault here can only belong to our own capture or sample work - and without
// this wrapper that fault walks out of a render thread and the log's last word
// is whatever breadcrumb was written before it, which reads the same as a
// healthy frame.
void STDMETHODCALLTYPE hook_clear_depth(ID3D11DeviceContext *context,
   ID3D11DepthStencilView *view, UINT clearFlags, FLOAT depthValue, UINT8 stencil)
{
   __try {
      hook_clear_depth_body(context, view, clearFlags, depthValue, stencil);
   } __except (EXCEPTION_EXECUTE_HANDLER) {
      if (gStage != nullptr) *gStage = 124;   // 124: clear detour faulted outside the replay
   }
}

// Captures the depth view the client binds.  The original runs first so the
// render path is untouched; the view is taken after it returns, which is the same
// order the shader hook keeps.
static void STDMETHODCALLTYPE hook_om_set_targets_body(ID3D11DeviceContext *context, UINT count,
   ID3D11RenderTargetView *const *targets, ID3D11DepthStencilView *depth)
{
   if (gShuttingDown != 0) {
      const auto original = reinterpret_cast<OMSetRenderTargetsFn>(gOriginalOMSet);
      if (original != nullptr) original(context, count, targets, depth);
      return;
   }
   // Proof of entry, and the only cheap one available: the request the host reads
   // is published before this slot exists, so a client that dies after "capture
   // live" has no other way to say whether the slot was ever called.
   if (gStage != nullptr) *gStage = 104;   // 104: the OM detour is entered
   // Timestamp of the first entry, so the host can say whether the client's
   // first OM call lands before or after the flip rather than inferring it from
   // a stage word that only exists after the fact.
   {
      static volatile LONG64 firstStamp = 0;
      if (InterlockedCompareExchange64(&firstStamp, 1, 0) == 0) {
         LARGE_INTEGER now{};
         QueryPerformanceCounter(&now);
         InterlockedExchange64(&firstStamp, now.QuadPart);
         if (gBridge.usable() && gBridge.size > 0x738) {
            auto *b = reinterpret_cast<unsigned char *>(
               static_cast<std::uintptr_t>(gBridge.base));
            *reinterpret_cast<volatile std::uint64_t *>(b + 0x730) =
               static_cast<std::uint64_t>(now.QuadPart);
         }
      }
   }
   relay_count(0);
   if (gBridge.usable() && gBridge.size > pw::BridgeMarkerOffset + sizeof(std::uint64_t)) {
      auto *marker = reinterpret_cast<volatile std::uint64_t *>(
         static_cast<std::uintptr_t>(gBridge.base) + pw::BridgeMarkerOffset);
      *marker = *marker + 1;
   }
   // The replayed prologue is the one call this path cannot verify from the
   // outside: the host sees either a returned call or a dead client.  The guard
   // separates a fault inside the replay (121) from a return (105), and 105 is
   // only written when the call actually came back, so a fault is not erased on
   // the way out.
   const auto original = reinterpret_cast<OMSetRenderTargetsFn>(gOriginalOMSet);
   volatile bool replayed = original == nullptr;
   if (original != nullptr) {
      __try {
         original(context, count, targets, depth);
         replayed = true;
      } __except (EXCEPTION_EXECUTE_HANDLER) {
         if (gStage != nullptr) *gStage = 121;   // 121: OM replay faulted
      }
   }
   if (replayed && gStage != nullptr) *gStage = 105;   // 105: the real entry returned
   record_pass(static_cast<std::uint32_t>(pw::bridge::PassKind::RenderTargets), count, depth != nullptr ? 1U : 0U);
   if (gOMNoTrampoline) rearm_om_on_self();
   // No validation and no reference churn on a call that runs thousands of times
   // a frame: this path only ever sees the view the client itself just bound, and
   // the sampler validates it once per frame before touching it.  VirtualQuery
   // and IsBadReadPtr from injected code on a hot path are exactly the calls this
   // client has reacted to before.
   // Null depth is the normal case in this client: it binds its depth target
   // through the clear and calls this slot without one.  The capture is what
   // matters, not the argument, so a null call still samples a view another
   // detour already held.
   const bool nullDepth = depth == nullptr;
   if (nullDepth && gStage != nullptr) *gStage = 106;   // 106: no depth on this call
   advance_relay();
   // Bare-hook switch: the client's own call goes through, the view is not held,
   // nothing is sampled.  The copy is already proven innocent, so this separates
   // the context vptr flip from this hook's own work on the argument.
   if (gBridge.usable() && gBridge.size > 0x3F0) {
      if (*reinterpret_cast<volatile std::uint64_t *>(
             static_cast<std::uintptr_t>(gBridge.base) + 0x3E8) != 0) {
         if (gStage != nullptr) *gStage = 103;
         return;
      }
   }
   if (!nullDepth) {
      // 102: the client bound a depth view and the capture path is about to hold it.
      if (gStage != nullptr) *gStage = 102;
      // An unchanged view still has to sample.  Returning early because the view was
      // already captured is what kept the no-trampoline route publishing nothing:
      // the first call captured the view and every later call left before the copy.
      if (depth != captured_view()) {
         depth->AddRef();
         ID3D11DepthStencilView *previous = static_cast<ID3D11DepthStencilView *>(
            InterlockedExchangePointer(reinterpret_cast<void *volatile *>(&gCapturedView), depth));
         if (previous != nullptr) previous->Release();
         relay_count(3);
      }
   }
   // Modes 23/24 publish from here.  The copy is two calls on a context this
   // thread already owns, the depth it reads is the view the client just bound,
   // and the 16 ms gate keeps it off the client's back at 165 Hz.
   // Host-side switch, delivered in the bridge page because this image cannot
   // read the host's folder.  Set means the slot is installed and sampled
   // nowhere, which separates the copy from the install.
   bool sampleOff = false;
   if (gBridge.usable() && gBridge.size > 0x3D0) {
      sampleOff = *reinterpret_cast<volatile std::uint64_t *>(
         static_cast<std::uintptr_t>(gBridge.base) + 0x3D0) != 0;
   }
   if (!sampleOff && (!nullDepth || gCapturedView != nullptr)
       && gBodyStage >= 23 && gBodyStage <= 24 && !gInlineSampling) {
      const DWORD now = GetTickCount();
      if (gLastInlineSample == 0 || now - gLastInlineSample >= 16) {
         gLastInlineSample = now;
         gInlineSampling = true;
         if (gStage != nullptr) *gStage = 107;   // 107: the copy is about to run
         // The sampler's own verdict is left in place: overwriting it with 108 on
         // the way out is what hid every reason it could refuse.
         relay_count(4);
         if (safe_sample()) relay_count(5);
         gInlineSampling = false;
      }
   }
}

void STDMETHODCALLTYPE hook_om_set_targets(ID3D11DeviceContext *context, UINT count,
   ID3D11RenderTargetView *const *targets, ID3D11DepthStencilView *depth)
{
   __try {
      hook_om_set_targets_body(context, count, targets, depth);
   } __except (EXCEPTION_EXECUTE_HANDLER) {
      if (gStage != nullptr) *gStage = 122;   // 122: OM detour faulted outside the replay
   }
}

// The same capture on the UAV variant: the depth view is the fourth argument and
// an engine that never calls OMSetRenderTargets (33) still binds its depth
// through this one (34).
static void STDMETHODCALLTYPE hook_om_set_targets_uavs_body(ID3D11DeviceContext *context, UINT count,
   ID3D11RenderTargetView *const *targets, ID3D11DepthStencilView *depth, UINT firstUav,
   UINT uavCount, ID3D11UnorderedAccessView *const *uavs, const UINT *counts)
{
   if (gShuttingDown != 0) {
      const auto original = reinterpret_cast<OMSetRenderTargetsAndUAVsFn>(gOriginalOMSetUAV);
      if (original != nullptr)
         original(context, count, targets, depth, firstUav, uavCount, uavs, counts);
      return;
   }
   relay_count(1);
   record_pass(static_cast<std::uint32_t>(pw::bridge::PassKind::RenderTargets), count, depth != nullptr ? 1U : 0U);
   const auto original = reinterpret_cast<OMSetRenderTargetsAndUAVsFn>(gOriginalOMSetUAV);
   // Same guard as the clear detour: this slot is the second relay entry the host
   // patches, and an unhandled fault in its trampoline takes the client with it.
   if (original != nullptr) {
      __try {
         original(context, count, targets, depth, firstUav, uavCount, uavs, counts);
      } __except (EXCEPTION_EXECUTE_HANDLER) {
         if (gStage != nullptr) *gStage = 119;   // 119: OM-UAV trampoline faulted
      }
   }
   if (depth == nullptr || depth == captured_view()) return;
   depth->AddRef();
   ID3D11DepthStencilView *previous = static_cast<ID3D11DepthStencilView *>(
      InterlockedExchangePointer(reinterpret_cast<void *volatile *>(&gCapturedView), depth));
   if (previous != nullptr) previous->Release();
   relay_count(3);
}

void STDMETHODCALLTYPE hook_om_set_targets_uavs(ID3D11DeviceContext *context, UINT count,
   ID3D11RenderTargetView *const *targets, ID3D11DepthStencilView *depth, UINT firstUav,
   UINT uavCount, ID3D11UnorderedAccessView *const *uavs, const UINT *counts)
{
   __try {
      hook_om_set_targets_uavs_body(context, count, targets, depth, firstUav, uavCount,
         uavs, counts);
   } __except (EXCEPTION_EXECUTE_HANDLER) {
      if (gStage != nullptr) *gStage = 123;   // 123: OM-UAV detour faulted outside the replay
   }
}

// A depth format with a 32-bit component.  These are exactly the five values
// the reference accepts: it subtracts 0x13, 1, 0x13 and 1 from the format and
// takes a remaining difference of one, which expands to 19 / 20 / 39 / 40 / 41.
// The subset of 32-bit depth formats that ResolveSubresource can land in
// DXGI_FORMAT_R32_FLOAT: the R32 typeless group.  The packed 64-bit depth formats
// carry a stencil byte and have no 32-bit resolve target.
bool resolves_to_r32(DXGI_FORMAT format)
{
   switch (format) {
   case DXGI_FORMAT_R32_TYPELESS:          // 39
   case DXGI_FORMAT_D32_FLOAT:             // 40
   case DXGI_FORMAT_R32_FLOAT:             // 41
      return true;
   default:
      return false;
   }
}

// ResolveSubresource takes the concrete format, not the typeless one, so a
// typeless depth is resolved as R32_FLOAT while its surface stays typeless.
DXGI_FORMAT resolve_format(DXGI_FORMAT format)
{
   switch (format) {
   case DXGI_FORMAT_R32_TYPELESS:
      return DXGI_FORMAT_R32_FLOAT;
   default:
      return format;
   }
}

bool is_32bit_depth(DXGI_FORMAT format)
{
   switch (format) {
   case DXGI_FORMAT_R32G8X24_TYPELESS:     // 19
   case DXGI_FORMAT_D32_FLOAT_S8X24_UINT:  // 20
   case DXGI_FORMAT_R32_TYPELESS:          // 39
   case DXGI_FORMAT_D32_FLOAT:             // 40
   case DXGI_FORMAT_R32_FLOAT:             // 41
      return true;
   default:
      return false;
   }
}

// The reference's score for one candidate.  Zero means rejected outright.
int depth_score(ID3D11Texture2D *texture, UINT width, UINT height)
{
   D3D11_TEXTURE2D_DESC description{};
   texture->GetDesc(&description);
   if ((description.BindFlags & D3D11_BIND_DEPTH_STENCIL) == 0) return 0;
   if (description.ArraySize != 1) return 0;
   // Render scaling means the depth target need not be the chain's buffer size,
   // and an exact match then rejects every candidate without saying so.
   if (width == 0 || height == 0) return 0;
   const bool sameShape = description.Width == width && description.Height == height;
   if (!sameShape) {
      const bool sameAspect = static_cast<unsigned long long>(description.Width) * height
         == static_cast<unsigned long long>(description.Height) * width;
      if (!sameAspect) return 0;
      if (description.Width * 2 < width || description.Width > width * 2) return 0;
   }
   if (!is_32bit_depth(description.Format)) return 0;
   // Multisampled depth is publishable now: the copy resolves it into the
   // single-sample shared surface instead of being refused.  Single-sampled still
   // wins on score because it is the cheaper copy, and the miss counter below
   // demotes whatever stops publishing either way.
   // Shape match is worth more than sample count: the reference scores a
   // multisampled buffer at 1100 and a single-sample one at 100, but it only ever
   // sees the swapchain's own depth because it looks the surface up by offsets.
   // We see every depth view the client binds, so an exact shape match has to
   // outrank a prettier format bound at some other resolution, or a shadow cascade
   // at 2048x2048 can displace the scene buffer at 1920x1080.
   int score = description.SampleDesc.Count > 1 ? 1000 : 1100;
   if (sameShape) score += 400;
   // ResolveSubresource is only defined inside one typeless group.  R32_FLOAT can
   // come from R32_TYPELESS/D32_FLOAT/R32_FLOAT, but a 64-bit packed depth
   // (R32G8X24_TYPELESS, D32_FLOAT_S8X24_UINT) resolves into no 32-bit target at
   // all.  Those still score, but below every compatible candidate, so a client
   // that binds both publishes the one that can actually be copied.
   return resolves_to_r32(description.Format) ? score : score - 50;
}

// A candidate replaces the selection only by scoring strictly higher, which is
// the `cmp ebx, eax / jle` in the reference.  Re-seeing the current selection
// clears its unused counter rather than re-scoring it.
bool consider_depth_candidate(ID3D11Texture2D *texture)
{
   if (texture == nullptr || gDevice == nullptr || gSwapchain == nullptr) return false;
   std::uint32_t width = gSwapWidth;
   std::uint32_t height = gSwapHeight;
   if (width == 0 || height == 0) {
      DXGI_SWAP_CHAIN_DESC swap{};
      if (FAILED(gSwapchain->GetDesc(&swap))) return false;
      width = swap.BufferDesc.Width;
      height = swap.BufferDesc.Height;
   }
   const int score = depth_score(texture, width, height);
   if (score <= 0) return false;
   // The selection is shared by the sampler timer, the OM detour and the
   // Present thread, which may drop it on a miss; every read and write of it is
   // under the one lock so the pointer and its reference cannot part ways.
   bool accepted = false;
   {
      DepthLock lock;
      if (texture == gSelected) {
         gSelectedMissed = 0;
         accepted = true;
      } else if (score > gSelectedScore) {
         if (gSelected != nullptr) gSelected->Release();
         texture->AddRef();
         gSelected = texture;
         gSelectedScore = score;
         gSelectedMissed = 0;
         accepted = true;
      }
   }
   return accepted;
}

// RAII for the two resources the copy path used to hold by hand: a fault in a
// COM call must not leave the copy flag set, or depth stops.
struct MultithreadLock {
   explicit MultithreadLock(ID3D11Multithread *guard) : guard_(guard)
   {
      if (guard_ != nullptr) guard_->Enter();
   }
   ~MultithreadLock() { if (guard_ != nullptr) guard_->Leave(); }
   MultithreadLock(const MultithreadLock &) = delete;
   MultithreadLock &operator=(const MultithreadLock &) = delete;
private:
   ID3D11Multithread *guard_ = nullptr;
};

struct CopyBusyGuard {
   explicit CopyBusyGuard(std::atomic_flag &busy) : busy_(busy) {}
   ~CopyBusyGuard() { busy_.clear(std::memory_order_release); }
   CopyBusyGuard(const CopyBusyGuard &) = delete;
   CopyBusyGuard &operator=(const CopyBusyGuard &) = delete;
private:
   std::atomic_flag &busy_;
};

bool publish_depth_texture(ID3D11Texture2D *depth)
{
   if (depth == nullptr) return false;
   // One lock for the whole publish: the shared surface, the handle and the
   // record are written under it, so two callbacks (sampler timer, OM detour,
   // Present thread) cannot release and recreate the surface under each other.
   DepthLock publishLock;
   if (gShuttingDown != 0 || gDevice == nullptr) return false;
   D3D11_TEXTURE2D_DESC source{};
   depth->GetDesc(&source);
   // A small target here is a shadow cascade or a mask, not the surface every
   // effect should sample.
   if (gStage != nullptr) *gStage = 91;   // 91: reached the copy path
   if (source.Width < 320 || source.Height < 200) {
      if (gStage != nullptr) *gStage = 20;   // 20: the candidate is too small to be scene depth
      return false;
   }
   if (source.Width > 8192 || source.Height > 8192) {
      if (gStage != nullptr) *gStage = 21;   // 21: the candidate is oversized
      return false;
   }
   if (source.ArraySize != 1) {
      if (gStage != nullptr) *gStage = 22;   // 22: the candidate is an array, not one surface
      return false;
   }
   // A packed 64-bit depth has no R32 resolve target.  Refusing here leaves the
   // selection free to fall to a compatible candidate instead of issuing a call
   // the runtime would reject on a live device.
   if (!resolves_to_r32(source.Format)) {
      if (gStage != nullptr) *gStage = 26;   // 26: depth format cannot resolve to R32
      return false;
   }
   // 92: the shared surface could not be created for this shape.
   if (!ensure_surface(source)) {
      if (gStage != nullptr) *gStage = 92;
      return false;
   }
   // The copy runs on the client's own render thread, inside its PSSetShader or
   // its clear.  A full-frame ResolveSubresource there is the one call in this
   // path that can stall the client's command stream, and a stalled client is
   // what "crashed but stayed open, then timed out" looks like.  Four copies a
   // second is plenty for an overlay and leaves the frame's own work the rest of
   // the time.
   // Lockstep, not a blind rate cap.  The previous build copied at most 4 times a
   // second, which is why a moving scene looked like stills: the depth the overlay
   // showed was up to 250 ms old.  The reference publishes every frame through N
   // slots and only reclaims a slot the overlay has dropped.  We have one slot, so
   // the same idea becomes: copy once per frame edge, and skip only when the
   // previous copy has not finished being issued.  No timer, no stale stills.
   static std::atomic_flag copyBusy = ATOMIC_FLAG_INIT;
   static std::uint64_t lastCopiedFrame = ~0ull;
   const std::uint64_t frameNow = gFrame.load(std::memory_order_relaxed);
   if (frameNow == lastCopiedFrame) {
      if (gStage != nullptr) *gStage = 89;   // 89: same frame edge, nothing new to copy
      return true;
   }
   if (copyBusy.test_and_set(std::memory_order_acquire)) {
      if (gStage != nullptr) *gStage = 89;
      return true;
   }
   // Every exit from here clears the flag, including a fault unwinding out.
   CopyBusyGuard busyGuard(copyBusy);
   lastCopiedFrame = frameNow;
   // Stage 23 was a capture-proof seam: it published the handle and skipped the
   // blit, so the overlay opened a surface that was never written and showed
   // nothing.  The seam has done its job - every run since reported
   // "source=rejected" or nothing at all - so both stages copy now.
   if (gBodyStage == 23 && false) {
      // Capture proof (retired): the surface and its handle exist, the blit does
      // not run.  If the client survives this, capture and publication are both
      // clean and the only thing left untested is CopyResource itself.
      // The overlay opens the shared handle, so the format it is told is the
      // shared surface's, not the client's depth format: every publisher is
      // R32_FLOAT now, whatever the client bound.
      if (gStage != nullptr) *gStage = 23;   // 23: about to publish the handle
      publish_record(gHandle, source.Width, source.Height,
         static_cast<std::uint32_t>(DXGI_FORMAT_R32_FLOAT), gFrame.load(std::memory_order_relaxed));
      if (gStage != nullptr) *gStage = 24;   // 24: the handle is in the bridge
      gSelectedMissed = 0;
      return true;
   }
   if (gStage != nullptr) *gStage = 84;
   // CopyResource demands identical formats; the shared surface is deliberately
   // R32_FLOAT so the overlay only ever opens one shape, and the client's depth
   // is usually D32_FLOAT.  ResolveSubresource is the call that both converts
   // across that pair and collapses a multisampled source in the same step.
   // The legal cross-thread shape: the read-only sampler copies from the
   // private pool's own timer thread, so the context's D3D11 multithread lock
   // is taken for the call and released after - the same protection the runtime
   // applies for any second thread.  A device created single-threaded refuses
   // the interface, and the route reports 144 instead of racing the client's
   // render thread.
   if (gMultithread == nullptr && gContext != nullptr) {
      gContext->QueryInterface(__uuidof(ID3D11Multithread),
         reinterpret_cast<void **>(&gMultithread));
   }
   const bool locked = gMultithread != nullptr;
   {
      MultithreadLock guard(locked ? gMultithread : nullptr);
      if (source.Format != DXGI_FORMAT_R32_FLOAT || source.SampleDesc.Count > 1) {
         gContext->ResolveSubresource(gShared, 0, depth, 0, DXGI_FORMAT_R32_FLOAT);
      } else {
         gContext->CopyResource(gShared, depth);
      }
   }
   if (!locked && gBodyStage >= 18 && gBodyStage <= 24) {
      if (gStage != nullptr) *gStage = 144;   // 144: the device is single-threaded
      return false;
   }
   if (gStage != nullptr) *gStage = 85;
   // The frame number has to advance on every publish, not only on Present.  The
   // entry-patch route installs no Present detour, so gFrame stayed 0 for the whole
   // 18:15 session: real depth went out on the pipe (connected=1, 346 submits,
   // handle 1073757250) and the overlay dropped every packet because
   // header.frame was never greater than the last one it took.
   const std::uint64_t publishedFrame =
      gFrame.fetch_add(1, std::memory_order_relaxed) + 1;
   publish_record(gHandle, source.Width, source.Height,
      static_cast<std::uint32_t>(DXGI_FORMAT_R32_FLOAT), publishedFrame);
   gSelectedMissed = 0;
   return true;
}

#if 0
// ---- frame ring, client side ------------------------------------------------
// MV's direction: the overlay creates the named page and the colour surfaces,
// this side opens them and copies its presented frame into the next slot.  No
// handle of ours crosses a process boundary and no format is agreed after the
// fact; the request names the backbuffer's own shape.
static HANDLE gRingSection = nullptr;
static psring::Record *gRing = nullptr;
static ULONGLONG gRingTried = 0;
static std::uint64_t gRingLayout = 0;
static ID3D11Texture2D *gRingTexture[psring::kSlots]{};
static IDXGIKeyedMutex *gRingMutex[psring::kSlots]{};
static UINT gRingWidth = 0;
static UINT gRingHeight = 0;
static DXGI_FORMAT gRingFormat = DXGI_FORMAT_UNKNOWN;
static UINT gRingSlot = 0;
static std::uint64_t gRingLayoutFailed = 0;
static UINT gRingPendingWidth = 0;
static UINT gRingPendingHeight = 0;
static DXGI_FORMAT gRingPendingFormat = DXGI_FORMAT_UNKNOWN;
static unsigned gRingPendingSightings = 0;
static SRWLOCK gRingLock = SRWLOCK_INIT;
static IDXGISwapChain *gRingClockSource = nullptr;
static IDXGISwapChain1 *gRingClock = nullptr;
static IDXGISwapChain3 *gRingClock3 = nullptr;
static UINT gRingCount = 0;
static std::atomic<bool> gRingPresentReady{false};
static std::atomic<bool> gRingPresentHookSeen{false};

struct ColourRingLock {
   ColourRingLock() { AcquireSRWLockExclusive(&gRingLock); }
   ~ColourRingLock() { ReleaseSRWLockExclusive(&gRingLock); }
   ColourRingLock(const ColourRingLock &) = delete;
   ColourRingLock &operator=(const ColourRingLock &) = delete;
};

struct ColourRingTryLock {
   ColourRingTryLock() : locked_(TryAcquireSRWLockExclusive(&gRingLock) != FALSE) {}
   ~ColourRingTryLock() { if (locked_) ReleaseSRWLockExclusive(&gRingLock); }
   explicit operator bool() const { return locked_; }
   ColourRingTryLock(const ColourRingTryLock &) = delete;
   ColourRingTryLock &operator=(const ColourRingTryLock &) = delete;
private:
   bool locked_ = false;
};

static void close_colour_ring_locked()
{
   for (UINT slot = 0; slot < psring::kSlots; ++slot) {
      if (gRingTexture[slot] != nullptr) {
         gRingTexture[slot]->Release();
         gRingTexture[slot] = nullptr;
      }
      if (gRingMutex[slot] != nullptr) {
         gRingMutex[slot]->Release();
         gRingMutex[slot] = nullptr;
      }
   }
   gRingLayout = 0;
   gRingWidth = 0;
   gRingHeight = 0;
   gRingFormat = DXGI_FORMAT_UNKNOWN;
   gRingSlot = 0;
}

static void shutdown_colour_ring()
{
   ColourRingLock lock;
   // Once this barrier is held, earlier publishers have drained and later
   // hooks return before reopening the page or touching teardown-owned objects.
   gColourRingEnabled.store(false);
   close_colour_ring_locked();
   if (gRingClock != nullptr) {
      gRingClock->Release();
      gRingClock = nullptr;
   }
   if (gRingClock3 != nullptr) {
      gRingClock3->Release();
      gRingClock3 = nullptr;
   }
   gRingClockSource = nullptr;
   gRingCount = 0;
   gRingPresentReady.store(false);
   gRingPresentHookSeen.store(false);
   if (gRing != nullptr) {
      UnmapViewOfFile(gRing);
      gRing = nullptr;
   }
   if (gRingSection != nullptr) {
      CloseHandle(gRingSection);
      gRingSection = nullptr;
   }
   gRingTried = 0;
   gRingLayoutFailed = 0;
   gRingPendingWidth = 0;
   gRingPendingHeight = 0;
   gRingPendingFormat = DXGI_FORMAT_UNKNOWN;
   gRingPendingSightings = 0;
}

static bool publish_present_colour_locked();
static bool colour_ring_due_locked();

static void service_colour_entry(bool publish)
{
   if (!publish || !gColourRingEnabled) return;
   // Present already told us a frame completed.  Consume that one-bit edge
   // without a lock or DXGI call; concurrent presents simply coalesce.
   if (gRingPresentReady.exchange(false, std::memory_order_acquire)) {
      ColourRingTryLock lock;
      if (!lock) {
         gRingPresentReady.store(true, std::memory_order_release);
         return;
      }
      if (!gColourRingEnabled) return;
      if (gRing == nullptr) attach_colour_ring();
      publish_present_colour_locked();
      return;
   }
   // Routes without a Present detour keep the count-based fallback, but only
   // until the existing hook is observed.  The normal route never polls DXGI
   // from an OM bind again.
   if (gRingPresentHookSeen.load(std::memory_order_acquire)) return;
   ColourRingTryLock lock;
   if (!lock || !gColourRingEnabled) return;
   if (gRing == nullptr) attach_colour_ring();
   if (colour_ring_due_locked()) publish_present_colour_locked();
}

static bool attach_colour_ring()
{
   if (gRing != nullptr) return true;
   const ULONGLONG now = GetTickCount64();
   if (now - gRingTried < 500) return false;
   gRingTried = now;
   wchar_t name[64]{};
   psring::section_name(GetCurrentProcessId(), name);
   HANDLE section = OpenFileMappingW(FILE_MAP_ALL_ACCESS, FALSE, name);
   if (section == nullptr) return false;
   auto *view = static_cast<psring::Record *>(
      MapViewOfFile(section, FILE_MAP_ALL_ACCESS, 0, 0, psring::kSectionBytes));
   if (view == nullptr || view->magic != psring::kMagic
      || view->recordVersion != psring::kVersion) {
      if (view != nullptr) UnmapViewOfFile(view);
      CloseHandle(section);
      return false;
   }
   gRingSection = section;
   gRing = view;
   return true;
}

static bool request_colour_ring(UINT width, UINT height, DXGI_FORMAT format)
{
   if (gRing == nullptr || width == 0 || height == 0) return false;
   const std::uint64_t sequence = gRing->requestSequence;
   if ((sequence & 1U) == 0 && sequence != 0
      && gRing->requestWidth == width && gRing->requestHeight == height
      && gRing->requestFormat == static_cast<std::uint64_t>(format)) return true;
   // Odd while writing, even when the host may read the whole request.
   gRing->requestSequence += 1;
   gRing->requestWidth = width;
   gRing->requestHeight = height;
   gRing->requestFormat = static_cast<std::uint64_t>(format);
   gRing->requestVersion += 1;
   gRing->requestSequence += 1;
   return true;
}

static bool open_colour_ring()
{
   if (gRing == nullptr) return false;
   const std::uint64_t sequence = gRing->layoutSequence;
   if ((sequence & 1U) != 0) return false;   // the host is mid-publish
   if (sequence == 0 || sequence == gRingLayout) return gRingLayout != 0;
   const UINT width = static_cast<UINT>(gRing->layoutWidth);
   const UINT height = static_cast<UINT>(gRing->layoutHeight);
   const DXGI_FORMAT format = static_cast<DXGI_FORMAT>(gRing->layoutFormat);
   std::uint64_t handles[psring::kSlots]{};
   for (UINT slot = 0; slot < psring::kSlots; ++slot) handles[slot] = gRing->handle[slot];
   if (gRing->layoutSequence != sequence || gDevice == nullptr) return false;
   // A layout whose handles cannot be opened on this device is not retried
   // every frame; a new layout version is the only thing that may change that.
   if (gRingLayoutFailed == sequence) return false;
   close_colour_ring_locked();
   const std::uint64_t failed = sequence;
   for (UINT slot = 0; slot < psring::kSlots; ++slot) {
      if (handles[slot] == 0) {
         close_colour_ring_locked();
         gRingLayoutFailed = failed;
         return false;
      }
      ID3D11Texture2D *texture = nullptr;
      if (FAILED(gDevice->OpenSharedResource(
            reinterpret_cast<HANDLE>(static_cast<std::uintptr_t>(handles[slot])),
            __uuidof(ID3D11Texture2D), reinterpret_cast<void **>(&texture)))
         || texture == nullptr) {
         close_colour_ring_locked();
         gRingLayoutFailed = failed;
         return false;
      }
      IDXGIKeyedMutex *mutex = nullptr;
      if (FAILED(texture->QueryInterface(__uuidof(IDXGIKeyedMutex),
            reinterpret_cast<void **>(&mutex))) || mutex == nullptr) {
         texture->Release();
         close_colour_ring_locked();
         gRingLayoutFailed = failed;
         return false;
      }
      gRingTexture[slot] = texture;
      gRingMutex[slot] = mutex;
   }
   gRingWidth = width;
   gRingHeight = height;
   gRingFormat = format;
   gRingLayout = sequence;
   return true;
}

static bool publish_colour_texture(ID3D11Texture2D *colour, const D3D11_TEXTURE2D_DESC &source)
{
   if (!gColourRingEnabled || colour == nullptr || gContext == nullptr) return false;
   if (source.Width < 320 || source.Height < 200
      || source.Width > 8192 || source.Height > 8192
      || source.SampleDesc.Count != 1 || source.ArraySize != 1) return false;
   // Only the four shareable 8-bit shapes are a colour source.  A client binds
   // HDR and shadow targets through the same call; those are skipped, not
   // requested, so the page is never rebuilt for a surface that cannot be shared.
   switch (source.Format) {
      case DXGI_FORMAT_B8G8R8A8_UNORM:
      case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
      case DXGI_FORMAT_R8G8B8A8_UNORM:
      case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
         break;
      default:
         return false;
   }
   // A client binds several colour targets a frame; only one is the picture.  A
   // shape change counts after three consecutive sightings, the same rule the
   // depth candidate uses, so a stray target cannot rebuild the ring every frame.
   if (gRingWidth != 0
      && (source.Width != gRingWidth || source.Height != gRingHeight || source.Format != gRingFormat)) {
      if (gRingPendingWidth != source.Width || gRingPendingHeight != source.Height
         || gRingPendingFormat != source.Format) {
         gRingPendingWidth = source.Width;
         gRingPendingHeight = source.Height;
         gRingPendingFormat = source.Format;
         gRingPendingSightings = 0;
      }
      if (++gRingPendingSightings < 3) return false;
   } else {
      gRingPendingSightings = 0;
   }
   if (!request_colour_ring(source.Width, source.Height, source.Format)) return false;
   if (!open_colour_ring()) return false;
   if (source.Width != gRingWidth || source.Height != gRingHeight || source.Format != gRingFormat) return false;
   const UINT slot = gRingSlot;
   gRingSlot = (gRingSlot + 1) % psring::kSlots;
   if (gRingTexture[slot] == nullptr || gRingMutex[slot] == nullptr) return false;
   // Bounded on both sides: a slot the host is still reading is skipped, never
   // waited for, so the client can never be held by the consumer.
   const HRESULT acquired = gRingMutex[slot]->AcquireSync(0, 2);
   if (acquired != S_OK) return false;
   if (gMultithread != nullptr) gMultithread->Enter();
   gContext->CopyResource(gRingTexture[slot], colour);
   if (gMultithread != nullptr) gMultithread->Leave();
   if (FAILED(gRingMutex[slot]->ReleaseSync(0))) return false;
   gRing->publishSequence += 1;
   gRing->publishSlot = slot;
   gRing->publishFrame = gFrame.load(std::memory_order_relaxed);
   gRing->publishMilliseconds = GetTickCount64();
   gRing->publishLayout = gRingLayout;
   gRing->publishSequence += 1;
   return true;
}

// The normal route latches completed frames in the existing Present hook. The
// chain's present count is retained only for routes where that hook is absent;
// the swapchain reference never blocks a resize and owns no backbuffer.

static bool prepare_colour_clock_locked()
{
   if (gSwapchain == nullptr) return false;
   if (gRingClockSource != gSwapchain) {
      if (gRingClock != nullptr) {
         gRingClock->Release();
         gRingClock = nullptr;
      }
      if (gRingClock3 != nullptr) {
         gRingClock3->Release();
         gRingClock3 = nullptr;
      }
      gRingClockSource = gSwapchain;
      gRingCount = 0;
      gSwapchain->QueryInterface(__uuidof(IDXGISwapChain1), reinterpret_cast<void **>(&gRingClock));
      gSwapchain->QueryInterface(__uuidof(IDXGISwapChain3), reinterpret_cast<void **>(&gRingClock3));
   }
   return gRingClock3 != nullptr;
}

static bool colour_ring_due_locked()
{
   if (!prepare_colour_clock_locked()) return false;
   UINT count = 0;
   if (gRingClock == nullptr || FAILED(gRingClock->GetLastPresentCount(&count))) return false;
   if (count == gRingCount) return false;
   gRingCount = count;
   return true;
}

static bool publish_present_colour_locked()
{
   if (!gColourRingEnabled) return false;
   if (gSwapchain == nullptr || gDevice == nullptr || gContext == nullptr) return false;
   if (gRing == nullptr && !attach_colour_ring()) return false;
   if (!prepare_colour_clock_locked()) return false;
   // One heartbeat per completed frame, not one shared-cache-line write per
   // effect pass.  The host only needs to know the hooked route is alive.
   if (gRing != nullptr) gRing->clientEntries += 1;
   const UINT currentIndex = gRingClock3->GetCurrentBackBufferIndex();
   DXGI_SWAP_CHAIN_DESC chain{};
   UINT presentedIndex = 0;
   if (FAILED(gSwapchain->GetDesc(&chain))
      || !psring::presented_buffer_index(chain.SwapEffect, chain.BufferCount,
         currentIndex, presentedIndex)) return false;
   // On the first OM entry after Present, DXGI has advanced to the buffer being
   // rendered next.  The preceding index is the last completed, presented frame.
   ID3D11Texture2D *backbuffer = nullptr;
   if (FAILED(gSwapchain->GetBuffer(presentedIndex, __uuidof(ID3D11Texture2D),
         reinterpret_cast<void **>(&backbuffer))) || backbuffer == nullptr) return false;
   D3D11_TEXTURE2D_DESC source{};
   backbuffer->GetDesc(&source);
   const bool published = publish_colour_texture(backbuffer, source);
   backbuffer->Release();
   return published;
}

#endif

ID3D11DepthStencilView *captured_view()
{
   return static_cast<ID3D11DepthStencilView *>(InterlockedCompareExchangePointer(
      reinterpret_cast<void *volatile *>(&gCapturedView), nullptr, nullptr));
}

// Publishes what the host needs to install the capture slot from outside the
// process.  Nothing here writes to the client: the context, the entry and a flag
// go into the bridge page, and the clone and the slot write are the host's.
// Vectored, not SEH.  A debugger cannot sit on this client at all: with one
// attached the mapper's first remote allocation is refused with error 5, so the
// fault cannot be read out of a debugger and has to be recorded from inside
// before the client's own handler carries the exception away.  The handler only
// writes six words into the bridge page and returns CONTINUE_SEARCH, so every
// handler already in the process still sees the exception in the order it
// expects.  Record layout from 0x760: code, rip, information[0],
// information[1], thread id, count.
static LONG NTAPI fault_watch_handler(EXCEPTION_POINTERS *info)
{
   if (info == nullptr || info->ExceptionRecord == nullptr || info->ContextRecord == nullptr)
      return EXCEPTION_CONTINUE_SEARCH;
   const DWORD code = info->ExceptionRecord->ExceptionCode;
   if (code != EXCEPTION_ACCESS_VIOLATION && code != EXCEPTION_ILLEGAL_INSTRUCTION
       && code != EXCEPTION_PRIV_INSTRUCTION)
      return EXCEPTION_CONTINUE_SEARCH;
   if (!gBridge.usable() || gBridge.size < 0x790) return EXCEPTION_CONTINUE_SEARCH;
   auto *slot = reinterpret_cast<volatile std::uint64_t *>(
      static_cast<std::uintptr_t>(gBridge.base));
   const bool params = info->ExceptionRecord->NumberParameters > 1;
   slot[0x760 / 8] = static_cast<std::uint64_t>(code);
   slot[0x768 / 8] = info->ContextRecord->Rip;
   slot[0x770 / 8] = params ? info->ExceptionRecord->ExceptionInformation[0] : 0;
   slot[0x778 / 8] = params ? info->ExceptionRecord->ExceptionInformation[1] : 0;
   slot[0x780 / 8] = static_cast<std::uint64_t>(GetCurrentThreadId());
   slot[0x788 / 8] = slot[0x788 / 8] + 1;
   // The full register set and the top of the faulting stack, at 0x7A0: the
   // live fault this names executed at 0 with a stack of pool data and no
   // module frame, and a register snapshot is the only caller chain a
   // debugger cannot walk out of a corpse.
   if (gBridge.size >= 0x890) {
      slot[0x7A0 / 8] = info->ContextRecord->Rax;
      slot[0x7A8 / 8] = info->ContextRecord->Rcx;
      slot[0x7B0 / 8] = info->ContextRecord->Rdx;
      slot[0x7B8 / 8] = info->ContextRecord->Rbx;
      slot[0x7C0 / 8] = info->ContextRecord->Rsp;
      slot[0x7C8 / 8] = info->ContextRecord->Rbp;
      slot[0x7D0 / 8] = info->ContextRecord->Rsi;
      slot[0x7D8 / 8] = info->ContextRecord->Rdi;
      slot[0x7E0 / 8] = info->ContextRecord->R12;
      slot[0x7E8 / 8] = info->ContextRecord->R13;
      slot[0x7F0 / 8] = info->ContextRecord->R14;
      slot[0x7F8 / 8] = info->ContextRecord->R15;
      auto *stack = reinterpret_cast<volatile std::uint64_t *>(
         static_cast<std::uintptr_t>(gBridge.base) + 0x800);
      const auto *source = reinterpret_cast<const std::uint64_t *>(
         static_cast<std::uintptr_t>(info->ContextRecord->Rsp));
      for (int word = 0; word < 16; ++word) {
         __try {
            stack[word] = source[word];
         } __except (EXCEPTION_EXECUTE_HANDLER) {
            break;
         }
      }
   }
   return EXCEPTION_CONTINUE_SEARCH;
}

static void arm_fault_watch()
{
   static bool armed = false;
   if (armed) return;
   HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
   AddVectoredHandlerFn add = ntdll != nullptr
      ? reinterpret_cast<AddVectoredHandlerFn>(
           reinterpret_cast<void *>(GetProcAddress(ntdll, "RtlAddVectoredExceptionHandler")))
      : nullptr;
   if (add == nullptr) return;
   armed = add(1, &fault_watch_handler) != nullptr;
}

// â”€â”€ read-only sampler â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€
// The capture's vptr flip is the measured killer on this client, so the depth
// view is found without writing anything: the host walks d3d11's RTTI for the
// D3D11DepthStencilView vtable, scans the target's heaps for objects wearing
// it, and publishes the anchor and candidates into the bridge (0xA00 anchor,
// 0xA08..0xA47 candidates, 0xA50 count, 0xA58 mode).  This timer, on the
// private pool the image created itself, validates each candidate by reading
// its vptr - a plain read, __try-guarded - and only after the vtable matches
// does it call GetDesc, which is metadata and safe.  The copy then runs under
// the context's own multithread lock.
static PTP_TIMER gSamplerTimer = nullptr;
static ID3D11DepthStencilView *gScannedView = nullptr;

// The detour entry is the address a patch has to rewrite to stop the lane. Its
// bytes are hashed once at the first tick and compared every tick: a changed
// entry stops every publish and leaves a stage, without touching the client's
// rendering.
static std::uint64_t detour_hash()
{
   const auto *bytes = reinterpret_cast<const unsigned char *>(
      reinterpret_cast<const void *>(&hook_om_set_targets_uavs_body));
   std::uint64_t hash = 1469598103934665603ULL;
   for (int index = 0; index < 64; ++index) {
      hash ^= bytes[index];
      hash *= 1099511628211ULL;
   }
   return hash;
}

static std::uint64_t gDetourHash = 0;
static bool gDetourPatched = false;

static bool detour_intact()
{
   const std::uint64_t current = detour_hash();
   if (gDetourHash == 0) {
      gDetourHash = current;
      return true;
   }
   if (current != gDetourHash) gDetourPatched = true;
   return !gDetourPatched;
}

static void STDMETHODCALLTYPE sampler_tick_body()
{
   if (gShuttingDown != 0) return;
   if (!detour_intact()) {
      // A patched detour entry: publish nothing further. The consumer falls back
      // to the window rather than accepting depth from a replaced function.
      if (gBridge.usable()) gBridge.base = 0;
      if (gStage != nullptr) *gStage = 146;
      return;
   }
   if (gDevice == nullptr || gContext == nullptr || !gBridge.usable()
       || gBridge.size <= 0xA58) return;
   auto *base = reinterpret_cast<volatile std::uint64_t *>(
      static_cast<std::uintptr_t>(gBridge.base));
   const std::uint64_t anchor = base[0xA00 / 8];
   const std::uint64_t count = base[0xA50 / 8];
   if (anchor == 0 || count == 0) return;
   if (gStage != nullptr) *gStage = 146;

   // The cached view stays valid only while its vtable still matches: the
   // client frees and rebinds views, and a stale pointer is metadata that no
   // longer belongs to us.
   if (gScannedView != nullptr) {
      void *vptr = nullptr;
      __try {
         vptr = *reinterpret_cast<void **>(gScannedView);
      } __except (EXCEPTION_EXECUTE_HANDLER) {
      }
      if (reinterpret_cast<std::uint64_t>(vptr) != anchor) {
         gScannedView->Release();
         gScannedView = nullptr;
      }
   }
   if (gScannedView != nullptr) {
      safe_sample();
      return;
   }
   const std::size_t slots = count > 8 ? 8 : static_cast<std::size_t>(count);
   // A candidate cursor: a freed view still wears its vtable (it lives in
   // d3d11's image), so a match does not prove liveness, and the first
   // GetDesc on a freed object is what took the 20:5x live client down.  On
   // any fault the cursor advances and the dead candidate is struck from the
   // bridge list, so no tick ever revisits it.
   static std::size_t cursor = 0;
   if (cursor >= slots) cursor = 0;
   for (std::size_t step = 0; step < slots; ++step) {
      const std::size_t i = (cursor + step) % slots;
      const std::uint64_t candidate = base[0xA08 / 8 + i];
      if (candidate < 0x10000) continue;
      auto *view = reinterpret_cast<ID3D11DepthStencilView *>(candidate);
      void *vptr = nullptr;
      __try {
         vptr = *reinterpret_cast<void **>(view);
      } __except (EXCEPTION_EXECUTE_HANDLER) {
         base[0xA08 / 8 + i] = 0;   // struck: unreadable, never retried
         continue;
      }
      if (vptr == nullptr || reinterpret_cast<std::uint64_t>(vptr) != anchor) continue;
      // The vtable matches, but a freed view still wears it.  Every virtual call
      // on the candidate sits in one __try, so a dead object costs a strike
      // instead of a fastfail on the client's timer thread.
      if (gStage != nullptr) *gStage = 147;
      ID3D11Texture2D *depth = nullptr;
      bool shaped = false;
      __try {
         D3D11_DEPTH_STENCIL_VIEW_DESC viewDescription{};
         view->GetDesc(&viewDescription);
         // A freed object returns garbage; the desc gates close before any
         // further virtual call so a bad shape costs one read, not a session.
         const bool singleSlice =
            viewDescription.ViewDimension == D3D11_DSV_DIMENSION_TEXTURE2D
            && viewDescription.Texture2D.MipSlice == 0;
         const bool multisampled =
            viewDescription.ViewDimension == D3D11_DSV_DIMENSION_TEXTURE2DMS;
         shaped = singleSlice || multisampled;
         if (shaped) {
            ID3D11Resource *resource = nullptr;
            view->GetResource(&resource);
            if (resource != nullptr) {
               if (FAILED(resource->QueryInterface(__uuidof(ID3D11Texture2D),
                     reinterpret_cast<void **>(&depth)))) {
                  depth = nullptr;
               }
               resource->Release();
            }
         }
      } __except (EXCEPTION_EXECUTE_HANDLER) {
         depth = nullptr;
         shaped = false;
      }
      if (!shaped || depth == nullptr) {
         base[0xA08 / 8 + i] = 0;   // struck: wrong shape or unreadable, never retried
         cursor = i + 1;
         continue;
      }
      if (consider_depth_candidate(depth)) {
         gScannedView = view;
         view->AddRef();   // held until the vtable check drops it
         if (publish_depth_texture(depth)) {
            if (gStage != nullptr) *gStage = 148;   // 148: read-only publish landed
         }
      }
      depth->Release();
      cursor = i + 1;
      break;
   }
}

static void CALLBACK sampler_tick(PTP_CALLBACK_INSTANCE, void *, PTP_TIMER)
{
   __try {
      sampler_tick_body();
   } __except (EXCEPTION_EXECUTE_HANDLER) {
      if (gStage != nullptr) *gStage = 145;   // 145: a sampler tick faulted
   }
}

static void arm_read_only_sampler()
{
   // After End closed the pool, a timer created from the stale environment
   // fires into freed threadpool memory.
   if (gShuttingDown != 0) return;
   if (gSamplerTimer != nullptr) return;
   gSamplerTimer = CreateThreadpoolTimer(&sampler_tick, nullptr, &gPrivateEnv);
   if (gSamplerTimer == nullptr) return;
   FILETIME due{};
   due.dwLowDateTime = 0xFFFFFFFF;
   due.dwHighDateTime = 0xFFFFFFFF;   // -100 ns units: fire on the next tick
   SetThreadpoolTimer(gSamplerTimer, &due, 50, 0);   // every 50 ms, ~20 copies/s
}

void publish_capture_request()
{
   if (!gBridge.usable() || gContext == nullptr) return;
   arm_fault_watch();
   if (gBridge.size <= pw::BridgeCaptureOffset + 6 * sizeof(std::uint64_t)) return;
   void **table = *reinterpret_cast<void ***>(gContext);
   if (table == nullptr) return;
   // Read once, before the host swaps the object's table.  Re-reading after the
   // flip would capture this image's own entry and every call would recurse into
   // itself until the stack was gone.
   if (gOriginalOMSet == nullptr) {
      void *entry = table[kOMSetSlot];
      void *uavEntry = table[kOMSetUAVSlot];
      // Slot 34 is optional: a context that never binds UAVs leaves it null, and
      // requiring it here silently suppressed the whole capture request.
      if (entry == nullptr || entry == reinterpret_cast<void *>(&hook_om_set_targets)) return;
      if (uavEntry == reinterpret_cast<void *>(&hook_om_set_targets_uavs)) uavEntry = nullptr;
      gOriginalOMSet = entry;
      gOriginalOMSetUAV = uavEntry;
   }
   // The host flips the context table, so this image never swaps it and these two
   // originals would stay null - a hooked PSSetShader or ClearDepthStencilView
   // that calls nothing through is a client with no shaders bound and no depth
   // cleared.  Read them from the same pre-flip table the request is built from.
   if (gOriginalSetShader == nullptr) {
      void *entry = table[kSetShaderSlot];
      if (entry != nullptr && entry != reinterpret_cast<void *>(&hook_set_shader))
         gOriginalSetShader = entry;
   }
   if (gOriginalClear == nullptr) {
      void *entry = table[kClearDepthSlot];
      if (entry != nullptr && entry != reinterpret_cast<void *>(&hook_clear_depth))
         gOriginalClear = entry;
   }
   auto *request = reinterpret_cast<volatile std::uint64_t *>(
      static_cast<std::uintptr_t>(gBridge.base) + pw::BridgeCaptureOffset);
   request[0] = static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(gContext));
   request[1] = static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(&hook_om_set_targets));
   request[2] = 1;
   request[3] = static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(&hook_om_set_targets_uavs));
   // Slot 9 as well: the reference external detours PSSetShader, not the OM family,
   // because the shader set happens mid-frame with the depth view actually bound.
   // This client passes nullptr to OMSetRenderTargets nearly every time.
   request[4] = static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(&hook_set_shader));
   // Slot 53: ClearDepthStencilView is handed the depth view as an argument on
   // every frame, even on the frames where the client binds its targets without
   // one.  It is the view source the entry route measured at 1409 calls a run,
   // and it costs no context re-entry to read.
   request[5] = static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(&hook_clear_depth));
}

// Publishes the depth view captured from the client's own OMSetRenderTargets.
// Nothing is asked of the context, so this runs on a frame that is mid-recording
// without disturbing it - which is exactly what the internal build does, and the
// one thing this path was missing.
bool sample_bound_depth()
{
   if (gDevice == nullptr) return false;
   if (gStage != nullptr) *gStage = 82;
   ID3D11DepthStencilView *view = captured_view();
   // Test seam: a host with no capture slot installed asks the context, which is
   // safe there because the query runs on a caller's thread and not inside the
   // client's Present.  An external run (18..24) never reaches this - that query
   // is the call that took the client down.
   ID3D11DepthStencilView *queried = nullptr;
   if (view == nullptr && gBodyStage < 18 && gContext != nullptr) {
      ID3D11RenderTargetView *color = nullptr;
      gContext->OMGetRenderTargets(1, &color, &queried);
      if (color != nullptr) color->Release();
      view = queried;
   }
   // 86: nothing depth-shaped has been bound since the capture slot went in.
   if (view == nullptr) {
      if (gStage != nullptr) *gStage = 86;
      return false;
   }
   // No VirtualQuery and no IsBadReadPtr here.  This runs sixty times a second
   // from injected code, and the client's reaction to those two calls is the
   // reason the sampler moved onto its own OM call in the first place.  The view
   // comes from the client's own argument, and safe_sample wraps the whole path
   // in an __try, so a wild pointer leaves stage 78 instead of faulting out.
   if (gStage != nullptr) *gStage = 83;

   bool published = false;
   D3D11_DEPTH_STENCIL_VIEW_DESC viewDescription{};
   view->GetDesc(&viewDescription);
   if (gStage != nullptr) *gStage = 84;   // 84: the bound view reported its desc
   // Multisampled depth cannot be copied into a single-sample shared surface,
   // and a non-zero mip slice is not the surface an effect would want.
   const bool singleSlice = viewDescription.ViewDimension == D3D11_DSV_DIMENSION_TEXTURE2D
      && viewDescription.Texture2D.MipSlice == 0;
   // A multisampled view is a first-class publisher now: the copy resolves it
   // into the single-sample shared surface instead of being refused.
   const bool multisampled = viewDescription.ViewDimension == D3D11_DSV_DIMENSION_TEXTURE2DMS;
   if (singleSlice || multisampled) {
      ID3D11Resource *resource = nullptr;
      view->GetResource(&resource);
      if (resource != nullptr) {
         ID3D11Texture2D *depth = nullptr;
         if (SUCCEEDED(resource->QueryInterface(__uuidof(ID3D11Texture2D),
               reinterpret_cast<void **>(&depth))) && depth != nullptr) {
            consider_depth_candidate(depth);
            // 87 and 88 separate the two reasons the copy never happens: nothing
            // scored (87) versus the copy itself refusing (88).  Without these the
            // no-trampoline route reported only 102 -> 108 and looked identical to
            // a route that published.
            if (gSelected == nullptr) {
               if (gStage != nullptr) *gStage = 87;   // 87: no candidate scored
            } else {
               if (gStage != nullptr) *gStage = 85;   // 85: a candidate was scored
               // The selection can be dropped by the Present thread on a miss,
               // so the copy takes its own reference under the lock and
               // publishes that; reading the bare global was a use-after-free.
               ID3D11Texture2D *selected = nullptr;
               {
                  DepthLock lock;
                  selected = gSelected;
                  if (selected != nullptr) selected->AddRef();
               }
               published = selected != nullptr && publish_depth_texture(selected);
               if (selected != nullptr) selected->Release();
               if (!published && gStage != nullptr) *gStage = 88;   // 88: copy refused
            }
            // 90: a view was bound but no candidate scored - format, size or
            // bind flags refused it, which is what the copy never sees.
            if (!published && gStage != nullptr) *gStage = 90;
            depth->Release();
         }
         resource->Release();
      }
   } else if (gStage != nullptr) {
      *gStage = 87;   // 87: a depth view that is not a single-mip 2D texture
   }
   if (queried != nullptr) queried->Release();
   return published;
}


// MV hooks the deferred context table as well as the immediate one, and logs
// both.  Deferred contexts are created by the client on demand and share one
// vtable inside d3d11, so the page is patched once: slot 9 becomes our shader
// hook for every deferred context the client will ever make.  This is a data
// write into a read-only table page - no code byte changes.
void attach_context(IDXGISwapChain *swap, bool swapTable);
bool attach_swapchain(IDXGISwapChain *swap);
static bool copy_presented_colour(IDXGISwapChain *swap, ID3D11DeviceContext *context,
   ID3D11DepthStencilView *depth, unsigned *outColourSlot, unsigned *outDepthSlot,
   std::uint64_t *outSeen, std::uint64_t outViewport[4]);
static LONG present_colour_count();
static void *presenting_swapchain();
static void record_present_call(IDXGISwapChain *swap);

// A fault while sampling must not take the client with it, and the stage left
// behind names the call that faulted: 82/83 around the render-target read, 84/85
// around the surface copy.
static bool safe_sample()
{
   if (gStage != nullptr) *gStage = 81;
   __try {
      return sample_bound_depth();
   } __except (EXCEPTION_EXECUTE_HANDLER) {
      if (gStage != nullptr) *gStage = 78;
      return false;
   }
}

// â”€â”€ paced producer â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€
// No hook, no code page, no breakpoint: the client's own swapchain counter is
// polled and every increment means a frame just landed.  Depth is sampled on
// that edge, so the record belongs to the frame it names and the cadence is the
// client's, not ours.  A high-resolution waitable timer keeps the poll at 1 ms,
// which is inside one frame even at 240 Hz; each poll costs two COM getters.
static DWORD WINAPI producer_thread(void *param)
{
   auto *chain = static_cast<IDXGISwapChain1 *>(param);
   if (chain == nullptr) return 0;
   UINT lastCount = 0;
   if (FAILED(chain->GetLastPresentCount(&lastCount))) {
      chain->Release();
      return 0;
   }
   LARGE_INTEGER previous{};
   QueryPerformanceCounter(&previous);
   HANDLE timer = CreateWaitableTimerExW(nullptr, nullptr,
      CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
   while (InterlockedCompareExchange(&gProducerStop, 0, 0) == 0
       && gShuttingDown == 0) {
      if (timer != nullptr) {
         LARGE_INTEGER due{};
         due.QuadPart = -10000;   // 1 ms, in 100 ns units
         SetWaitableTimer(timer, &due, 0, nullptr, nullptr, FALSE);
         WaitForSingleObject(timer, 2);
      } else {
         Sleep(1);
      }
      if (InterlockedCompareExchange(&gProducerStop, 0, 0) != 0) break;
      if (gShuttingDown != 0) break;
      UINT count = 0;
      if (FAILED(chain->GetLastPresentCount(&count))) break;
      if (count == lastCount) continue;
      const UINT advanced = count - lastCount;
      lastCount = count;
      LARGE_INTEGER now{};
      QueryPerformanceCounter(&now);
      const std::uint64_t ticks = static_cast<std::uint64_t>(now.QuadPart - previous.QuadPart);
      previous = now;
      if (gQpcFrequency != 0 && advanced != 0) {
         const std::uint64_t perFrame = (ticks / advanced) * 1000000ULL / gQpcFrequency;
         gFramePeriodMicroseconds = perFrame > 0xFFFFFFFFULL
            ? 0xFFFFFFFFU : static_cast<std::uint32_t>(perFrame);
      }
      gFrame.store(static_cast<std::uint64_t>(count), std::memory_order_relaxed);
      // Bisect: 16 follows the clock and publishes a bare record without
      // touching the client's context, which separates "the counter call is the
      // hazard" from "sampling the immediate context from a foreign thread is".
      if (gBodyStage == 16 || gBodyStage == 17)
         publish_record(gHandle, 0, 0, 0, static_cast<std::uint64_t>(count));
      else
         safe_sample();
   }
   if (timer != nullptr) CloseHandle(timer);
   chain->Release();
   return 0;
}

// A thread of ours never starts in this client: CreateThread hands back a live
// handle whose routine never runs (HANDOFF 15 Nov).  A timer-queue callback does
// run, and the producer is clocked by the chain's own present count, so the clock
// is unchanged - only the delivery of the first tick is.
static HANDLE gProducerTimer = nullptr;

static void CALLBACK producer_timer_entry(void *param, BOOLEAN)
{
   producer_thread(param);
}

static bool start_paced_producer(IDXGISwapChain *swap)
{
   if (swap == nullptr) return false;
   IDXGISwapChain1 *chain = nullptr;
   if (FAILED(swap->QueryInterface(__uuidof(IDXGISwapChain1),
         reinterpret_cast<void **>(&chain))) || chain == nullptr) return false;
   // A chain that cannot report its Present count has no clock to follow, so the
   // route refuses rather than publishing at a rate of its own invention.
   UINT probe = 0;
   if (FAILED(chain->GetLastPresentCount(&probe))) {
      chain->Release();
      return false;
   }
   DXGI_SWAP_CHAIN_DESC shape{};
   if (SUCCEEDED(swap->GetDesc(&shape))) {
      gSwapWidth = shape.BufferDesc.Width;
      gSwapHeight = shape.BufferDesc.Height;
   }
   if (gBodyStage != 16) {
      attach_context(swap, false);
      if (gContext == nullptr) {
         chain->Release();
         return false;
      }
   }
   LARGE_INTEGER frequency{};
   QueryPerformanceFrequency(&frequency);
   gQpcFrequency = static_cast<std::uint64_t>(frequency.QuadPart);
   gProducerStop = 0;
   gProducerMode = true;
   gProducerTimer = nullptr;
   if (!CreateTimerQueueTimer(&gProducerTimer, nullptr, producer_timer_entry, chain,
         10, 0, WT_EXECUTEINTIMERTHREAD)) {
      chain->Release();
      gProducerMode = false;
      if (gStage != nullptr) *gStage = 69;   // 69: no timer, no producer
      return false;
   }
   if (gStage != nullptr) *gStage = 75;
   return true;
}

void STDMETHODCALLTYPE hook_set_shader(ID3D11DeviceContext *context, ID3D11PixelShader *shader,
   ID3D11ClassInstance *const *instances, UINT count)
{
   relay_count(6);
   const auto original = reinterpret_cast<SetShaderFn>(gOriginalSetShader);
   if (gShuttingDown != 0) {
      if (original != nullptr) original(context, shader, instances, count);
      return;
   }
   // The replay is the client's own prologue: a fault in it is caught here the
   // same way every other detour catches its replay, instead of walking out of
   // the render thread.
   if (original != nullptr) {
      __try {
         original(context, shader, instances, count);
      } __except (EXCEPTION_EXECUTE_HANDLER) {
         if (gStage != nullptr) *gStage = 125;   // 125: shader replay faulted
      }
   }
   // Foreign-context guard.  The reference hooks the immediate and the deferred
   // context table separately and logs both, because a client that records through
   // a deferred context never dispatches through the immediate one.  We install on
   // the context we resolved, so a call arriving from any other context means one
   // of two things: a deferred context exists (and our table is not the one the
   // client uses), or the object was replaced.  Either way the view we hold is not
   // the view this call binds, so sampling here would publish someone else's
   // depth.  Record it once and pass through; stage 120 is the evidence that the
   // deferred-context theory is right rather than a guess.
   if (gContext != nullptr) {
      void **incoming = *reinterpret_cast<void ***>(context);
      void **ours = *reinterpret_cast<void ***>(gContext);
      if (incoming != ours) {
         static void **reported = nullptr;
         if (reported != incoming) {
            reported = incoming;
            // The stub has no logger of its own: every observation that has to
            // survive the process is a stage word or a bridge counter.  121 says a
            // foreign context reached this hook (120 is already the relocation-park
            // breadcrumb), which is the only thing this guard needs to prove.
            if (gStage != nullptr) *gStage = 121;   // 121: a foreign context called in
            relay_count(7);
         }
         return;
      }
   }

   // The return address is the client's own code, which is the call site the
   // sky-pass cluster is built from.  The high half identifies the address
   // region and the low half the site, so distinctness and the 16 KB window
   // both survive without asking the loader which module this is.
   // Mid-frame there is really a depth view bound.  Re-entering the immediate
   // context here is safe (the fatal case is doing it inside Present), so ask the
   // context for the render targets and sample the depth one on this thread.
   if (gBodyStage >= 23 && gBodyStage <= 24 && !gInlineSampling) {
      static DWORD lastShaderSample = 0;
      const DWORD now = GetTickCount();
      // 4 a second, not 60: a copy on every shader set is the stall the record
      // describes as "crashed but stayed open, then timed out".
      if (lastShaderSample == 0 || now - lastShaderSample >= 250) {
         lastShaderSample = now;
         gInlineSampling = true;
         // No OMGetRenderTargets here, and this is the line that got flipped back
         // on by mistake.  The live bisect settled it: re-entering the immediate
         // context is fatal in the window this hook can be reached from, and
         // asking the context for its render targets is exactly that call.  The
         // view must arrive as an argument - slots 33/34 (OM family) or slot 53
         // (ClearDepthStencilView) - and this hook only consumes what is held.
         relay_count(4);
         if (captured_view() != nullptr) {
            relay_count(3);
            if (safe_sample()) relay_count(5);
         } else {
            relay_count(7);   // 7: shader set with no held view, nothing sampled
         }
         gInlineSampling = false;
      }
   }
   const std::uintptr_t caller = reinterpret_cast<std::uintptr_t>(PS_RETURN_ADDRESS());
   if (caller == 0) return;
   pw::ShaderCallSite site{};
   site.module = caller >> 32;
   site.rva = static_cast<std::uint32_t>(caller);
   site.milliseconds = GetTickCount64();
   if (!gCluster.observe(site)) return;
   safe_sample();
}

// Set when the absolute route published its trampoline image for the host to
// write.  It is a handoff, not a refusal, so the caller must not report it as
// one and must keep the trampoline as the detour's way back.
static bool gRelayHandedOff = false;

static bool install_present_detour(unsigned char *present, void *detour, bool writePatch,
   bool absoluteEntry = false);
static void restore_patched_site();
HRESULT STDMETHODCALLTYPE hook_present(IDXGISwapChain *swap, UINT interval, UINT flags);

// Re-points the detour at whatever the chain will call next.  Only one site is
// patched at a time, so the displaced bytes are restored before the new site is
// written.  Called after the original Present returns: DXGI moves the chain's
// entry during that call, so reading it before would always see the old one.
static void follow_chain_entry(IDXGISwapChain *swap)
{
   // The host owns the table on the external-swap route, so nothing here follows
   // a moved entry: the copy it wrote stays the one the chain calls.
   if (gBodyStage >= 18 && gBodyStage <= 24) return;
   if (swap == nullptr || gTrampolineRemaining < 64) return;
   auto **table = *reinterpret_cast<void ***>(swap);
   void *live = table != nullptr ? table[kPresentSlot] : nullptr;
   if (live == nullptr) return;
   if (gBreakpointEntry != nullptr) {
      // Nothing of the client's is patched on this route, so the only thing to
      // follow is the entry itself: a new function means a new trampoline and a
      // new arm, and an unchanged one costs nothing.
      if (live == gBreakpointEntry) return;
      install_present_detour(reinterpret_cast<unsigned char *>(live),
         reinterpret_cast<void *>(&hook_present), false);
      return;
   }
   if (live == gPatchedSite) return;
   if (live == reinterpret_cast<void *>(gOriginalPresent)) return;
   restore_patched_site();
   install_present_detour(reinterpret_cast<unsigned char *>(live),
      reinterpret_cast<void *>(&hook_present), true);
}

HRESULT STDMETHODCALLTYPE hook_present(IDXGISwapChain *swap, UINT interval, UINT flags)
{
   const auto forward = reinterpret_cast<PresentFn>(gOriginalPresent);
   if (gShuttingDown != 0)
      return forward != nullptr ? forward(swap, interval, flags) : DXGI_ERROR_INVALID_CALL;
   // Liveness, before any work: a plain store into the bridge page, so the host
   // can tell "the detour never ran" from "it ran and there was no depth to
   // copy".  A reader that sees the counter move has proof of entry.
   if (gBridge.usable() && gBridge.size > pw::BridgeMarkerOffset + sizeof(std::uint64_t)) {
      auto *marker = reinterpret_cast<volatile std::uint64_t *>(
         static_cast<std::uintptr_t>(gBridge.base) + pw::BridgeMarkerOffset);
      *marker = *marker + 1;
   }
   // Mode 21: does a single harmless D3D11 call from inside the detour kill the
   // client, or is it only the sampler's work?  GetDesc touches the chain, takes
   // no reference, allocates nothing and copies nothing, so a death at 93/94/95
   // means every in-detour D3D11 call is fatal and the sampler has to move off
   // this thread entirely.  93 = about to call, 94 = returned, 95 = faulted.
   if (gBodyStage == 21 && swap != nullptr) {
      DXGI_SWAP_CHAIN_DESC probe{};
      if (gStage != nullptr) *gStage = 93;
      __try {
         swap->GetDesc(&probe);
         if (gStage != nullptr) *gStage = 94;
      } __except (EXCEPTION_EXECUTE_HANDLER) {
         if (gStage != nullptr) *gStage = 95;
      }
   }
   // 100 marks entry into the detour and 101 marks the hand-off to the real
   // Present.  A death whose last stage is 100 died inside our own frame work; a
   // death whose last stage is 101 died after the frame was the client's again,
   // which names the culprit without another guessing round.
   if (gStage != nullptr) *gStage = 100;
   // Present is the frame boundary, so the published frame number always lands
   // on a frame the overlay can order against its own.
   gFrame.fetch_add(1, std::memory_order_relaxed);
   const bool heartbeatOnly = gBodyStage == 1;
   if (heartbeatOnly)
      publish_record(gHandle, 0, 0, 0, gFrame.load(std::memory_order_relaxed));
   // Bisect: prove the patch is re-entered every frame without the trampoline in
   // the way.  If frames climb here, the detour is fine and the original-call
   // path is what wedges.
   if (gBodyStage == 2) return S_OK;
   // The reference re-picks a choice that stops being usable.  Here the only way
   // a selected surface goes unused is that it is multisampled, which this copy
   // path cannot take, so five missed publishes drop it and the next candidate
   // with a lower score is allowed to win.
   drop_selected_on_miss();
   // The context table swap only exists to feed the sky-cluster trigger, which
   // needs the shader bound at draw time.  The per-frame path samples the render
   // targets bound here instead, so when that path is on the client's context
   // table is left untouched: a live client died within 400 ms of stage 5, and
   // this was the second table swap performed on the very first Present.
   if (!heartbeatOnly) {
      // The context lookup is a one-time cost: repeating it every frame puts a
      // second table operation on the very first Present, and that is what took
      // a live client down at stage 5.  The sample itself is fault-guarded, so a
      // bad pointer in the client's own state leaves a stage breadcrumb instead
      // of taking the process with it.
      static bool contextAttached = false;
      if (!contextAttached) {
         __try {
            attach_context(swap, false);
            contextAttached = true;
         } __except (EXCEPTION_EXECUTE_HANDLER) {
            if (gStage != nullptr) *gStage = 79;
         }
      }
      // The external route never writes the client's table, so the capture slot
      // is installed by the host from the page below.  Publishing it is a plain
      // store and costs nothing when the host has already armed the slot.
      if (gBodyStage >= 18 && gBodyStage <= 24) {
         publish_capture_request();
         // 23 and 24 exist to sample, so they do not need the flag.  On 18..22
         // the sampler stays a host decision, exactly as it was measured.
         // 23/24 sample from hook_om_set_targets, on the client's own OM call.
         // Sampling here as well means two copies in one frame and, worse, this
         // copy runs inside Present - the exact place a copy has killed this
         // client every time it was tried here.
         if (gBodyStage < 23 && gSampleOnPresent) safe_sample();
      } else if (gSampleOnPresent) {
         safe_sample();
      }
   }
   // Mode 22: the one context call the sampler makes before it dies, isolated.
   // No references are taken and nothing is released, so a death at 96/97 means
   // OMGetRenderTargets itself is what the client objects to, and the depth view
   // has to be captured from an argument instead of asked of the context.
   if (gBodyStage == 22 && gContext != nullptr) {
      if (gStage != nullptr) *gStage = 96;
      __try {
         gContext->OMGetRenderTargets(0, nullptr, nullptr);
         if (gStage != nullptr) *gStage = 97;
      } __except (EXCEPTION_EXECUTE_HANDLER) {
         if (gStage != nullptr) *gStage = 98;
      }
   }
   if (gStage != nullptr) *gStage = 101;
   const auto original = reinterpret_cast<PresentFn>(gOriginalPresent);
   const HRESULT presented = original != nullptr ? original(swap, interval, flags)
      : DXGI_ERROR_INVALID_CALL;
   follow_chain_entry(swap);
   return presented;
}

// â”€â”€ inline detour â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€
// The reference's route: patch Present itself, keep the displaced instructions
// in a trampoline beside the target, and write nothing of the client's objects.
// A twelve-byte `mov rax, detour; jmp rax` is used instead of a rel32 jump so
// the trampoline page only has to be near the target for the call-back, not for
// the patch itself.
constexpr std::size_t kPresentPatchBytes = 12;

static void emit_absolute_jump(unsigned char *at, const void *target)
{
   at[0] = 0x48;
   at[1] = 0xB8;
   std::memcpy(at + 2, &target, sizeof(target));
   at[10] = 0xFF;
   at[11] = 0xE0;
}

// Makes a page of the client's own image writable and puts it back.  A guarded
// client ends the process on the first VirtualProtect made from injected code
// (measured: stage 48, exit 0xc0000005, no byte written), so the mapper delivers
// NtProtectVirtualMemory as a raw syscall stub and that is the only way a page
// changes here.  No stub, no write: a refusal with a stage, never the fatal call.
struct PageAccess {
   void *base = nullptr;
   std::size_t size = 0;
   unsigned long oldProtect = 0;
   bool changed = false;
};

static PageAccess make_writable(void *address, std::size_t size,
   unsigned long protection = PAGE_EXECUTE_READWRITE)
{
   PageAccess access;
   access.base = address;
   access.size = size;
   if (gNtProtect == nullptr) {
      if (gStage != nullptr) *gStage = 138;   // 138: no syscall stub, page refused
      return access;
   }
   ULONG old = 0;
   if (gNtProtect(reinterpret_cast<HANDLE>(-1), &access.base, &access.size,
          protection, &old) == 0) {
      access.oldProtect = old;
      access.changed = true;
   }
   return access;
}

// Promotes a page that has been filled with copied instructions to executable.
// The mapper used to hand over a page that was read-write-execute from the start,
// and a fresh RWX allocation inside a guarded client is exactly the shape a guard
// looks for.  The page is now written while it is only writable, and made
// executable here, once, immediately before the entry jump lands.
static bool make_executable(void *address, std::size_t size)
{
   if (address == nullptr || size == 0) return false;
   const std::uintptr_t base =
      reinterpret_cast<std::uintptr_t>(address) & ~static_cast<std::uintptr_t>(0xFFF);
   std::size_t span = size + (reinterpret_cast<std::uintptr_t>(address) - base);
   // Already executable (the self-test host hands over an RWX page): there is
   // nothing to change, so no protection call is made at all.
   MEMORY_BASIC_INFORMATION info{};
   if (VirtualQuery(address, &info, sizeof(info)) != 0
       && (info.Protect & (PAGE_EXECUTE | PAGE_EXECUTE_READ
             | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY)) != 0) {
      return true;
   }
   if (gNtProtect == nullptr) {
      if (gStage != nullptr) *gStage = 138;   // 138: no syscall stub, page refused
      return false;
   }
   void *region = reinterpret_cast<void *>(base);
   std::size_t regionSize = span;
   ULONG old = 0;
   return gNtProtect(reinterpret_cast<HANDLE>(-1), &region, &regionSize,
             PAGE_EXECUTE_READ, &old) == 0;
}

static void restore_page(PageAccess &access)
{
   if (!access.changed || gNtProtect == nullptr) return;
   void *base = access.base;
   std::size_t size = access.size;
   ULONG restored = 0;
   gNtProtect(reinterpret_cast<HANDLE>(-1), &base, &size, access.oldProtect, &restored);
}

#pragma code_seg(push, ".text2")
// Copies Present's prologue into the trampoline, fixes up RIP-relative
// operands for the new address, then patches the target.
static bool install_present_detour(unsigned char *present, void *detour, bool writePatch,
   bool absoluteEntry)
{
   unsigned char *trampoline = gTrampolineCursor;
   // Every refusal below records why.  The stage word is the only channel the
   // host has, and a bare stage 7 at the end used to erase the breadcrumb.
   if (present == nullptr || trampoline == nullptr || detour == nullptr) {
      if (gStage != nullptr) *gStage = 51;
      return false;
   }
   if (gTrampolineRemaining < 64) {
      if (gStage != nullptr) *gStage = 52;
      return false;
   }

   // The relative form needs five bytes; the absolute form (48 B8 <imm64> FF E0)
   // needs twelve, and stealing fewer would leave the tail of a real instruction
   // under the jump.
   const std::size_t entryJump = absoluteEntry ? 12 : 5;
   // Read the entry once into a private buffer and decode from that: decoding
   // the client's code in place faults with no handler if the table slot is not
   // what it claims.
   unsigned char head[32]{};
   __try {
      std::memcpy(head, present, sizeof(head));
   } __except (EXCEPTION_EXECUTE_HANDLER) {
      if (gStage != nullptr) *gStage = 116;   // 116: the entry itself is unreadable
      return false;
   }
   std::size_t stolen = 0;
   while (stolen < entryJump) {
      hde64s decoded{};
      const unsigned length = hde64_disasm(head + stolen, &decoded);
      if (length == 0 || (decoded.flags & F_ERROR) != 0) {
         if (gStage != nullptr) *gStage = 53;
         return false;
      }
      stolen += length;
   }
   if (gStage != nullptr) *gStage = 47;
   if (stolen > 30 || stolen + (absoluteEntry ? 48 : 32) > gTrampolineRemaining) {
      if (gStage != nullptr) *gStage = 54;
      return false;
   }

   // The trampoline was committed PAGE_EXECUTE_READWRITE by the mapper and never
   // leaves our hands, so nothing has to be changed before writing into it.  The
   // protect that used to sit here is what ended the client: the guard killed the
   // process on the call itself, at stage 48, before a byte landed.
   if (gStage != nullptr) *gStage = 48;
   if (gStage != nullptr) *gStage = 110;   // 110: about to read the entry bytes
   // The saved copy exists only for restore_patched_site, and the OM branch nulls
   // gPatchedSite before it returns, so a depth stub patching the OM entry never
   // restores anything.  Skipping it on this route keeps the patch path from
   // writing into the mapped image's own .data at the instant the client is being
   // patched, which is the last write stage 110 can still be blamed for.
   if (!absoluteEntry) {
      __try {
         std::memcpy(gSavedBytes, present, stolen);
      } __except (EXCEPTION_EXECUTE_HANDLER) {
         if (gStage != nullptr) *gStage = 116;
         return false;
      }
      gSavedLength = stolen;
   }
   if (gStage != nullptr) *gStage = 111;   // 111: entry bytes saved (rel32 route)

   // Bisect switch over the trampoline copy itself.  bridge+0x3B0 is raised by
   // prismshade-om-stop-before-copy.flag.  Everything before this point runs; the
   // copy, the relocation, the promote and the entry flip do not.  A survivor here
   // names the copy as the kill, and a death here puts it earlier.
   if (gBridge.usable() && gBridge.size > 0x3B8
       && *reinterpret_cast<volatile std::uint64_t *>(
             static_cast<std::uintptr_t>(gBridge.base) + 0x3B0) != 0) {
      if (gStage != nullptr) *gStage = 117;   // 117: parked before the copy
      return false;
   }
   // The absolute route builds nothing here.  The client reports the entry it
   // resolved and the shape of that prologue; the host - which writes into this
   // process from outside and is allowed to - assembles the trampoline, writes
   // it, promotes it and flips the entry.  Every live run that reached the copy
   // and relocate step died with the entry never patched, and the run parked
   // immediately before it stayed up for three seconds, so that work is no
   // longer the client's to do.
   if (absoluteEntry) {
      if (!gBridge.usable() || gBridge.size < pw::BridgeRelayAckOffset + 8) {
         if (gStage != nullptr) *gStage = 122;   // 122: nowhere to report into
         return false;
      }
      auto *base = reinterpret_cast<unsigned char *>(
         static_cast<std::uintptr_t>(gBridge.base));
      auto *record = reinterpret_cast<pw::BridgeRelayImage *>(base + pw::BridgeRelayOffset);
      auto *steps = reinterpret_cast<pw::BridgeRelayStep *>(
         base + pw::BridgeRelayStepsOffset);
      std::uint32_t count = 0;
      bool ok = true;
      __try {
         // Odd while writing, even once the host may read it.
         record->sequence = 1;
         for (std::size_t done = 0; done < stolen;) {
            hde64s decoded{};
            const unsigned length = hde64_disasm(head + done, &decoded);
            if (length == 0 || (decoded.flags & F_ERROR) != 0) {
               if (gStage != nullptr) *gStage = 59;
               ok = false;
               break;
            }
            // A relative branch in the prologue is refused, never rewritten by
            // hand: the host is told nothing and patches nothing.
            if (refuses_relocation(decoded)) {
               if (gStage != nullptr) *gStage = 57;
               ok = false;
               break;
            }
            if (count >= pw::BridgeRelaySteps) {
               if (gStage != nullptr) *gStage = 55;
               ok = false;
               break;
            }
            steps[count].offset = static_cast<std::uint32_t>(done);
            steps[count].length = static_cast<std::uint8_t>(length);
            steps[count].immediateBytes =
               static_cast<std::uint8_t>((decoded.flags & 0x3C) >> 2);
            steps[count].ripRelative = (decoded.modrm & 0xC7) == 0x05 ? 1 : 0;
            steps[count].reserved = 0;
            ++count;
            done += length;
         }
         if (ok) {
            record->trampoline = reinterpret_cast<std::uint64_t>(trampoline);
            record->entry = reinterpret_cast<std::uint64_t>(present);
            record->detour = reinterpret_cast<std::uint64_t>(detour);
            record->bytes = static_cast<std::uint32_t>(stolen);
            record->steps = count;
         }
         record->sequence = ok ? 2 : 0;
      } __except (EXCEPTION_EXECUTE_HANDLER) {
         if (gStage != nullptr) *gStage = 123;   // 123: the report itself faulted
         return false;
      }
      if (!ok) return false;
      gTrampolineCursor += 64;
      gTrampolineRemaining -= 64;
      gPatchedSite = nullptr;
      gOriginalPresent = trampoline;
      gRelayHandedOff = true;
      if (gStage != nullptr) *gStage = 130;   // 130: reported, host builds the patch
      return false;
   }

   // Five-byte route: the trampoline is built here, in the page the mapper
   // committed for it, exactly as before.
   __try {
      std::memcpy(trampoline, head, stolen);
   } __except (EXCEPTION_EXECUTE_HANDLER) {
      // A fault here is a clean refusal: nothing of the client's was touched.
      if (gStage != nullptr) *gStage = 60;
      return false;
   }
   if (gStage != nullptr) *gStage = 120;   // 120: prologue copied out of the entry
   for (std::size_t done = 0; done < stolen;) {
      hde64s decoded{};
      const unsigned length = hde64_disasm(head + done, &decoded);
      if (length == 0 || (decoded.flags & F_ERROR) != 0) {
         if (gStage != nullptr) *gStage = 59;
         return false;
      }
      if ((decoded.modrm & 0xC7) == 0x05) {
         // RIP-relative operand: displacement is measured from the end of the
         // instruction, which moved, so rebase it onto the trampoline copy.
         unsigned char *copy = trampoline + done;
         const std::size_t immediate = (decoded.flags & 0x3C) >> 2;
         auto *displacement = reinterpret_cast<std::int32_t *>(
            copy + length - immediate - 4);
         const std::intptr_t oldNext =
            reinterpret_cast<std::intptr_t>(present + done + length);
         const std::intptr_t newNext = reinterpret_cast<std::intptr_t>(copy + length);
         const std::intptr_t destination = oldNext + *displacement;
         const std::intptr_t rebased = destination - newNext;
         if (rebased < INT32_MIN || rebased > INT32_MAX) {
            if (gStage != nullptr) *gStage = 56;
            return false;
         }
         *displacement = static_cast<std::int32_t>(rebased);
      } else if (refuses_relocation(decoded)) {
         // A relative branch inside the prologue is not rewritten by hand: the
         // route refuses rather than patching something it cannot prove.
         if (gStage != nullptr) *gStage = 57;
         return false;
      }
      done += length;
   }
   if (gStage != nullptr) *gStage = 112;   // 112: prologue decoded and relocated
   emit_absolute_jump(trampoline + stolen, present + stolen);
   // The detour lives in the mapped image, far outside a rel32 of Present, so a
   // relay inside this page takes the jump.  Thirty-two bytes in leaves room
   // for the relocated prologue and its jump back.
   unsigned char *relay = trampoline + 32;
   emit_absolute_jump(relay, detour);
   if (gStage != nullptr) *gStage = 113;   // 113: relay emitted

   // Every trampoline byte is in place - the displaced prologue, the jump back,
   // and the relay when the five-byte form uses one.  The page was handed over
   // writable but not executable, so it becomes executable exactly here, after
   // the last write into it and before the entry is touched.
   {
      const std::size_t trampolineBytes = stolen + 32;
      if (!make_executable(trampoline, trampolineBytes)) {
         if (gStage != nullptr) *gStage = 119;   // 119: page would not execute
         return false;
      }
   }
   // The five-byte form reaches its relay through a signed 32-bit displacement, so
   // it only works when the trampoline sits within rel32 of the entry.  The
   // absolute form carries a full 64-bit target and has no such limit - which is
   // what lets the OM entry be patched from the mapper's page instead of asking a
   // guarded client for a private one.  That allocation is what ended the last live
   // run, at peak stage 81, before the write was ever attempted.
   std::intptr_t delta = 0;
   if (!absoluteEntry) {
      delta = reinterpret_cast<std::intptr_t>(relay)
         - reinterpret_cast<std::intptr_t>(present + 5);
      if (delta < INT32_MIN || delta > INT32_MAX) {
         if (gStage != nullptr) *gStage = 58;
         return false;
      }
   }
   // Belt and braces for the swap route: no caller gets to write the client's
   // entry while the host is doing the table flip from outside.
   if (gBodyStage >= 18 && gBodyStage <= 24) {
      if (gStage != nullptr) *gStage = 131;   // 131: inline patch refused (table swap)
      return false;
   }
   if (gStage != nullptr) *gStage = 49;

   // Threads are deliberately not suspended here.  Suspending every thread of a
   // live client parks the render thread inside whatever it held at the time,
   // and the first live run never got past this point because of it (stage peak
   // stayed at 1 for the whole thirty-second entry window).  A five-byte jump
   // does not need the freeze: the displacement lands first and the opcode last,
   // so anything the client decodes is either the original instruction or a
   // complete jump.
   if (gBodyStage == 9 && gStage != nullptr) {
      // Dry run: prove the prologue decodes and the relay lands in range without
      // writing a byte of the client's code.
      *gStage = 43;
      return false;
   }
   if (!writePatch) {
      // Hardware-breakpoint route.  Present's prologue stays exactly as it
      // shipped, so the integrity check compares the bytes it saw at load; the
      // trampoline above already holds the displaced instructions, so the detour
      // calls back through it and never re-enters its own breakpoint.
      if (!arm_present_breakpoint(present, detour)) {
         if (gStage != nullptr) *gStage = 70;
         return false;
      }
      gPatchedSite = nullptr;
      gOriginalPresent = trampoline;
      gTrampolineCursor += 64;
      gTrampolineRemaining -= 64;
      if (gStage != nullptr) *gStage = 44;
      return true;
   }
   // The host flips this page before the image is entered, but the target can
   // put its own protection back (and the chain entry the stub patches is a
   // write-copy mapping that the host's flip does not always reach), so the page
   // is flipped here through the delivered syscall.  A refusal leaves the client
   // exactly as it was.
   // Bisect switch over the page flip.  The host raises
   // prismshade-om-stop-before-write.flag, which lands at
   // ::psbridge::kBisectParkBeforeWrite; with it up the patch stops here and
   // refuses, which separates "building the trampoline killed the client" from
   // "flipping or writing their entry did" without touching a byte of theirs.
   if (gBridge.usable() && gBridge.size > ::psbridge::kBisectParkBeforeWrite + 8
       && *reinterpret_cast<volatile std::uint64_t *>(
             static_cast<std::uintptr_t>(gBridge.base)
             + ::psbridge::kBisectParkBeforeWrite) != 0) {
      if (gStage != nullptr) *gStage = 118;   // 118: parked before the flip
      return false;
   }
   if (gStage != nullptr) *gStage = 99;   // 99: trampoline built, flipping now
   // The absolute form writes twelve bytes; protecting five would leave the
   // tail of the jump outside the flipped range.
   PageAccess access = make_writable(present, absoluteEntry ? 12 : 5);
   if (!access.changed) {
      if (gStage != nullptr) *gStage = 63;
      return false;
   }
   if (gStage != nullptr) *gStage = 100;   // 100: page writable, writing jump
   if (gStage != nullptr) *gStage = 41;
   // Both halves of the jump are written under one handler.  The displacement
   // lands first and the opcode last, so a fault mid-way leaves a decodable
   // instruction; a refusal that never lands leaves the client untouched.
   // No FlushInstructionCache: it is a kernel32 call from injected code, and the
   // x64 instruction cache is coherent with stores from the core that made them.
   // A reader racing this sees the original instruction or a complete jump.
   __try {
      if (absoluteEntry) {
         // mov rax, target; jmp rax.  The eight-byte target lands first and the two
         // openers last, so a thread that decodes mid-write reads the original
         // prologue rather than a half-written jump.
         unsigned char patch[12] = {0x48, 0xB8};
         void *target = detour;
         std::memcpy(patch + 2, &target, sizeof(target));
         patch[10] = 0xFF;
         patch[11] = 0xE0;
         std::memcpy(present + 2, patch + 2, 10);
         std::memcpy(present, patch, 2);
      } else {
         *reinterpret_cast<std::int32_t *>(present + 1) = static_cast<std::int32_t>(delta);
         present[0] = 0xE9;
      }
   }   __except (EXCEPTION_EXECUTE_HANDLER) {
      if (gStage != nullptr) *gStage = 61;
      return false;
   }
   restore_page(access);
   if (gStage != nullptr) *gStage = 42;

   gTrampolineCursor += 64;
   gTrampolineRemaining -= 64;
   gPatchedSite = present;
   gOriginalPresent = trampoline;
   return true;
}

// â”€â”€ the three entry patches, published one at a time â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€
// The host writes and flips one entry per acknowledged record.  Publishing all
// three at once would need three slots and a wider contract; acknowledging one
// before the next is a field the record already has, and the detours that run
// after the first flip are what publish the rest.
static std::uint64_t gRelaySequence = 0;
static int gRelayEntry = 3;

static bool publish_relay_patch(int index)
{
   if (!gRelayGroup || gContext == nullptr || index < 0 || index > 3) return false;
   if (!gBridge.usable() || gBridge.size < pw::BridgeRelayAckOffset + 8) return false;
   if (gTrampolineCursor == nullptr || gTrampolineRemaining < 128) return false;
   void **table = *reinterpret_cast<void ***>(gContext);
   if (table == nullptr) return false;
   const std::size_t slots[4] = {kOMSetSlot, kOMSetUAVSlot, kClearDepthSlot,
      kSetShaderSlot};
   void *detours[4] = {reinterpret_cast<void *>(&hook_om_set_targets),
      reinterpret_cast<void *>(&hook_om_set_targets_uavs),
      reinterpret_cast<void *>(&hook_clear_depth),
      reinterpret_cast<void *>(&hook_set_shader)};
   auto *entry = static_cast<unsigned char *>(table[slots[index]]);
   if (entry == nullptr || entry == detours[index]) return false;
   auto *base = reinterpret_cast<unsigned char *>(static_cast<std::uintptr_t>(gBridge.base));
   auto *record = reinterpret_cast<pw::BridgeRelayImage *>(base + pw::BridgeRelayOffset);
   auto *steps = reinterpret_cast<pw::BridgeRelayStep *>(base + pw::BridgeRelayStepsOffset);
   std::size_t stolen = 0;
   std::uint32_t count = 0;
   // Read the entry once into a private buffer under a guard and decode from
   // that: a table slot that is not what it claims faults on the first read.
   unsigned char head[32]{};
   __try {
      std::memcpy(head, entry, sizeof(head));
   } __except (EXCEPTION_EXECUTE_HANDLER) {
      record->sequence = 0;
      if (gStage != nullptr) *gStage = 116;   // 116: the entry itself is unreadable
      return false;
   }
   // Odd while writing, even once the host may read it.
   record->sequence = gRelaySequence + 1;
   while (stolen < 12) {
      hde64s decoded{};
      const unsigned length = hde64_disasm(head + stolen, &decoded);
      if (length == 0 || (decoded.flags & F_ERROR) != 0) {
         record->sequence = 0;
         if (gStage != nullptr) *gStage = 59;
         return false;
      }
      // A relative branch in the prologue is refused, never rewritten by hand.
      if (refuses_relocation(decoded)) {
         record->sequence = 0;
         if (gStage != nullptr) *gStage = 57;
         return false;
      }
      // Hard 12-byte cap: the jump needs five, and a longer steal displaces
      // instructions a render thread may already be inside.  Refuse a step that
      // would cross the cap rather than swallowing the next instruction whole.
      if (stolen + length > 12) {
         if (stolen >= 5) break;
         record->sequence = 0;
         if (gStage != nullptr) *gStage = 58;
         return false;
      }
      if (count >= pw::BridgeRelaySteps) {
         record->sequence = 0;
         if (gStage != nullptr) *gStage = 55;
         return false;
      }
      steps[count].offset = static_cast<std::uint32_t>(stolen);
      steps[count].length = static_cast<std::uint8_t>(length);
      steps[count].immediateBytes = static_cast<std::uint8_t>((decoded.flags & 0x3C) >> 2);
      steps[count].ripRelative = (decoded.modrm & 0xC7) == 0x05 ? 1 : 0;
      steps[count].reserved = 0;
      ++count;
      stolen += length;
   }
   unsigned char *trampoline = gTrampolineCursor;
   record->trampoline = reinterpret_cast<std::uint64_t>(trampoline);
   record->entry = reinterpret_cast<std::uint64_t>(entry);
   record->detour = reinterpret_cast<std::uint64_t>(detours[index]);
   record->bytes = static_cast<std::uint32_t>(stolen);
   record->steps = count;
   gRelaySequence += 2;
   record->sequence = gRelaySequence;
   gTrampolineCursor += 64;
   gTrampolineRemaining -= 64;
   if (index == 0) gOriginalOMSet = trampoline;
   else if (index == 1) gOriginalOMSetUAV = trampoline;
   else if (index == 2) gOriginalClear = trampoline;
   else gOriginalSetShader = trampoline;
   if (gStage != nullptr) *gStage = 130;   // 130: published, host completes
   return true;
}

// Runs inside a live detour: once the host has acknowledged the last image the
// next entry is published from here.  Nothing is written into the client, only
// the bridge page, and only until all three are handed over.
static void advance_relay()
{
   if (!gRelayGroup || gRelayEntry >= 4) return;
   // Window mode (bridge 0x3B8, set by the mapper when PRISMSHADE_RESTORE_MS is
   // on): one site only.  The clear is the site that carries the depth view and
   // the only one the live client has survived patched at all; the standing
   // two-site shape ended 1.8 s after the second relay landed (19:13 GUI run,
   // rip in a freed d3d11 page).  With the word set the chain stops here and
   // the clear detour runs the copy itself.
   if (gRelayEntry >= 3 && gBridge.usable() && gBridge.size > 0x3B8
       && *reinterpret_cast<volatile std::uint64_t *>(
             static_cast<std::uintptr_t>(gBridge.base) + 0x3B8) != 0) {
      if (gStage != nullptr) *gStage = 135;   // 135: single-site window, chain stops
      return;
   }
   if (!gBridge.usable() || gBridge.size < pw::BridgeRelayAckOffset + 8) return;
   auto *ack = reinterpret_cast<volatile std::uint64_t *>(
      static_cast<std::uintptr_t>(gBridge.base) + pw::BridgeRelayAckOffset);
   if (*ack != gRelaySequence) return;
   const bool published = publish_relay_patch(gRelayEntry);
   ++gRelayEntry;
   if (!published) advance_relay();   // skip a target this image cannot decode
}

// Patches the real OMSetRenderTargets entry and keeps its displaced bytes in the
// mapper's trampoline page - no vtable of the client's is written anywhere.  The
// vptr flip is what killed this client at every stage of the bisect; the entry
// patch is the same trade the Present hook already makes.
// install_present_detour records its trampoline in gOriginalPresent, so the value
// is moved to gOriginalOMSet and Present's own bookkeeping is put back exactly as
// it was.
static void install_om_detour_inner()
{
   // Every early return leaves its own breadcrumb: the stage word is the only
   // evidence that survives a dead client, so "patched nothing" must be
   // distinguishable from "never got here".
   if (gStage != nullptr) *gStage = 73;
   if (gContext == nullptr || gTrampolineCursor == nullptr) return;   // 73
   void **table = *reinterpret_cast<void ***>(gContext);
   if (gStage != nullptr) *gStage = 74;
   if (table == nullptr) return;                                      // 74
   if (gStage != nullptr) *gStage = 68;   // 68: the object is a live table
   void *entry = table[kOMSetSlot];
   if (gStage != nullptr) *gStage = 75;
   (void)0;
   if (entry == nullptr) return;                                      // 75
   if (entry == reinterpret_cast<void *>(&hook_om_set_targets)) return;   // 76
   if (gStage != nullptr) *gStage = 76;
   // Dr1, not a code write.  Present uses Dr0 for exactly this reason and the
   // guard has ended every session that wrote dxgi's text; the trampoline holds
   // the displaced prologue so the hook's call back never re-enters Dr1.
   // No-trampoline route retired 19 Nov: the arm published zero records in every
   // bench and live cell, and the arm itself is the step that killed the live
   // client at stage 62 (HANDOFF).  A stale flag now reads as a refusal, never
   // as an arm that silently does nothing.
   if (gBridge.usable() && gBridge.size > ::psbridge::kBisectNoTrampoline + 8
       && *reinterpret_cast<volatile std::uint64_t *>(
             static_cast<std::uintptr_t>(gBridge.base)
             + ::psbridge::kBisectNoTrampoline) != 0) {
      if (gStage != nullptr) *gStage = 133;   // 133: no breakpoint, route retired
      return;
   }
   // A refused page is a refusal, not a prompt to try the next idea.  Arming
   // after a refusal is what ended the client at stage 62: the page had been
   // refused, a trampoline was built anyway on the second attempt, and the Dr1
   // arm on every thread was the step that killed it.  The builder's number is
   // left standing and nothing is armed.  The no-trampoline arm stays behind its
   // own switch (kBisectNoTrampoline), so it is tested on its own rather than as
   // a fallback.
   // Inline write-patch route: the same trampoline the Present hook builds, with
   // its jump written into the entry's first five bytes.  No debug register is
   // touched anywhere - arming Dr1 on every thread is the step that ended the
   // last client at stage 62, and this is the reference build's own mechanism.
   // Present proved the writer and the page flip on this image; this only points
   // them at the OM entry.
   if (gBridge.usable() && gBridge.size > ::psbridge::kBisectInlineOm + 8
       && *reinterpret_cast<volatile std::uint64_t *>(
             static_cast<std::uintptr_t>(gBridge.base)
             + ::psbridge::kBisectInlineOm) != 0) {
      if (gStage != nullptr) *gStage = 81;   // 81: about to write the entry
      // No private page is requested on this route.  Walking VirtualAlloc outward
      // from the entry is what ended the last live client, at peak stage 81, before
      // a byte was written: a guarded build does not tolerate an allocation sweep
      // from injected code.  The entry takes an absolute jump instead, so the
      // mapper's existing trampoline page is close enough by construction.
      if (gTrampolineCursor == nullptr || gTrampolineRemaining < 128) {
         if (gStage != nullptr) *gStage = 84;   // 84: no page to build on
         return;
      }
      // First of three handoffs: this entry, the UAV variant and the clear.  The
      // client hands a depth view to whichever it uses, and the detour publishes
      // the next entry the moment the host acknowledges the previous image.
      // Clear first, not OM.
      // Slot 33 is called thousands of times a second and taking its entry down
      // mid-frame ends the session every time it has been measured; slot 53 is
      // cold, receives the depth view as an argument, and is the only entry that
      // has ever carried a real view through.  The OM entries are handed over only
      // after the clear image is acknowledged.
      gRelayGroup = true;
      gRelayEntry = 2;
      const bool first = publish_relay_patch(2);
      // Clear first, then the shader set: the clear is the view source and slot 9
      // is where the copy runs, which is the split the reference build uses.  The
      // OM entries (index 0 and 1) are never handed over - slot 33 under a patch
      // ends the session every time it has been measured.
      gRelayEntry = first ? 3 : 4;
      if (!first) return;   // the writer left its stage number standing
      gPatchedSite = nullptr;
      gOriginalPresent = nullptr;
      if (gStage != nullptr) *gStage = 130;   // 130: published, host completes
      return;
   }
   // Safe-point route: the attach and the capture request run before this
   // builder is ever reached, and a context already in hand is the whole arm.
   // Nothing here is built, no page is asked for, so 131/132/133 cannot fire.
   if (gBodyStage >= 18 && gBodyStage <= 24) {
      if (gStage != nullptr) *gStage = 150;   // 150: relay build skipped, context route
      return;
   }
   void *trampoline = build_call_trampoline(static_cast<unsigned char *>(entry));
   if (trampoline == nullptr) return;   // 49..60 already recorded by the builder
   gOriginalOMSet = trampoline;
   if (gStage != nullptr) *gStage = 61;   // trampoline built, nothing armed
   // Build-only switch: proves the trampoline is harmless on its own, so a
   // death after it can only belong to the debug registers.
   if (gBridge.usable() && gBridge.size > 0x370
       && *reinterpret_cast<volatile std::uint64_t *>(
             static_cast<std::uintptr_t>(gBridge.base) + 0x368) != 0) {
      if (gStage != nullptr) *gStage = 65;
      return;
   }
   // Dr1 is off the bench.  Armed on this client, never delivers a trap, and the
   // mass suspend that writes it is fatal on its own (HANDOFF: armed, no trap,
   // dead 115 s).  The relay route above is the only arm this stub performs; a
   // run without kBisectInlineOm is a run that deliberately installs nothing, and
   // it says so with 67 instead of pretending to arm.
   if (gStage != nullptr) *gStage = 67;   // 67: no arm route requested
}

// Fault guard around the whole entry patch.  The previous build died with
// 0xC0000005 while the stage still read 76, so the fault is inside the decode,
// the trampoline copy or the table read - all of it done on our own thread,
// which means it can be caught instead of taking the client down.
static void install_om_detour()
{
   // A cell that has to run without the entry flip asks for it by name: the stub
   // still loads, the presenter still runs, and the only thing missing is the
   // patch itself.
   if (GetEnvironmentVariableW(L"PRISMSHADE_SKIP_OM_DETOUR", nullptr, 0) != 0) {
      if (gStage != nullptr) *gStage = 67;   // 67: entry patch skipped on request
      return;
   }
   __try {
      install_om_detour_inner();
   } __except (EXCEPTION_EXECUTE_HANDLER) {
      if (gStage != nullptr) *gStage = 66;   // 66: fault while installing the entry
   }
}

// Puts the displaced bytes back before another site is patched, so exactly one
// detour is live and "the original" always means the same thing.  The restored
// prologue starts with the original opcode, so a decoder that catches the write
// in progress still reads a valid instruction boundary.
static void restore_patched_site()
{
   if (gPatchedSite == nullptr || gSavedLength == 0) return;
   // The entry page was flipped writable once and restored, so putting the
   // prologue back is another protection change, not a plain memcpy: a bare
   // write into read-only code is an access violation inside the Present
   // detour.  Refuse (and keep the patch recorded) when the page cannot be
   // opened.
   PageAccess access = make_writable(gPatchedSite, gSavedLength);
   if (!access.changed) {
      if (gStage != nullptr) *gStage = 139;   // 139: restore refused, patch left
      return;
   }
   __try {
      std::memcpy(gPatchedSite, gSavedBytes, gSavedLength);
   } __except (EXCEPTION_EXECUTE_HANDLER) {
      if (gStage != nullptr) *gStage = 139;
      restore_page(access);
      return;
   }
   restore_page(access);
   FlushInstructionCache(GetCurrentProcess(), gPatchedSite, gSavedLength);
   gPatchedSite = nullptr;
}

// Writes one detour into the live d3d11 vtable page: one protection change, one
// pointer write, protection back.  The object keeps its own vptr, so nothing the
// client can validate on the heap object changes; only a page of d3d11's
// read-only data, which is private to this process once written.  The change
// goes through the delivered syscall stub like every other one - this is a page
// of the client's module and the write a guard is watching for.  Returns false
// when the page refuses the write, and the caller keeps the copied-table route
// as its fallback.
static bool patch_live_slot(void **table, std::size_t slot, void *hook, void **original)
{
   if (table == nullptr || hook == nullptr) return false;
   void **cell = table + slot;
   if (*cell == hook) return true;   // already ours; the saved original stays valid
   PageAccess access = make_writable(cell, sizeof(void *), PAGE_READWRITE);
   if (!access.changed) return false;
   if (original != nullptr && *original == nullptr) *original = *cell;
   *cell = hook;
   restore_page(access);
   FlushInstructionCache(GetCurrentProcess(), cell, sizeof(void *));
   return true;
}

// ---- minimal slot-33 body --------------------------------------------------
// MV's detour cut to the one thing it does on entry: take the depth view out of
// the fourth argument, count the call, forward.  No sampling, no AddRef, no
// debug register, no thread walk.  The function's own code is never touched -
// only the live table's slot - so forwarding is a call to the pointer that was
// in the slot.  A trampoline replays a stolen prologue; there is no stolen
// prologue here, so the saved pointer is the whole of the forward path.
static volatile LONG gOmRecordCount = 0;
static void *volatile gOmRecordDsv = nullptr;
// The view whose surface is being handed to the overlay, remembered so a later
// bind of the same view publishes even without a matching colour target.
static void *volatile gPublishedView = nullptr;
// Area of the largest frame depth published so far, so a smaller target bound
// later cannot take the handoff away from it.
static std::uint64_t gBestArea = 0;
// The route itself, for the offset puller: the live table, its clear entry and
// the entry the host replaced.  The table is a heap copy, so only the client can
// say which one it calls through.
static void *volatile gOmTable = nullptr;
static void *volatile gOmClear = nullptr;
static void *volatile gOmForward = nullptr;
// kOmClearSlot (53, ClearDepthStencilView) is declared with the other context
// slots at the top of the file and asserted against them there.
static OMSetRenderTargetsAndUAVsFn gOriginalOmRecord = nullptr;
static OMSetRenderTargetsFn gOriginalOmRecordSet = nullptr;

// Host-installed route: the body is reached by a slot the host wrote, so nothing
// in this image has run run_init and gBridge is still zero.  The host seeds these
// three words (bridge base, size, original slot value) before it patches,
// through the exported struct below.  The OM call is the whole route: no
// swapchain object, no Present hook - the same shape depth proved.
struct HostSeed {
   std::uint64_t bridgeBase;
   std::uint64_t bridgeSize;
   std::uint64_t originalOm;     // the slot the host replaced (33 or 34)
   std::uint64_t swapchain;      // the client's live IDXGISwapChain object
   std::uint64_t originalPresent;// its real Present, for the colour detour to forward to
   std::uint64_t originalRsSetViewports; // slot 44, RSSetViewports
   std::uint64_t originalPs;     // slot 9, PSSetShader
};
extern "C" __declspec(dllexport) HostSeed gHostSeed{};

// The scene viewport the client rendered into, recorded from RSSetViewports
// calls (the immediate context cannot be queried from inside the OM hook: that
// crashed the client).  Keyed by the depth view bound at the time, since shadow
// atlases and other passes set their own viewports on their own depth views.
struct ViewportRecord {
   void *dsv = nullptr;
   ID3D11Resource *resource = nullptr;
   std::uint64_t left = 0;
   std::uint64_t top = 0;
   std::uint64_t right = 0;
   std::uint64_t bottom = 0;
};
constexpr unsigned kViewportRecordSlots = 8;
static ViewportRecord gViewportRecords[kViewportRecordSlots];
static unsigned gViewportNextSlot = 0;
// Fast-path for the latest RSSetViewports call.  The depth view pointer is not
// an identity on its own: a graphics-quality switch can free one view and
// allocate the next at the same address, so the bound resource is part of the
// key and forces remember_viewport even when the rect itself is unchanged.
static void *gViewportLastDsv = nullptr;
static ID3D11Resource *gViewportLastResource = nullptr;
static std::uint64_t gViewportLastLeft = 0;
static std::uint64_t gViewportLastTop = 0;
static std::uint64_t gViewportLastRight = 0;
static std::uint64_t gViewportLastBottom = 0;

static ID3D11Resource *depth_view_resource(void *dsv)
{
   if (dsv == nullptr) return nullptr;
   ID3D11Resource *resource = nullptr;
   static_cast<ID3D11DepthStencilView *>(dsv)->GetResource(&resource);
   return resource;
}

static void clear_viewport_record(ViewportRecord &slot)
{
   if (slot.resource != nullptr) slot.resource->Release();
   slot = ViewportRecord{};
}

// Only a viewport set while a depth view is bound belongs to that depth view.
// A depthless render pass (post-processing, UI) sets its own viewport while no
// depth is bound; associating that with the next depth bind overwrote the scene
// viewport with a half-size/thumbnail rect.  The depth resource is stored too:
// a graphics-quality switch can free one depth view and allocate the next at the
// same address, and matching only the pointer would keep the old mode's rect.
static void remember_viewport(void *dsv, std::uint64_t left, std::uint64_t top,
   std::uint64_t right, std::uint64_t bottom)
{
   if (dsv == nullptr || right <= left || bottom <= top) return;
   ID3D11Resource *resource = depth_view_resource(dsv);
   if (resource == nullptr) return;
   for (unsigned i = 0; i < kViewportRecordSlots; ++i) {
      ViewportRecord &slot = gViewportRecords[i];
      if (slot.dsv == dsv && slot.resource == resource) {
         slot.left = left;
         slot.top = top;
         slot.right = right;
         slot.bottom = bottom;
         resource->Release();
         return;
      }
   }
   for (unsigned i = 0; i < kViewportRecordSlots; ++i) {
      ViewportRecord &slot = gViewportRecords[i];
      if (slot.dsv == nullptr || slot.dsv == dsv) {
         clear_viewport_record(slot);
         slot.dsv = dsv;
         slot.resource = resource;
         slot.left = left;
         slot.top = top;
         slot.right = right;
         slot.bottom = bottom;
         return;
      }
   }
   ViewportRecord &slot = gViewportRecords[gViewportNextSlot++ % kViewportRecordSlots];
   clear_viewport_record(slot);
   slot.dsv = dsv;
   slot.resource = resource;
   slot.left = left;
   slot.top = top;
   slot.right = right;
   slot.bottom = bottom;
}

static void scene_viewport_rect(void *depth, std::uint64_t width, std::uint64_t height,
   std::uint64_t rect[4])
{
   rect[0] = 0;
   rect[1] = 0;
   rect[2] = width;
   rect[3] = height;
   if (depth != nullptr && width != 0 && height != 0) {
      ID3D11Resource *resource = depth_view_resource(depth);
      if (resource != nullptr) {
         for (unsigned i = 0; i < kViewportRecordSlots; ++i) {
            const ViewportRecord &slot = gViewportRecords[i];
            if (slot.dsv != depth || slot.resource != resource) continue;
            std::uint64_t left = slot.left > width ? width : slot.left;
            std::uint64_t top = slot.top > height ? height : slot.top;
            std::uint64_t right = slot.right > width ? width : slot.right;
            std::uint64_t bottom = slot.bottom > height ? height : slot.bottom;
            if (right > left && bottom > top) {
               rect[0] = left;
               rect[1] = top;
               rect[2] = right;
               rect[3] = bottom;
            }
            break;
         }
         resource->Release();
      }
   }
}

static void publish_scene_viewport_rect(std::uintptr_t page, const std::uint64_t rect[4])
{
   auto *out = reinterpret_cast<volatile std::uint64_t *>(page + ::psbridge::kSceneViewport);
   out[0] = rect[0];
   out[1] = rect[1];
   out[2] = rect[2];
   out[3] = rect[3];
}

using RsSetViewportsFn = void(STDMETHODCALLTYPE *)(ID3D11DeviceContext *, UINT,
   const D3D11_VIEWPORT *);

extern "C" __declspec(dllexport) void STDMETHODCALLTYPE DxCacheRsSetViewports(
   ID3D11DeviceContext *context, UINT count, const D3D11_VIEWPORT *viewports)
{
   if (count >= 1 && viewports != nullptr) {
      const D3D11_VIEWPORT &v = viewports[0];
      if (v.Width > 0.0f && v.Height > 0.0f) {
         const float leftF = v.TopLeftX > 0.0f ? v.TopLeftX + 0.5f : 0.0f;
         const float topF = v.TopLeftY > 0.0f ? v.TopLeftY + 0.5f : 0.0f;
         const std::uint64_t left = static_cast<std::uint64_t>(leftF);
         const std::uint64_t top = static_cast<std::uint64_t>(topF);
         const std::uint64_t right = left + static_cast<std::uint64_t>(v.Width + 0.5f);
         const std::uint64_t bottom = top + static_cast<std::uint64_t>(v.Height + 0.5f);
         void *bound = *reinterpret_cast<void *volatile *>(&gOmRecordDsv);
         ID3D11Resource *boundResource = depth_view_resource(bound);
         if (bound != nullptr && boundResource != nullptr
             && (bound != gViewportLastDsv || boundResource != gViewportLastResource
                 || left != gViewportLastLeft || top != gViewportLastTop
                 || right != gViewportLastRight || bottom != gViewportLastBottom)) {
            gViewportLastDsv = bound;
            gViewportLastResource = boundResource;
            gViewportLastLeft = left;
            gViewportLastTop = top;
            gViewportLastRight = right;
            gViewportLastBottom = bottom;
            remember_viewport(bound, left, top, right, bottom);
         }
         if (boundResource != nullptr) boundResource->Release();
      }
   }
   const auto original = reinterpret_cast<RsSetViewportsFn>(
      static_cast<std::uintptr_t>(gHostSeed.originalRsSetViewports));
   if (original != nullptr) original(context, count, viewports);
}

static void publish_om_record()
{
   // The host only watches these words to confirm slot 34 is alive; writing
   // five qwords into the shared page on every OM bind was pure render-thread
   // cost.  Publish on pointer changes and every 64th entry for the counter.
   const std::uint64_t count = static_cast<std::uint64_t>(gOmRecordCount);
   const std::uint64_t dsv = static_cast<std::uint64_t>(
      reinterpret_cast<std::uintptr_t>(gOmRecordDsv));
   const std::uint64_t forward = static_cast<std::uint64_t>(
      reinterpret_cast<std::uintptr_t>(gOmForward));
   const std::uint64_t table = static_cast<std::uint64_t>(
      reinterpret_cast<std::uintptr_t>(gOmTable));
   const std::uint64_t clear = static_cast<std::uint64_t>(
      reinterpret_cast<std::uintptr_t>(gOmClear));
   static std::uint64_t lastCount = 0, lastDsv = 0, lastForward = 0,
      lastTable = 0, lastClear = 0;
   if ((count & 63u) != 0 && dsv == lastDsv && forward == lastForward
       && table == lastTable && clear == lastClear) return;
   const std::uint64_t base = gHostSeed.bridgeBase != 0
      ? gHostSeed.bridgeBase : gBridge.base;
   const std::uint64_t size = gHostSeed.bridgeBase != 0
      ? gHostSeed.bridgeSize : gBridge.size;
   if (base == 0 || size <= ::psbridge::kOmClear + 8) return;
   auto *page = reinterpret_cast<unsigned char *>(
      static_cast<std::uintptr_t>(base));
   *reinterpret_cast<volatile std::uint64_t *>(page + ::psbridge::kOmRecordCount) = count;
   *reinterpret_cast<volatile std::uint64_t *>(page + ::psbridge::kOmRecordDsv) = dsv;
   *reinterpret_cast<volatile std::uint64_t *>(page + ::psbridge::kOmOriginal) = forward;
   *reinterpret_cast<volatile std::uint64_t *>(page + ::psbridge::kOmTable) = table;
   *reinterpret_cast<volatile std::uint64_t *>(page + ::psbridge::kOmClear) = clear;
   lastCount = count;
   lastDsv = dsv;
   lastForward = forward;
   lastTable = table;
   lastClear = clear;
   (void)lastCount;
}

// â”€â”€ depth thumbnail â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€
// Proves the recorded view is a live depth target and not just a pointer: every
// 500 ms the body copies it to a staging texture and writes a 32x18 grid of
// depth values into the bridge page, where the host reads them back.  Runs on
// the client's render thread, so the copy is rate-limited and the staging shape
// is cached; the context is the one the call came in on.
static ID3D11Texture2D *gThumbStaging = nullptr;
static UINT gThumbWidth = 0;
static UINT gThumbHeight = 0;
static DXGI_FORMAT gThumbFormat = DXGI_FORMAT_UNKNOWN;
static std::uint64_t gThumbLastTick = 0;
static std::uint64_t gThumbSamples = 0;
static void *volatile gThumbView = nullptr;   // the view the grid came from

// â”€â”€ candidate rating â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€
// The client binds more than one depth view: a 2080x2080 D16 target (a shadow
// atlas) and the frame's own depth both arrive on slot 34.  Each distinct view
// is recorded with its shape and scored against the colour target bound in the
// same call - a view whose shape matches that target is the frame's depth - so
// the thumbnail is taken from the rated one rather than whichever call came
// first.
struct DsvCandidate {
   std::uint64_t view;
   std::uint64_t width;
   std::uint64_t height;
   std::uint64_t format;
   std::uint64_t entries;
   std::uint64_t score;
};

static std::uint64_t dsv_base_size(std::uint64_t *base, std::uint64_t *size)
{
   *base = gHostSeed.bridgeBase != 0 ? gHostSeed.bridgeBase : gBridge.base;
   *size = gHostSeed.bridgeBase != 0 ? gHostSeed.bridgeSize : gBridge.size;
   return *base;
}

static bool texture_shape(ID3D11View *view, std::uint64_t *width, std::uint64_t *height,
   std::uint64_t *format)
{
   if (view == nullptr) return false;
   ID3D11Resource *resource = nullptr;
   view->GetResource(&resource);
   if (resource == nullptr) return false;
   ID3D11Texture2D *texture = nullptr;
   const bool ok = SUCCEEDED(resource->QueryInterface(__uuidof(ID3D11Texture2D),
      reinterpret_cast<void **>(&texture))) && texture != nullptr;
   resource->Release();
   if (!ok) return false;
   D3D11_TEXTURE2D_DESC desc{};
   texture->GetDesc(&desc);
   texture->Release();
   *width = desc.Width;
   *height = desc.Height;
   *format = static_cast<std::uint64_t>(desc.Format);
   return true;
}

// The immediate context calls the OM body for every render-target bind, and the
// frame-depth predicate asks the same depth view and colour target for their
// shape every time.  Each lookup was GetResource + QueryInterface + GetDesc +
// GetDesc on the client's render thread.  Cache the last depth view and target
// view shape; holding a reference pins the view identity so a released address
// cannot be reused behind the cache.
struct ViewShapeCache {
   ID3D11View *view = nullptr;
   std::uint64_t width = 0;
   std::uint64_t height = 0;
   std::uint64_t format = 0;
};
static ViewShapeCache gDepthShapeCache;
static ViewShapeCache gTargetShapeCache;

static bool cached_texture_shape(ID3D11View *view, ViewShapeCache &cache,
   std::uint64_t *width, std::uint64_t *height, std::uint64_t *format)
{
   if (view == nullptr) return false;
   if (cache.view == view) {
      *width = cache.width;
      *height = cache.height;
      *format = cache.format;
      return true;
   }
   std::uint64_t measuredWidth = 0;
   std::uint64_t measuredHeight = 0;
   std::uint64_t measuredFormat = 0;
   if (!texture_shape(view, &measuredWidth, &measuredHeight, &measuredFormat)) return false;
   view->AddRef();
   if (cache.view != nullptr) cache.view->Release();
   cache.view = view;
   cache.width = measuredWidth;
   cache.height = measuredHeight;
   cache.format = measuredFormat;
   *width = measuredWidth;
   *height = measuredHeight;
   *format = measuredFormat;
   return true;
}

static void release_view_shape_caches()
{
   if (gDepthShapeCache.view != nullptr) {
      gDepthShapeCache.view->Release();
      gDepthShapeCache.view = nullptr;
   }
   if (gTargetShapeCache.view != nullptr) {
      gTargetShapeCache.view->Release();
      gTargetShapeCache.view = nullptr;
   }
}

static void *gBestDsv = nullptr;
static std::uint64_t gBestDsvScore = 0;

static void record_dsv(ID3D11DeviceContext *context, ID3D11DepthStencilView *depth,
   UINT count, ID3D11RenderTargetView *const *targets)
{
   (void)context;   // the shape comes off the views, not the context
   if (depth == nullptr) return;
   // The client alternates between a few depth views, but the same view is
   // bound for most of a frame; remember the last one already in the table so
   // the steady bind does not scan the shared table.
   static void *lastKnownDsv = nullptr;
   if (depth == lastKnownDsv) return;
   std::uint64_t base = 0;
   std::uint64_t size = 0;
   if (dsv_base_size(&base, &size) == 0) return;
   if (size < ::psbridge::kDsvTableCount + 8) return;
   const std::uintptr_t page = static_cast<std::uintptr_t>(base);
   auto *table = reinterpret_cast<volatile std::uint64_t *>(page + ::psbridge::kDsvTable);
   auto *used = reinterpret_cast<volatile std::uint64_t *>(
      page + ::psbridge::kDsvTableCount);
   const std::uint64_t view = reinterpret_cast<std::uint64_t>(depth);
   std::uint64_t freeSlot = 8;
   for (std::uint64_t i = 0; i < 8; ++i) {
      const std::uint64_t slot = table[i * 6];
      // Once a view is in the table it stays; the count write on every bind was
      // a shared-page store per render-target call for a diagnostic no reader
      // consumes.  The first sighting records the shape and score.
      if (slot == view) {
         lastKnownDsv = depth;
         return;
      }
      if (slot == 0 && freeSlot == 8) freeSlot = i;
   }
   if (freeSlot == 8) return;
   std::uint64_t width = 0, height = 0, format = 0;
   if (!texture_shape(depth, &width, &height, &format)) return;
   std::uint64_t targetWidth = 0, targetHeight = 0, targetFormat = 0;
   const bool haveTarget = count > 0 && targets != nullptr
      && texture_shape(targets[0], &targetWidth, &targetHeight, &targetFormat);
   std::uint64_t score = 0;
   if (haveTarget && targetWidth == width && targetHeight == height) score += 10;
   if (width != height) score += 2;          // shadow atlases are square
   if (format == DXGI_FORMAT_D32_FLOAT || format == DXGI_FORMAT_R32_TYPELESS) score += 1;
   table[freeSlot * 6 + 0] = view;
   table[freeSlot * 6 + 1] = width;
   table[freeSlot * 6 + 2] = height;
   table[freeSlot * 6 + 3] = format;
   table[freeSlot * 6 + 4] = 1;
   table[freeSlot * 6 + 5] = score;
   *used = *used + 1;
   lastKnownDsv = depth;
   if (score > gBestDsvScore) {
      gBestDsvScore = score;
      gBestDsv = depth;
   }
}

// The table above is filled at first sighting and holds eight views, so a place
// that binds more depth targets than that (shadow cascades, masks) can leave the
// frame's own depth unrecorded - and then `is_best_view` is false on every call
// and nothing is ever published.  The frame's depth is instead the view whose
// shape matches the colour target bound beside it in the same call: that is the
// +10 the table scores, tested live, so no table and no ordering is involved.
static bool is_frame_depth(ID3D11DepthStencilView *depth, UINT count,
   ID3D11RenderTargetView *const *targets)
{
   if (depth == nullptr || count == 0 || targets == nullptr) return false;
   std::uint64_t width = 0, height = 0, format = 0;
   if (!cached_texture_shape(depth, gDepthShapeCache, &width, &height, &format)) return false;
   // A shadow pass binds its own colour target at its own size, so matching the
   // colour target alone accepts a 128x128 cascade - and that is what reached the
   // overlay, which then had no frame depth to show.  The frame's depth is large
   // and non-square; cascades, atlases and masks are small or square.
   if (width < 640 || height < 360) return false;
   if (width == height) return false;
   std::uint64_t targetWidth = 0, targetHeight = 0, targetFormat = 0;
   if (!cached_texture_shape(targets[0], gTargetShapeCache, &targetWidth, &targetHeight, &targetFormat))
      return false;
   return targetWidth == width && targetHeight == height;
}

static bool is_best_view(ID3D11DepthStencilView *depth)
{
   // record_dsv maintains the highest-scoring view as slots are first seen and
   // never rewrites a slot, so the per-bind check is a pointer compare instead
   // of eight remote shared-page reads on the client render thread.
   return depth != nullptr && depth == gBestDsv && gBestDsvScore != 0;
}

static float thumb_read(const std::uint8_t *row, UINT x, DXGI_FORMAT format)
{
   switch (format) {
   case DXGI_FORMAT_R32_TYPELESS:
   case DXGI_FORMAT_D32_FLOAT:
   case DXGI_FORMAT_R32_FLOAT:
      return reinterpret_cast<const float *>(row)[x];
   case DXGI_FORMAT_R32_UINT:
      return static_cast<float>(reinterpret_cast<const std::uint32_t *>(row)[x]);
   case DXGI_FORMAT_R24G8_TYPELESS:
   case DXGI_FORMAT_D24_UNORM_S8_UINT: {
      const std::uint32_t packed = reinterpret_cast<const std::uint32_t *>(row)[x];
      return static_cast<float>(packed & 0xFFFFFFu) / 16777215.0f;
   }
   case DXGI_FORMAT_R16_TYPELESS:
   case DXGI_FORMAT_D16_UNORM:
   case DXGI_FORMAT_R16_UNORM:
      return reinterpret_cast<const std::uint16_t *>(row)[x] / 65535.0f;
   default:
      return 0.0f;
   }
}

// â”€â”€ per-frame probe â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€
// MV takes depth every frame, so the capture cannot be a 2 Hz still.  Copying
// the whole target to staging and mapping it 60 times a second would stall the
// render thread, so the per-frame path copies one 24x16 centre box (1.5 KB) and
// maps that: the same per-frame cadence, a fraction of the cost.  The full 32x18
// thumbnail stays at 2 Hz as the wide view.
static ID3D11Texture2D *gProbeStaging = nullptr;
static UINT gProbeWidth = 0;
static UINT gProbeHeight = 0;
static DXGI_FORMAT gProbeFormat = DXGI_FORMAT_UNKNOWN;
static std::uint64_t gProbeLastTick = 0;
static std::uint64_t gProbeFrames = 0;

// â”€â”€ GPU handoff â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€
// MV's shape: copy the depth into a shared texture on the GPU and publish the
// NT handle, so no per-frame readback ever touches the CPU.  The 2 Hz staging
// thumbnail stays as the pixel proof; this is the per-frame path.
// One shared depth surface per colour slot: the same slot index holds the depth
// and the colour of one client frame, both plain shared (no cross-process key
// wait - a single key handoff throttled the producer to 34/s, docs/re/2026-12-02).
constexpr unsigned kGpuDepthSlots = 8;
static ID3D11Texture2D *gGpuShared[kGpuDepthSlots] = {};
static HANDLE gGpuToken[kGpuDepthSlots] = {};
// Which slot the last publish carried; publish_gpu_handoff reads it.
static unsigned gGpuPublishedSlot = 0;
// Bumped when the depth ring is rebuilt so a parked delayed depth cannot be
// paired with a colour frame of the new shape.
static unsigned gGpuRingEpoch = 0;
// Delayed-depth pairing for a rotating single back-buffer wrapper.  The depth
// bound at the OM boundary already holds the new frame while the colour wrapper
// names the previous frame, so the newest depth is parked in a ring slot for one
// presented frame and published beside the next colour as its partner.  Both
// records then describe that older frame together.  Only the OM render thread
// touches these fields.
struct DelayedDepth {
   int slot = -1;
   unsigned epoch = 0;
   LONG present = 0;
   std::uint64_t width = 0;
   std::uint64_t height = 0;
   std::uint64_t viewport[4] = {0, 0, 0, 0};
};
static DelayedDepth gDelayedPending;
// Retry state for the present currently being paired.  Only the OM render
// thread touches these.  A failed pair attempt is retried on later OM binds of
// the same present without copying the parked depth again or losing its partner.
static DelayedDepth gDelayedPartner;
static LONG gDelayedPartnerPresent = -1;
static void *gDelayedParkedView = nullptr;
static unsigned gDelayedNextSlot = 0;
// The pairing choice is decided once per presented frame so retries of the same
// present keep using the same path and the first attempt's resource comparison.
static LONG gPairChoicePresent = -1;
static bool gPairDelayedChoice = false;
// The multisampled resolve renders straight into the shared depth slot, so one
// full-frame GPU copy per frame is gone; the RTVs live with the depth ring.
static ID3D11RenderTargetView *gGpuSharedRtv[kGpuDepthSlots] = {};
static bool gGpuMultisampled = false;
// A graphics-level change rebuilds the depth at a new shape, but the client also
// binds two views of the same frame in alternating order.  Counting only
// *consecutive* sightings of the same different shape separates the two: a real
// change repeats every frame, an alternating pair never repeats twice in a row.
// Without this the surface was rebuilt 400 times in one session and the picture
// flickered with every new handle.
static unsigned gGpuMismatch = 0;
static std::uint64_t gGpuPendingShape = 0;
static UINT gGpuWidth = 0;
static UINT gGpuHeight = 0;
// The source target the shared copy was last accepted from, so the "never
// shrink" rule compares like with like while the shared surface is cropped.
static UINT gGpuSourceWidth = 0;
static UINT gGpuSourceHeight = 0;
static DXGI_FORMAT gGpuFormat = DXGI_FORMAT_UNKNOWN;
// The scene viewport, captured at the frame bind.  Under Dynamic Resolution
// Scaling the client renders 3D into this top-left sub-rect of the full-size
// depth target, so the shared copy is cropped to it: a consumer then samples
// the scene 1:1 against the drawable instead of the scene in a corner.
static std::uint64_t gSceneLeft = 0;
static std::uint64_t gSceneTop = 0;
static std::uint64_t gSceneRight = 0;
static std::uint64_t gSceneBottom = 0;
static std::uint64_t gGpuFrames = 0;
// One frame number for both records.  They used to count their own publishes,
// so a reader could never tell which colour a depth surface belonged to.
static std::uint64_t gFrameClock = 0;

static std::uint64_t gpu_mode(std::uintptr_t page)
{
   return *reinterpret_cast<volatile std::uint64_t *>(page + ::psbridge::kGpuMode);
}

static void publish_gpu_handoff(std::uintptr_t page)
{
   auto *handle = reinterpret_cast<volatile std::uint64_t *>(page + ::psbridge::kGpuHandle);
   const unsigned slot = gGpuPublishedSlot < kGpuDepthSlots ? gGpuPublishedSlot : 0;
   // The frame id is the present count, not a per-call counter: it moves exactly
   // once per client frame, so the colour record and the depth record carry the
   // same number.  A per-call clock ran several times per frame and the two
   // records drifted - at 120 Hz the depth read a frame behind and snapped back.
   const LONG presents = present_colour_count();
   const std::uint64_t frame = presents > 0 ? static_cast<std::uint64_t>(presents) : ++gFrameClock;
   // Publish the frame id before the handle and the colour block: a reader that
   // sees the new depth handle with an old colour block then also sees the new
   // frame id and rejects the torn pair instead of pairing colour N with depth
   // N+1.
   handle[3] = frame;
   gGpuFrames = frame;
   // The depth handle for this published frame; the colour block names it too.
   *reinterpret_cast<volatile std::uint64_t *>(page + ::psbridge::kColourDepthHandle) =
      static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(gGpuToken[slot]));
   handle[0] = static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(gGpuToken[slot]));
   handle[1] = gGpuWidth;
   handle[2] = gGpuHeight;
}

// Diagnostic: what the copy path actually sees.  A multisampled depth is the
// graphics 9 and 10 case, and it used to be dropped without a word, so there was
// no number to aim a fix at.  Capped, so a per-frame call cannot flood the file.
// Bridge only: the stub has no file imports, and calling one that the manual
// mapper did not resolve is a jump to nothing (that is the 20:08 client crash).
// stage 1 = packed format refused, 2 = no resolve target, 3 = resolve failed,
// 4 = resolved and copied.
static void note_msaa(DXGI_FORMAT format, UINT samples, UINT width, UINT height,
   std::uint64_t stage)
{
   std::uint64_t base = 0;
   std::uint64_t size = 0;
   if (dsv_base_size(&base, &size) == 0) return;
   if (size < ::psbridge::kMsaaNote + 5 * sizeof(std::uint64_t)) return;
   auto *note = reinterpret_cast<volatile std::uint64_t *>(base + ::psbridge::kMsaaNote);
   note[1] = static_cast<std::uint64_t>(format);
   note[2] = static_cast<std::uint64_t>(samples);
   note[3] = (static_cast<std::uint64_t>(width) << 32) | height;
   note[4] = stage;
   note[0] = 0x4d534141ULL;   // "MSAA": written last, so a torn read is visible
}

// The multisampled resolve, as a shader pass (see MSMsaaResolve.hlsl): D3D11 has
// no depth resolve, so ResolveSubresource did nothing and the surface stayed
// constant.  Runs on the client's immediate context; the deferred list is
// executed with restoreContextState TRUE, so D3D11 itself saves and restores the
// client's pipeline around it.
static ID3D11VertexShader *gMsaaVs = nullptr;
static ID3D11PixelShader *gMsaaPs = nullptr;
static ID3D11RasterizerState *gMsaaRaster = nullptr;
static ID3D11Device *gMsaaDevice = nullptr;
static ID3D11DeviceContext *gMsaaDeferred = nullptr;
// The resolve's source SRV is cached by source identity and released on device
// change; the output RTV belongs to the shared depth slot being filled.
static ID3D11ShaderResourceView *gMsaaSrv = nullptr;
static ID3D11Texture2D *gMsaaSrvSource = nullptr;

static void release_msaa_srv()
{
   if (gMsaaSrv != nullptr) { gMsaaSrv->Release(); gMsaaSrv = nullptr; }
   if (gMsaaSrvSource != nullptr) { gMsaaSrvSource->Release(); gMsaaSrvSource = nullptr; }
}

static void release_msaa_views()
{
   release_msaa_srv();
}

static void release_msaa_device()
{
   if (gMsaaVs != nullptr) { gMsaaVs->Release(); gMsaaVs = nullptr; }
   if (gMsaaPs != nullptr) { gMsaaPs->Release(); gMsaaPs = nullptr; }
   if (gMsaaRaster != nullptr) { gMsaaRaster->Release(); gMsaaRaster = nullptr; }
   if (gMsaaDeferred != nullptr) { gMsaaDeferred->Release(); gMsaaDeferred = nullptr; }
   if (gMsaaDevice != nullptr) { gMsaaDevice->Release(); gMsaaDevice = nullptr; }
}

static bool resolve_msaa_depth(ID3D11DeviceContext *context, ID3D11Texture2D *source,
   ID3D11RenderTargetView *output, UINT width, UINT height)
{
   if (output == nullptr) return false;
   ID3D11Device *device = nullptr;
   source->GetDevice(&device);
   if (device == nullptr) return false;
   if (gMsaaDevice != device) {
      release_msaa_views();
      release_msaa_device();
      gMsaaDevice = device;
      device->CreateVertexShader(g_msaaVsBytes, sizeof(g_msaaVsBytes), nullptr, &gMsaaVs);
      device->CreatePixelShader(g_msaaPsBytes, sizeof(g_msaaPsBytes), nullptr, &gMsaaPs);
      D3D11_RASTERIZER_DESC raster{};
      raster.FillMode = D3D11_FILL_SOLID;
      raster.CullMode = D3D11_CULL_NONE;
      raster.DepthClipEnable = TRUE;
      device->CreateRasterizerState(&raster, &gMsaaRaster);
      // Its own context: the client's immediate context is only asked to run the
      // finished list, which is the D3D11 shape of a separate Metal encoder.
      device->CreateDeferredContext(0, &gMsaaDeferred);
   } else {
      device->Release();
   }
   if (gMsaaVs == nullptr || gMsaaPs == nullptr || gMsaaDeferred == nullptr) {
      // Leave nothing cached so the next frame retries instead of staying
      // disabled on this device for the rest of the session.
      release_msaa_views();
      release_msaa_device();
      return false;
   }

   if (gMsaaSrvSource != source) {
      release_msaa_srv();
      source->AddRef();
      gMsaaSrvSource = source;
      D3D11_SHADER_RESOURCE_VIEW_DESC sourceView{};
      sourceView.Format = DXGI_FORMAT_R32_FLOAT;
      sourceView.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2DMS;
      if (FAILED(gMsaaDevice->CreateShaderResourceView(source, &sourceView, &gMsaaSrv))
          || gMsaaSrv == nullptr) {
         release_msaa_srv();
         return false;
      }
   }
   ID3D11ShaderResourceView *input = gMsaaSrv;

   const D3D11_VIEWPORT viewport{0.0f, 0.0f, static_cast<FLOAT>(width),
      static_cast<FLOAT>(height), 0.0f, 1.0f};
   gMsaaDeferred->OMSetRenderTargets(1, &output, nullptr);
   gMsaaDeferred->RSSetViewports(1, &viewport);
   gMsaaDeferred->RSSetState(gMsaaRaster);
   gMsaaDeferred->IASetInputLayout(nullptr);
   gMsaaDeferred->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
   gMsaaDeferred->VSSetShader(gMsaaVs, nullptr, 0);
   gMsaaDeferred->PSSetShader(gMsaaPs, nullptr, 0);
   gMsaaDeferred->PSSetShaderResources(0, 1, &input);
   gMsaaDeferred->OMSetBlendState(nullptr, nullptr, 0xFFFFFFFF);
   gMsaaDeferred->OMSetDepthStencilState(nullptr, 0);
   gMsaaDeferred->Draw(3, 0);

   ID3D11CommandList *list = nullptr;
   const bool recorded = SUCCEEDED(gMsaaDeferred->FinishCommandList(FALSE, &list))
      && list != nullptr;
   if (recorded) {
      // restoreContextState: the client's pipeline is left exactly as it was, so
      // nothing of ours leaks into its frame.
      context->ExecuteCommandList(list, TRUE);
      list->Release();
   }
   return recorded;
}

// One line a second saying exactly what the depth copy saw and which gate stopped
// it. Written to %TEMP%\ps-depth-diag.txt: a route that publishes nothing must be
// readable from outside instead of guessed at. Off by default: it does file I/O
// from inside the client's OM hook, and that is what ended the client on every
// arm after it was added (the handoff named it as the remaining new code). Set
// PRISMSHADE_DEPTH_DIAG=1 in the host environment to turn it on for a run.
static bool gDepthDiagOn = false;

static void depth_diag(const char *stage, const D3D11_TEXTURE2D_DESC *desc)
{
   if (!gDepthDiagOn) return;
   static ULONGLONG tick = 0;
   const ULONGLONG now = GetTickCount64();
   if (now - tick < 1000) return;
   tick = now;
   wchar_t temp[MAX_PATH]{};
   if (GetEnvironmentVariableW(L"TEMP", temp, MAX_PATH) == 0) return;
   wchar_t file[MAX_PATH]{};
   swprintf_s(file, L"%s\\ps-depth-diag.txt", temp);
   HANDLE out = CreateFileW(file, GENERIC_WRITE, FILE_SHARE_READ, nullptr,
      CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
   if (out == INVALID_HANDLE_VALUE) return;
   char text[400]{};
   const int length = _snprintf_s(text, sizeof(text), _TRUNCATE,
      "stage=%s in=%ux%u fmt=%u shared=%ux%u sharedfmt=%u mismatch=%llu scene=%llu,%llu,%llu,%llu\n",
      stage,
      desc != nullptr ? desc->Width : 0, desc != nullptr ? desc->Height : 0,
      desc != nullptr ? static_cast<unsigned>(desc->Format) : 0,
      gGpuWidth, gGpuHeight, static_cast<unsigned>(gGpuFormat),
      static_cast<unsigned long long>(gGpuMismatch),
      static_cast<unsigned long long>(gSceneLeft), static_cast<unsigned long long>(gSceneTop),
      static_cast<unsigned long long>(gSceneRight), static_cast<unsigned long long>(gSceneBottom));
   DWORD wrote = 0;
   if (length > 0) WriteFile(out, text, static_cast<DWORD>(length), &wrote, nullptr);
   CloseHandle(out);
}

static bool gpu_copy_depth(ID3D11DeviceContext *context, ID3D11DepthStencilView *depth, unsigned slot)
{
   if (context == nullptr || depth == nullptr || slot >= kGpuDepthSlots) return false;
   ID3D11Resource *resource = nullptr;
   depth->GetResource(&resource);
   if (resource == nullptr) return false;
   ID3D11Texture2D *texture = nullptr;
   const bool haveTexture = SUCCEEDED(resource->QueryInterface(
      __uuidof(ID3D11Texture2D), reinterpret_cast<void **>(&texture)))
      && texture != nullptr;
   resource->Release();
   if (!haveTexture) return false;
   D3D11_TEXTURE2D_DESC desc{};
   texture->GetDesc(&desc);
   // The scene may occupy only a sub-rect of this target (dynamic resolution,
   // or a windowed client on a full-size target).  The copy is cropped to it, so
   // the shared surface holds exactly the scene and a consumer samples it 1:1.
   std::uint64_t rectLeft = gSceneLeft;
   std::uint64_t rectTop = gSceneTop;
   std::uint64_t rectRight = gSceneRight;
   std::uint64_t rectBottom = gSceneBottom;
   if (rectRight <= rectLeft || rectBottom <= rectTop
       || rectRight > desc.Width || rectBottom > desc.Height) {
      rectLeft = 0;
      rectTop = 0;
      rectRight = desc.Width;
      rectBottom = desc.Height;
   }
   const UINT outWidth = static_cast<UINT>(rectRight - rectLeft);
   const UINT outHeight = static_cast<UINT>(rectBottom - rectTop);
   depth_diag("desc", &desc);
   const bool multisampled = desc.SampleDesc.Count > 1;
   if (multisampled && !resolves_to_r32(desc.Format)) {
      depth_diag("msaa-refuse", &desc);
      note_msaa(desc.Format, desc.SampleDesc.Count, desc.Width, desc.Height, 1);
      texture->Release();
      return false;
   }
   const bool sameShape = gGpuShared[0] != nullptr && gGpuWidth == outWidth
      && gGpuHeight == outHeight && gGpuFormat == desc.Format
      && gGpuMultisampled == multisampled;
   if (sameShape) {
      gGpuMismatch = 0;
      gGpuPendingShape = 0;
   } else {
      const std::uint64_t shape = (static_cast<std::uint64_t>(outWidth) << 44)
         ^ (static_cast<std::uint64_t>(outHeight) << 20)
         ^ (static_cast<std::uint64_t>(desc.Format) << 4)
         ^ static_cast<std::uint64_t>(desc.SampleDesc.Count);
      if (shape != gGpuPendingShape) {
         gGpuPendingShape = shape;
         gGpuMismatch = 1;
      } else {
         ++gGpuMismatch;
      }
      const bool smaller = gGpuShared[0] != nullptr
         && static_cast<std::uint64_t>(desc.Width) * desc.Height
            < static_cast<std::uint64_t>(gGpuSourceWidth) * gGpuSourceHeight;
      const unsigned needed = smaller ? 60u : 3u;
      if (gGpuShared[0] != nullptr && gGpuMismatch < needed) {
         depth_diag("shape-wait", &desc);
         texture->Release();
         return false;
      }
      gGpuMismatch = 0;
      gGpuPendingShape = 0;
   }
   if (!sameShape) {
      ++gGpuRingEpoch;
      gDelayedPending = DelayedDepth{};
      gDelayedPartner = DelayedDepth{};
      gDelayedPartnerPresent = -1;
      gDelayedParkedView = nullptr;
      for (unsigned i = 0; i < kGpuDepthSlots; ++i) {
         if (gGpuSharedRtv[i] != nullptr) {
            gGpuSharedRtv[i]->Release();
            gGpuSharedRtv[i] = nullptr;
         }
         if (gGpuShared[i] != nullptr) {
            gGpuShared[i]->Release();
            gGpuShared[i] = nullptr;
         }
         gGpuToken[i] = nullptr;
      }
      D3D11_TEXTURE2D_DESC shared = desc;
      shared.Width = outWidth;
      shared.Height = outHeight;
      shared.Usage = D3D11_USAGE_DEFAULT;
      shared.BindFlags = D3D11_BIND_SHADER_RESOURCE
         | (multisampled ? D3D11_BIND_RENDER_TARGET : 0u);
      shared.CPUAccessFlags = 0;
      shared.MiscFlags = D3D11_RESOURCE_MISC_SHARED;
      shared.ArraySize = 1;
      shared.MipLevels = 1;
      shared.SampleDesc.Count = 1;
      shared.SampleDesc.Quality = 0;
      ID3D11Device *device = nullptr;
      depth->GetDevice(&device);
      if (device != nullptr) {
         for (unsigned i = 0; i < kGpuDepthSlots; ++i) {
            if (SUCCEEDED(device->CreateTexture2D(&shared, nullptr, &gGpuShared[i]))
                && gGpuShared[i] != nullptr) {
               IDXGIResource *dxgi = nullptr;
               if (SUCCEEDED(gGpuShared[i]->QueryInterface(__uuidof(IDXGIResource),
                      reinterpret_cast<void **>(&dxgi))) && dxgi != nullptr) {
                  dxgi->GetSharedHandle(&gGpuToken[i]);
                  dxgi->Release();
               }
               if (multisampled) {
                  D3D11_RENDER_TARGET_VIEW_DESC targetView{};
                  targetView.Format = DXGI_FORMAT_R32_FLOAT;
                  targetView.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
                  targetView.Texture2D.MipSlice = 0;
                  device->CreateRenderTargetView(gGpuShared[i], &targetView, &gGpuSharedRtv[i]);
               }
            }
         }
         device->Release();
      }
      gGpuWidth = outWidth;
      gGpuHeight = outHeight;
      gGpuSourceWidth = desc.Width;
      gGpuSourceHeight = desc.Height;
      gGpuFormat = desc.Format;
      gGpuMultisampled = multisampled;
   }
   ID3D11Texture2D *dest = gGpuShared[slot];
   if (dest == nullptr) {
      texture->Release();
      return false;
   }
   if (multisampled) {
      if (gGpuSharedRtv[slot] == nullptr) {
         note_msaa(desc.Format, desc.SampleDesc.Count, desc.Width, desc.Height, 2);
         texture->Release();
         return false;
      }
      // Resolve directly into the shared slot: one full-frame pass instead of a
      // resolve pass plus an 8 MB CopyResource to the shared ring every frame.
      if (!resolve_msaa_depth(context, texture, gGpuSharedRtv[slot], outWidth, outHeight)) {
         note_msaa(desc.Format, desc.SampleDesc.Count, desc.Width, desc.Height, 5);
         texture->Release();
         return false;
      }
      note_msaa(desc.Format, desc.SampleDesc.Count, desc.Width, desc.Height, 4);
   } else {
      if (outWidth != desc.Width || outHeight != desc.Height) {
         const D3D11_BOX box{ static_cast<UINT>(rectLeft), static_cast<UINT>(rectTop), 0,
            static_cast<UINT>(rectRight), static_cast<UINT>(rectBottom), 1 };
         context->CopySubresourceRegion(dest, 0, 0, 0, 0, texture, 0, &box);
      } else {
         context->CopyResource(dest, texture);
      }
   }
   texture->Release();
   return true;
}
// ---- colour handoff --------------------------------------------------------
// The frame's bound colour target, copied into a keyed-mutex shared surface at
// 60 Hz and published by handle, which is the same shape the depth handoff
// above already uses.  MV's model exactly: the client copies into a surface the
// other process opens, never waits on it, and a consumer that is closed costs a
// failed 2 ms key wait rather than a frame.  The copy starts two seconds after
// the first bind so the client's start-up deserialisation is never inside it -
// that window is where the old always-on ring copy killed the client.
constexpr unsigned kColourSlots = 8;
static_assert(kColourSlots == kGpuDepthSlots, "depth ring must mirror the colour ring");
static ID3D11Texture2D *gColourShared[kColourSlots] = {};
static IDXGIKeyedMutex *gColourOwnership[kColourSlots] = {};
static HANDLE gColourToken[kColourSlots] = {};
static unsigned gColourSlot = 0;
// The client frame the last display-format (composite/UI) copy covered, so the
// scene fallback knows not to shadow it.
static std::uint64_t gColourDisplayFrame = 0;
// True once the frame's scene bind has happened.  Only a display target bound
// after it is the composite for that frame; an 8-bit target before the scene is
// a mask or an intermediate and must not be shown.
static bool gColourAfterFrameBind = false;
static UINT gColourWidth = 0;
static UINT gColourHeight = 0;
static DXGI_FORMAT gColourFormat = DXGI_FORMAT_UNKNOWN;
static std::uint64_t gColourFrames = 0;
// Set once a Present copy has actually published: only then may the composited
// fallback stand down.  A patched-but-never-entered table must not kill colour.
static volatile LONG gPresentColourLive = 0;
// Set by the Present body when the outgoing ring shape does not match the
// presented buffer; gpu_copy_colour only needs to read the shared request word
// while this local flag says a rebuild is pending.  Without it every OM bind
// paid a cross-process read of kColourWant.
static volatile LONG gColourWantPending = 0;
// The Present count whose colour/depth pair was last published, so later OM
// binds of the same present with the same depth view skip the publish block.
static std::atomic<LONG> gPairedPresents{-1};
// Plain aligned read: an InterlockedCompareExchange here put a lock prefix on
// every render-target bind just to read a word an aligned load already sees.
static LONG present_pair_count()
{
   return gPairedPresents.load(std::memory_order_relaxed);
}
// Set on the first entry to the Present body, whether or not it could copy:
// from then on the OM path stops publishing so the ring holds one source only.
static volatile LONG gPresentColourArmed = 0;
// Bring-up already knows the live swapchain object; keep it so Present colour
// does not depend on patchom's seed write having landed first.
static void *gBringupSwapchain = nullptr;
static void *gAttachTriedSwap = nullptr;
// Guards the recording inside the stacked Present hooks (hook_present_colour
// forwards through DxCachePresentHook when patchom patched the module table).
static volatile LONG gPresentHookNested = 0;
// Back buffer index Present was called on, recorded before the flip (fallback
// for the OM-side colour copy when no texture could be captured at Present).
static volatile LONG gPresentedColourIndex = -1;
// Set when two consecutive Presents return the same back-buffer texture pointer.
// A rotating "buffer 0" swapchain (flip-discard) exposes that wrapper before the
// flip; after Present the same pointer names the next back buffer, whose
// content is the previously presented frame.  A distinct-buffer flip chain
// returns alternating pointers and keeps the just-presented texture intact.
static volatile LONG gPresentBufferReused = 0;
// The buffer Present was called on, held across the flip. After Present the
// swapchain index names a different buffer; this texture is the frame actually
// presented (content stays until the client renders two frames later).
static ID3D11Texture2D *volatile gPresentedTexture = nullptr;
// The buffer presented at the boundary before: the depth bound at the first OM
// bind after Present N is the finished frame N-1's, so the colour copied beside
// it is the buffer presented at N-1 (this one), not the one just flipped.
static ID3D11Texture2D *volatile gPreviousPresentedTexture = nullptr;
// The depth view the last pair copied.  A client that reuses one depth view
// leaves the just-finished frame's depth in it at the next OM bind, so the
// matching colour is the buffer just presented.  A client that alternates two
// depth views binds the view last filled two frames ago, so the matching colour
// is the previously presented buffer.  Pair by whichever the client does.
static void *gLastPairDepth = nullptr;
static std::uint64_t gPairDebugChoice = 0;
static std::uint64_t gPairDebugChanges = 0;
// The one composited target this session copies.  Pinning it is what stops the
// source alternating between two 8-bit targets - that alternation was the
// flicker; the quality is the composited frame.
static void *gColourTarget = nullptr;

static std::uint64_t gColourLastTick = 0;
static std::uint64_t gColourArmTick = 0;
static std::uint64_t gColourPendingShape = 0;
static std::uint32_t gColourSightings = 0;

static bool colour_format_shareable(DXGI_FORMAT format)
{
   // The client's frame target on this build is a 4x multisampled 10-bit
   // colour buffer; the resolve below lands it in a single-sample surface of
   // the same format, so it is accepted alongside the two 8-bit ones.
   return format == DXGI_FORMAT_R8G8B8A8_UNORM || format == DXGI_FORMAT_B8G8R8A8_UNORM
      || format == DXGI_FORMAT_R10G10B10A2_UNORM;
}

static void publish_colour_handoff(std::uintptr_t page, unsigned slot)
{
   auto *out = reinterpret_cast<volatile std::uint64_t *>(page + ::psbridge::kColourHandle);
   out[0] = static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(gColourToken[slot]));
   out[1] = gColourWidth;
   out[2] = gColourHeight;
   // The same number the depth handoff just published: the two surfaces then
   // always describe one client frame, not two.
   const LONG presents = present_colour_count();
   out[3] = presents > 0 ? static_cast<std::uint64_t>(presents) : gFrameClock;
   out[4] = static_cast<std::uint64_t>(gColourFormat);
   // The depth frame this copy belongs to, from the handoff written a moment
   // earlier in the same bind.
   out[7] = gGpuFrames;
}

// Which producer owns the colour block: 1 the composited target, 2 the presented
// frame.  The overlay logs it, so a session on the soft composite is visible
// instead of guessed at from how the picture looks.
static void publish_colour_source(std::uintptr_t page, std::uint64_t source)
{
   *reinterpret_cast<volatile std::uint64_t *>(page + ::psbridge::kColourSource) = source;
}

// The two delivery counters, written on every bind that published: depth is the
// client's own frame count, colour counts the copies that actually landed.
static void publish_colour_sync(std::uintptr_t page)
{
   static std::uint64_t lastDepth = ~static_cast<std::uint64_t>(0);
   static std::uint64_t lastColour = ~static_cast<std::uint64_t>(0);
   if (lastDepth == gGpuFrames && lastColour == gColourFrames) return;
   lastDepth = gGpuFrames;
   lastColour = gColourFrames;
   auto *sync = reinterpret_cast<volatile std::uint64_t *>(page + ::psbridge::kColourSync);
   sync[0] = gGpuFrames;
   sync[1] = gColourFrames;
}

static bool create_colour_surface(ID3D11Device *device, const D3D11_TEXTURE2D_DESC &source, unsigned slot)
{
   D3D11_TEXTURE2D_DESC description = source;
   description.Usage = D3D11_USAGE_DEFAULT;
   description.BindFlags = D3D11_BIND_SHADER_RESOURCE;
   description.CPUAccessFlags = 0;
   description.MiscFlags = D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX;
   description.ArraySize = 1;
   description.MipLevels = 1;
   description.SampleDesc.Count = 1;
   description.SampleDesc.Quality = 0;
   ID3D11Texture2D *surface = nullptr;
   if (FAILED(device->CreateTexture2D(&description, nullptr, &surface)) || surface == nullptr) return false;
   IDXGIKeyedMutex *keyed = nullptr;
   if (FAILED(surface->QueryInterface(__uuidof(IDXGIKeyedMutex),
          reinterpret_cast<void **>(&keyed))) || keyed == nullptr) {
      surface->Release();
      return false;
   }
   IDXGIResource *resource = nullptr;
   if (FAILED(surface->QueryInterface(__uuidof(IDXGIResource),
          reinterpret_cast<void **>(&resource))) || resource == nullptr) {
      keyed->Release();
      surface->Release();
      return false;
   }
   HANDLE token = nullptr;
   const bool shared = SUCCEEDED(resource->GetSharedHandle(&token)) && token != nullptr;
   resource->Release();
   if (!shared) {
      keyed->Release();
      surface->Release();
      return false;
   }
   gColourShared[slot] = surface;
   gColourOwnership[slot] = keyed;
   gColourToken[slot] = token;
   gColourWidth = source.Width;
   gColourHeight = source.Height;
   gColourFormat = source.Format;
   return true;
}

// Drops the three shared surfaces and the shape they published.  A reader that
// holds a key keeps its own reference, so releasing here cannot pull a surface
// out from under the overlay; the ring is rebuilt from the new shape at once.
static void release_colour_ring()
{
   for (unsigned slot = 0; slot < kColourSlots; ++slot) {
      if (gColourShared[slot] != nullptr) {
         gColourShared[slot]->Release();
         gColourShared[slot] = nullptr;
      }
      if (gColourOwnership[slot] != nullptr) {
         gColourOwnership[slot]->Release();
         gColourOwnership[slot] = nullptr;
      }
      gColourToken[slot] = nullptr;
   }
   gColourWidth = 0;
   gColourHeight = 0;
   gColourFormat = DXGI_FORMAT_UNKNOWN;
   gColourSlot = 0;
   gColourTarget = nullptr;
}

// Builds a complete ring for one shape.  A partial failure tears the whole ring
// back down so no later copy can index a null slot.
static bool build_colour_ring(ID3D11Device *device, const D3D11_TEXTURE2D_DESC &source)
{
   if (device == nullptr) return false;
   release_colour_ring();
   for (unsigned i = 0; i < kColourSlots; ++i) {
      if (!create_colour_surface(device, source, i)) {
         release_colour_ring();
         return false;
      }
   }
   return true;
}

static void note_colour_stage(std::uint64_t stage, std::uint64_t seen)
{
   std::uint64_t base = 0;
   std::uint64_t size = 0;
   if (dsv_base_size(&base, &size) == 0) return;
   if (size < ::psbridge::kColourStage + sizeof(std::uint64_t)) return;
   auto *out = reinterpret_cast<volatile std::uint64_t *>(base + ::psbridge::kColourSeen);
   out[0] = seen;
   out[1] = stage;
}

static std::uint64_t colour_seen(const D3D11_TEXTURE2D_DESC &desc)
{
   return (static_cast<std::uint64_t>(desc.Width) << 48)
      | (static_cast<std::uint64_t>(desc.Height) << 32)
      | (static_cast<std::uint64_t>(desc.Format) << 16)
      | desc.SampleDesc.Count;
}

// Rebuilds the colour ring from a bridge shape request that was not serviced by
// the pair path (creation failure fallback).  Runs on the OM path, outside
// Present; a repeated request that still fails is retried at most twice a second.
static void maintain_present_ring(std::uintptr_t base, ID3D11RenderTargetView *target,
   std::uint64_t now)
{
   const std::uint64_t want = *reinterpret_cast<volatile std::uint64_t *>(
      base + ::psbridge::kColourWant);
   if (want == 0) {
      gColourWantPending = 0;
      return;
   }
   D3D11_TEXTURE2D_DESC wanted{};
   wanted.Width = static_cast<UINT>((want >> 48) & 0xFFFF);
   wanted.Height = static_cast<UINT>((want >> 32) & 0xFFFF);
   wanted.Format = static_cast<DXGI_FORMAT>((want >> 16) & 0xFFFF);
   wanted.SampleDesc.Count = 1;
   wanted.ArraySize = 1;
   wanted.MipLevels = 1;
   bool shapeDiffers = gColourShared[0] == nullptr
      || gColourWidth != wanted.Width || gColourHeight != wanted.Height
      || gColourFormat != wanted.Format;
   for (unsigned i = 0; i < kColourSlots; ++i) {
      if (gColourShared[i] == nullptr || gColourOwnership[i] == nullptr) {
         shapeDiffers = true;
         break;
      }
   }
   if (shapeDiffers && wanted.Width >= 320 && wanted.Height >= 200
       && colour_format_shareable(wanted.Format)) {
      static std::uint64_t lastWant = 0;
      static std::uint64_t lastWantTick = 0;
      if (want == lastWant && now - lastWantTick <= 500) return;
      lastWant = want;
      lastWantTick = now;
      ID3D11Device *device = nullptr;
      target->GetDevice(&device);
      const bool created = build_colour_ring(device, wanted);
      if (device != nullptr) device->Release();
      note_colour_stage(created ? 18 : 5, want);
      if (!created) return;
   }
   *reinterpret_cast<volatile std::uint64_t *>(base + ::psbridge::kColourWant) = 0;
   gColourWantPending = 0;
}

static void gpu_copy_colour(ID3D11DeviceContext *context, ID3D11RenderTargetView *target)
{
   // Present is authoritative once it has published even once.  The fallback
   // must never write the same ring again, and the steady bind path should not
   // pay a COM GetType per bind: only a pending ring-shape request from Present
   // (resize, F11) still needs work here.
   // Steady state once Present owns colour and the ring is already built: no
   // COM/desc work on the render thread for a fallback that must not run.
   if (gPresentColourArmed != 0 && gColourWantPending == 0
       && gColourShared[0] != nullptr && gColourOwnership[0] != nullptr) return;
   if (gPresentColourLive != 0) {
      if (gColourWantPending == 0) return;
      const std::uint64_t liveBase = gHostSeed.bridgeBase != 0
         ? gHostSeed.bridgeBase : gBridge.base;
      const std::uint64_t liveSize = gHostSeed.bridgeBase != 0
         ? gHostSeed.bridgeSize : gBridge.size;
      if (liveBase == 0 || liveSize < ::psbridge::kColourWant + sizeof(std::uint64_t)) {
         gColourWantPending = 0;
         return;
      }
      const std::uint64_t want = *reinterpret_cast<volatile std::uint64_t *>(
         static_cast<std::uintptr_t>(liveBase) + ::psbridge::kColourWant);
      if (want == 0) {
         gColourWantPending = 0;
         return;
      }
      if (target != nullptr) {
         maintain_present_ring(static_cast<std::uintptr_t>(liveBase), target, GetTickCount64());
      }
      return;
   }
   if (context == nullptr) { note_colour_stage(2, 0); return; }
   // Keyed-mutex acquire and release bracket the copy.  On a deferred context the
   // copy would be recorded and run later, after the key had already been handed
   // back, so only the immediate context can carry this pair.
   if (context->GetType() != D3D11_DEVICE_CONTEXT_IMMEDIATE) { note_colour_stage(1, 0); return; }
   std::uint64_t base = 0;
   std::uint64_t size = 0;
   if (dsv_base_size(&base, &size) == 0) { note_colour_stage(2, 0); return; }
   // A ring shape the presented frame asked for (a resize, F11) is rebuilt here,
   // where creating a surface is safe and legal - and before the early return
   // below, because once Present is live this path returns at once and the
   // request would otherwise never be seen.
   if (gColourWantPending != 0 && target != nullptr) maintain_present_ring(base, target, GetTickCount64());
   // Present is authoritative once it has published even once.  The fallback
   // must never write the same ring again: two producers alternating into the
   // same three surfaces is what made the picture look like the composited
   // target instead of the presented frame, one moment behind itself.
   if (gPresentColourLive != 0) return;
   if (size < ::psbridge::kColourFormat + sizeof(std::uint64_t)) { note_colour_stage(2, 0); return; }
   // The scene target bound in the same OM call is the frame's colour, and it is
   // the same route depth uses: no Present hook, no swapchain call, no second
   // delivery shape.  Anything else is the class of write this client ends on.
   if (target == nullptr) { note_colour_stage(3, 0); return; }
   ID3D11Resource *resource = nullptr;
   target->GetResource(&resource);
   if (resource == nullptr) { note_colour_stage(3, 0); return; }
   ID3D11Texture2D *texture = nullptr;
   if (FAILED(resource->QueryInterface(
          __uuidof(ID3D11Texture2D), reinterpret_cast<void **>(&texture)))
       || texture == nullptr) {
      resource->Release();
      note_colour_stage(3, 0);
      return;
   }
   resource->Release();
   D3D11_TEXTURE2D_DESC desc{};
   texture->GetDesc(&desc);
   const std::uint64_t seen = colour_seen(desc);
   const bool displayFormat = desc.Format == DXGI_FORMAT_R8G8B8A8_UNORM
      || desc.Format == DXGI_FORMAT_B8G8R8A8_UNORM;
   // The composited 8-bit target bound after the frame's scene pass is the frame
   // the person sees, interface and gamma included.  Pin the first one and copy
   // only it: alternating between two 8-bit targets was the flicker.  The
   // swapchain's own buffer is not used - the client rewrites it every frame and
   // sampling that was the soft/tearing picture.
   if (!displayFormat) { texture->Release(); return; }
   if (!gColourAfterFrameBind) { texture->Release(); return; }
   if (gColourDisplayFrame == gGpuFrames) { texture->Release(); return; }
   // Pin only an eligible (post-scene) target: pinning the first 8-bit target of
   // the frame latched a pre-scene intermediate and colour never published.
   if (gColourTarget == nullptr) gColourTarget = texture;
   if (gColourTarget != texture) { texture->Release(); return; }
   // The overlay's importer takes the four 8-bit formats and nothing else; an
   // HDR or multisampled target is skipped here rather than refused there.
   if (!colour_format_shareable(desc.Format)
       || desc.ArraySize != 1 || desc.MipLevels != 1
       || desc.Width < 320 || desc.Height < 200
       || desc.Width > 8192 || desc.Height > 8192) {
      note_colour_stage(4, seen);
      texture->Release();
      return;
   }
   const std::uint64_t now = GetTickCount64();
   if (gColourArmTick == 0) gColourArmTick = now;
   if (now - gColourArmTick < 2000) {
      note_colour_stage(8, seen);
      texture->Release();
      return;
   }
   bool sameShape = gColourWidth == desc.Width && gColourHeight == desc.Height
      && gColourFormat == desc.Format;
   for (unsigned i = 0; i < kColourSlots && sameShape; ++i) sameShape = gColourShared[i] != nullptr;
   if (!sameShape) {
      // Two sightings before rebuilding: the client alternates targets during a
      // transition, and rebuilding on the first sight is the one-frame blink
      // the depth path already learned to avoid.
      const std::uint64_t shape = (static_cast<std::uint64_t>(desc.Width) << 40)
         ^ (static_cast<std::uint64_t>(desc.Height) << 16)
         ^ static_cast<std::uint64_t>(desc.Format);
      if (shape != gColourPendingShape) {
         gColourPendingShape = shape;
         gColourSightings = 0;
      }
      if (++gColourSightings < 2) {
         note_colour_stage(9, seen);
         texture->Release();
         return;
      }
      release_colour_ring();
      gColourPendingShape = 0;
      gColourSightings = 0;
      ID3D11Device *device = nullptr;
      target->GetDevice(&device);
      bool created = device != nullptr;
      for (unsigned i = 0; created && i < kColourSlots; ++i)
         created = create_colour_surface(device, desc, i);
      if (device != nullptr) device->Release();
      if (!created) {
         note_colour_stage(5, seen);
         texture->Release();
         return;
      }
   }
   // Once the Present body is live, colour comes only from the presented frame.
   // The ring is still built here - outside Present, where creating a shared
   // surface is safe - but nothing is copied or published on this path: two
   // producers into one ring is the composite/present mix that reads as the old
   // low-quality picture.
   if (gPresentColourArmed != 0) {
      texture->Release();
      return;
   }
   gColourLastTick = now;
   // Two surfaces, both key 0 in and out: a plain lock, not a handoff.  The
   // producer can publish every frame because releasing its own key returns the
   // surface immediately; the overlay locks whichever slot was just published
   // and the producer's next frame is already going into the other one.
   const unsigned slot = gColourSlot;
   if (gColourOwnership[slot]->AcquireSync(0, 0) != S_OK) {
      // Advance anyway: retrying the same busy slot is what starved the whole
      // feed while the overlay held it.
      gColourSlot = (gColourSlot + 1) % kColourSlots;
      note_colour_stage(6, seen);
      texture->Release();
      return;
   }
   // A multisampled target cannot be copied into a single-sample surface; the
   // colour resolve writes the shared surface directly and is the legal path
   // for exactly this build's 4x frame buffer.
   if (desc.SampleDesc.Count > 1) {
      context->ResolveSubresource(gColourShared[slot], 0, texture, 0, desc.Format);
   } else {
      context->CopyResource(gColourShared[slot], texture);
   }
   gColourOwnership[slot]->ReleaseSync(0);
   gColourSlot = (gColourSlot + 1) % kColourSlots;
   publish_colour_handoff(base, slot);
   publish_colour_source(base, 1);
   gColourDisplayFrame = gGpuFrames;
   gColourAfterFrameBind = false;
   note_colour_stage(11, seen);
   texture->Release();
}

static void sample_depth_probe(ID3D11DeviceContext *context,
   ID3D11DepthStencilView *depth)
{
   if (context == nullptr || depth == nullptr) return;
   std::uint64_t base = 0;
   std::uint64_t size = 0;
   if (dsv_base_size(&base, &size) == 0) return;
   const std::uint64_t need = ::psbridge::kDepthProbe
      + ::psbridge::kDepthProbeWidth * ::psbridge::kDepthProbeHeight * 4;
   if (size < need) return;
   // No frame gate: the engine binds this view once per frame, so copying on
   // every bind is copying every frame.  A 16 ms gate was tried first and it
   // measured 38/s against a client drawing ~47 - the gate was the limiter, not
   // the client.  Only a same-millisecond repeat is skipped, so a double bind in
   // one frame cannot produce two copies.
   const std::uint64_t now = GetTickCount64();
   if (now == gProbeLastTick) return;
   gProbeLastTick = now;

   ID3D11Resource *resource = nullptr;
   depth->GetResource(&resource);
   if (resource == nullptr) return;
   ID3D11Texture2D *texture = nullptr;
   const bool haveTexture = SUCCEEDED(resource->QueryInterface(
      __uuidof(ID3D11Texture2D), reinterpret_cast<void **>(&texture)))
      && texture != nullptr;
   resource->Release();
   if (!haveTexture) return;
   D3D11_TEXTURE2D_DESC desc{};
   texture->GetDesc(&desc);
   const UINT boxWidth = static_cast<UINT>(::psbridge::kDepthProbeWidth);
   const UINT boxHeight = static_cast<UINT>(::psbridge::kDepthProbeHeight);
   if (desc.SampleDesc.Count > 1 || desc.Width < boxWidth || desc.Height < boxHeight) {
      texture->Release();
      return;
   }
   // Full-size staging, not a sub-region: CopySubresourceRegion into a 24x16
   // staging returned zeros at three different box positions while a whole-
   // resource copy of the same view read real values, so the sub-region path is
   // the thing that does not work on this driver.  Copy the resource and read
   // the box out of the mapped surface instead.
   if (gProbeStaging == nullptr || gProbeWidth != desc.Width || gProbeHeight != desc.Height
       || gProbeFormat != desc.Format) {
      if (gProbeStaging != nullptr) {
         gProbeStaging->Release();
         gProbeStaging = nullptr;
      }
      D3D11_TEXTURE2D_DESC staging = desc;
      staging.Width = desc.Width;
      staging.Height = desc.Height;
      staging.Usage = D3D11_USAGE_STAGING;
      staging.BindFlags = 0;
      staging.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
      staging.MiscFlags = 0;
      staging.ArraySize = 1;
      staging.MipLevels = 1;
      staging.SampleDesc.Count = 1;
      staging.SampleDesc.Quality = 0;
      ID3D11Device *device = nullptr;
      depth->GetDevice(&device);
      if (device != nullptr) {
         device->CreateTexture2D(&staging, nullptr, &gProbeStaging);
         device->Release();
      }
      gProbeWidth = desc.Width;
      gProbeHeight = desc.Height;
      gProbeFormat = desc.Format;
   }
   if (gProbeStaging == nullptr) {
      texture->Release();
      return;
   }
   // Lower left quadrant: the centre of a Roblox view is usually sky, and a
   // cleared or far depth is exactly 0.0 there, which proves nothing.  The
   // ground band always carries real values, and a quarter across keeps the
   // box off the character and the centre UI.
   const UINT boxLeft = desc.Width / 4;
   const UINT boxTop = (desc.Height * 3) / 4 - boxHeight / 2;
   context->CopyResource(gProbeStaging, texture);
   texture->Release();
   D3D11_MAPPED_SUBRESOURCE mapped{};
   const HRESULT mapResult = context->Map(gProbeStaging, 0, D3D11_MAP_READ, 0, &mapped);
   if (FAILED(mapResult)) {
      auto *bad = reinterpret_cast<volatile std::uint64_t *>(
         static_cast<std::uintptr_t>(base) + ::psbridge::kDepthProbeHeader);
      bad[7] = 0;
      bad[8] = static_cast<std::uint64_t>(static_cast<std::uint32_t>(mapResult));
      return;
   }
   const std::uintptr_t page = static_cast<std::uintptr_t>(base);
   auto *grid = reinterpret_cast<float *>(page + ::psbridge::kDepthProbe);
   for (UINT y = 0; y < boxHeight; ++y) {
      const auto *row = reinterpret_cast<const std::uint8_t *>(mapped.pData)
         + static_cast<std::size_t>(boxTop + y) * mapped.RowPitch;
      for (UINT x = 0; x < boxWidth; ++x) {
         grid[y * boxWidth + x] = thumb_read(row, boxLeft + x, desc.Format);
      }
   }
   context->Unmap(gProbeStaging, 0);
   auto *header = reinterpret_cast<volatile std::uint64_t *>(
      page + ::psbridge::kDepthProbeHeader);
   header[0] = desc.Width;
   header[1] = desc.Height;
   header[2] = static_cast<std::uint64_t>(desc.Format);
   header[3] = now;
   header[4] = ++gProbeFrames;
   header[5] = boxWidth;
   header[6] = boxHeight;
   // Result codes, so a zero grid can be told apart from a failed copy.
   header[7] = 0;
   header[8] = static_cast<std::uint64_t>(static_cast<std::uint32_t>(mapResult));
}

static void sample_depth_thumb(ID3D11DeviceContext *context,
   ID3D11DepthStencilView *depth)
{
   if (context == nullptr || depth == nullptr) return;
   std::uint64_t base = 0;
   std::uint64_t size = 0;
   if (dsv_base_size(&base, &size) == 0) return;
   const std::uint64_t need = ::psbridge::kDepthThumb
      + ::psbridge::kDepthThumbWidth * ::psbridge::kDepthThumbHeight * 4;
   if (base == 0 || size < need) return;
   const std::uint64_t now = GetTickCount64();
   if (now - gThumbLastTick < 500) return;
   gThumbLastTick = now;

   ID3D11Resource *resource = nullptr;
   depth->GetResource(&resource);
   if (resource == nullptr) return;
   ID3D11Texture2D *texture = nullptr;
   if (FAILED(resource->QueryInterface(__uuidof(ID3D11Texture2D),
          reinterpret_cast<void **>(&texture))) || texture == nullptr) {
      resource->Release();
      return;
   }
   resource->Release();
   D3D11_TEXTURE2D_DESC desc{};
   texture->GetDesc(&desc);
   // A multisampled target cannot be copied into a single-sample staging
   // texture, so those frames are skipped rather than faulted on.
   if (desc.SampleDesc.Count > 1 || desc.Width == 0 || desc.Height == 0) {
      texture->Release();
      return;
   }
   if (gThumbStaging == nullptr || gThumbWidth != desc.Width
       || gThumbHeight != desc.Height || gThumbFormat != desc.Format) {
      if (gThumbStaging != nullptr) {
         gThumbStaging->Release();
         gThumbStaging = nullptr;
      }
      D3D11_TEXTURE2D_DESC staging = desc;
      staging.Usage = D3D11_USAGE_STAGING;
      staging.BindFlags = 0;
      staging.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
      staging.MiscFlags = 0;
      staging.ArraySize = 1;
      staging.MipLevels = 1;
      staging.SampleDesc.Count = 1;
      staging.SampleDesc.Quality = 0;
      ID3D11Device *device = nullptr;
      depth->GetDevice(&device);
      if (device != nullptr) {
         device->CreateTexture2D(&staging, nullptr, &gThumbStaging);
         device->Release();
      }
      gThumbWidth = desc.Width;
      gThumbHeight = desc.Height;
      gThumbFormat = desc.Format;
   }
   if (gThumbStaging == nullptr) {
      texture->Release();
      return;
   }
   context->CopyResource(gThumbStaging, texture);
   texture->Release();
   D3D11_MAPPED_SUBRESOURCE mapped{};
   if (FAILED(context->Map(gThumbStaging, 0, D3D11_MAP_READ, 0, &mapped))) return;
   const std::uintptr_t page = static_cast<std::uintptr_t>(base);
   auto *grid = reinterpret_cast<float *>(page + ::psbridge::kDepthThumb);
   for (UINT y = 0; y < ::psbridge::kDepthThumbHeight; ++y) {
      const UINT sy = (desc.Height * y) / ::psbridge::kDepthThumbHeight;
      const auto *row = reinterpret_cast<const std::uint8_t *>(mapped.pData)
         + static_cast<std::size_t>(sy) * mapped.RowPitch;
      for (UINT x = 0; x < ::psbridge::kDepthThumbWidth; ++x) {
         const UINT sx = (desc.Width * x) / ::psbridge::kDepthThumbWidth;
         grid[y * ::psbridge::kDepthThumbWidth + x] = thumb_read(row, sx, desc.Format);
      }
   }
   context->Unmap(gThumbStaging, 0);
   auto *header = reinterpret_cast<volatile std::uint64_t *>(
      page + ::psbridge::kDepthThumbHeader);
   (void)header;
   header[0] = desc.Width;
   header[1] = desc.Height;
   header[2] = static_cast<std::uint64_t>(desc.Format);
   header[3] = now;
   header[4] = ++gThumbSamples;
   InterlockedExchangePointer(&gThumbView, static_cast<void *>(depth));
}

// ---- under-UI scene service -----------------------------------------------
// Resolves the 3D scene depth at the scene bind and the final pre-UI composite
// (the display-format target Roblox's post chain fills after the scene pass)
// into shared surfaces, asks the overlay's engine to grade them, then copies
// the cached graded composite back before the UI pass draws on top.  Effects
// therefore grade after Roblox's own post chain while the interface stays
// ungraded.
// Bridge layout: ::psbridge::kUnderUiScene, 8 x u64. Off by default: no
// resources exist until the switch is on, and turning it off releases them.
// patchom patches slot 33/34 (OM binds) and slot 9 (PSSetShader) for the
// composite/UI boundary.
static ID3D11Device *gUnderUiDevice = nullptr;
static ID3D11DeviceContext *gUnderUiDeferred = nullptr;
static ID3D11VertexShader *gUnderUiVs = nullptr;
static ID3D11PixelShader *gUnderUiPs = nullptr;
static ID3D11RasterizerState *gUnderUiRaster = nullptr;

static ID3D11Texture2D *gUnderUiSharedColour = nullptr;
static IDXGIKeyedMutex *gUnderUiColourMutex = nullptr;
static bool gUnderUiColourHeld = false;   // keyed mutex ownership across frames
static std::uint64_t gUnderUiColourHandle = 0;
static DXGI_FORMAT gUnderUiSharedColourFormat = DXGI_FORMAT_UNKNOWN;
static ID3D11Texture2D *gUnderUiSharedDepth = nullptr;
static std::uint64_t gUnderUiDepthHandle = 0;
static ID3D11RenderTargetView *gUnderUiSharedDepthRtv = nullptr;
static DXGI_FORMAT gUnderUiSharedDepthFormat = DXGI_FORMAT_UNKNOWN;
static DXGI_FORMAT gUnderUiSharedSceneColourFormat = DXGI_FORMAT_UNKNOWN;
static DXGI_FORMAT gUnderUiSharedSceneDepthFormat = DXGI_FORMAT_UNKNOWN;
static DXGI_FORMAT gUnderUiSharedViewFormat = DXGI_FORMAT_UNKNOWN;
static UINT gUnderUiSharedWidth = 0;
static UINT gUnderUiSharedHeight = 0;
static UINT gUnderUiSharedDepthWidth = 0;
static UINT gUnderUiSharedDepthHeight = 0;

// Last colour the overlay's chain finished with, kept on this device.  The
// round trip completes at the overlay's frame rate, not the client's, so
// sampling the shared surface directly made the picture alternate between
// graded and raw frames.  Every frame now copies this cached image back and a
// missed round trip only leaves it one frame older, never ungraded.
static ID3D11Texture2D *gUnderUiGraded = nullptr;
static ID3D11ShaderResourceView *gUnderUiGradedSrv = nullptr;
static bool gUnderUiGradedValid = false;
static ID3D11RenderTargetView *gUnderUiSceneRtv = nullptr;
static ID3D11Texture2D *gUnderUiSceneRtvTexture = nullptr;
static DXGI_FORMAT gUnderUiSceneRtvFormat = DXGI_FORMAT_UNKNOWN;
static UINT gUnderUiSceneRtvSamples = 0;
static UINT gUnderUiSceneRtvWidth = 0;
static UINT gUnderUiSceneRtvHeight = 0;

struct UnderUiScene {
   ID3D11RenderTargetView *rtv = nullptr;
   ID3D11Texture2D *texture = nullptr;
   DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
   DXGI_FORMAT viewFormat = DXGI_FORMAT_UNKNOWN;
   UINT width = 0;
   UINT height = 0;
   UINT samples = 0;
   std::uint64_t rect[4] = {0, 0, 0, 0};
   // The viewport rect in depth-target pixels.  The copy-back and the overlay's
   // depth resample use this sub-rect (dynamic resolution); the colour and depth
   // textures themselves stay full size.
   std::uint64_t depthRect[4] = {0, 0, 0, 0};
   ID3D11DepthStencilView *depthView = nullptr;
   ID3D11Texture2D *depthTexture = nullptr;
   DXGI_FORMAT depthFormat = DXGI_FORMAT_UNKNOWN;
   UINT depthWidth = 0;
   UINT depthHeight = 0;
   UINT depthSamples = 0;
};
static UnderUiScene gUnderUiScene;
static bool gUnderUiHaveScene = false;
static bool gUnderUiRequestedLast = false;
static LONG gUnderUiScenePresent = -1;
static LONG gUnderUiGradedPresent = -1;
static int gUnderUiSceneCount = 0;
static std::uintptr_t gUnderUiAckBase = 0;
static std::uint64_t gUnderUiAckValue = 0;
static bool gUnderUiAckKnown = false;
// Bumped whenever the shared surfaces or views are released.  The ack can only
// fall from the thread that owns the bridge words, so the release paths raise a
// generation and the OM path clears ack when it sees a new one - otherwise a
// stale ack keeps the overlay's own chain off after a rebuild.
static volatile LONG gUnderUiReleaseGeneration = 0;
static LONG gUnderUiAckGeneration = 0;
// First tick a zero heartbeat was seen, so an overlay that dies before its first
// heartbeat cannot keep the feature "fresh" forever.
static ULONGLONG gUnderUiZeroBeatSince = 0;
// The pre-UI composite candidate.  The scene bind supplies the depth; the
// full-size display-format target bound after the scene pass is the composite,
// the first PSSetShader after that bind belongs to the composite pass and the
// second is the first UI shader, which is where the finished composite is
// graded and copied back before any UI draw reaches it.
static bool gUnderUiCompositePending = false;
static int gUnderUiCompositePs = 0;
static std::uintptr_t gUnderUiBridgeBase = 0;
static std::uint64_t gUnderUiBridgeSize = 0;
static bool gUnderUiBridgeRequested = false;
// One request may be in flight in the overlay while the client keeps running:
// the client never waits for the chain.  It publishes a frame when the slot is
// free, collects the finished result from the previous request when done, and
// always draws the last graded composite before the UI pass draws on top.
static bool gUnderUiRequestPending = false;
static std::uint64_t gUnderUiPendingFrame = 0;
// When the single in-flight request was published; lets a dropped overlay
// service reply expire instead of wedging the slot for the session.
static ULONGLONG gUnderUiPendingSince = 0;
// A request older than this with ready still set is abandoned and the next
// frame republishes: the overlay keyed-mutex handshake bounds every other wait.
static constexpr ULONGLONG kUnderUiPendingTimeoutMilliseconds = 1000;

static void underui_release_views()
{
   InterlockedIncrement(&gUnderUiReleaseGeneration);
   if (gUnderUiGradedSrv != nullptr) { gUnderUiGradedSrv->Release(); gUnderUiGradedSrv = nullptr; }
   if (gUnderUiGraded != nullptr) { gUnderUiGraded->Release(); gUnderUiGraded = nullptr; }
   gUnderUiGradedValid = false;
   if (gUnderUiSceneRtv != nullptr) { gUnderUiSceneRtv->Release(); gUnderUiSceneRtv = nullptr; }
   if (gUnderUiSceneRtvTexture != nullptr) {
      gUnderUiSceneRtvTexture->Release();
      gUnderUiSceneRtvTexture = nullptr;
   }
   gUnderUiSceneRtvFormat = DXGI_FORMAT_UNKNOWN;
   gUnderUiSceneRtvSamples = 0;
   gUnderUiSceneRtvWidth = 0;
   gUnderUiSceneRtvHeight = 0;
}

static void underui_release_shared()
{
   InterlockedIncrement(&gUnderUiReleaseGeneration);
   if (gUnderUiSharedColour != nullptr) {
      gUnderUiSharedColour->Release();
      gUnderUiSharedColour = nullptr;
   }
   if (gUnderUiColourMutex != nullptr) {
      if (gUnderUiColourHeld) gUnderUiColourMutex->ReleaseSync(0);
      gUnderUiColourMutex->Release();
      gUnderUiColourMutex = nullptr;
   }
   gUnderUiColourHeld = false;
   gUnderUiColourHandle = 0;
   gUnderUiSharedColourFormat = DXGI_FORMAT_UNKNOWN;
   if (gUnderUiSharedDepth != nullptr) {
      gUnderUiSharedDepth->Release();
      gUnderUiSharedDepth = nullptr;
   }
   if (gUnderUiSharedDepthRtv != nullptr) {
      gUnderUiSharedDepthRtv->Release();
      gUnderUiSharedDepthRtv = nullptr;
   }
   gUnderUiDepthHandle = 0;
   gUnderUiSharedDepthFormat = DXGI_FORMAT_UNKNOWN;
   gUnderUiSharedSceneColourFormat = DXGI_FORMAT_UNKNOWN;
   gUnderUiSharedSceneDepthFormat = DXGI_FORMAT_UNKNOWN;
   gUnderUiSharedViewFormat = DXGI_FORMAT_UNKNOWN;
   gUnderUiSharedWidth = 0;
   gUnderUiSharedHeight = 0;
   gUnderUiSharedDepthWidth = 0;
   gUnderUiSharedDepthHeight = 0;
   gUnderUiRequestPending = false;
   gUnderUiPendingFrame = 0;
   gUnderUiPendingSince = 0;
}

static void underui_release_pipeline()
{
   if (gUnderUiDeferred != nullptr) { gUnderUiDeferred->Release(); gUnderUiDeferred = nullptr; }
   if (gUnderUiVs != nullptr) { gUnderUiVs->Release(); gUnderUiVs = nullptr; }
   if (gUnderUiPs != nullptr) { gUnderUiPs->Release(); gUnderUiPs = nullptr; }
   if (gUnderUiRaster != nullptr) { gUnderUiRaster->Release(); gUnderUiRaster = nullptr; }
   if (gUnderUiDevice != nullptr) { gUnderUiDevice->Release(); gUnderUiDevice = nullptr; }
}

static void underui_release_scene()
{
   if (gUnderUiScene.rtv != nullptr) gUnderUiScene.rtv->Release();
   if (gUnderUiScene.texture != nullptr) gUnderUiScene.texture->Release();
   if (gUnderUiScene.depthView != nullptr) gUnderUiScene.depthView->Release();
   if (gUnderUiScene.depthTexture != nullptr) gUnderUiScene.depthTexture->Release();
   gUnderUiScene = UnderUiScene{};
   gUnderUiHaveScene = false;
   gUnderUiScenePresent = -1;
   gUnderUiGradedPresent = -1;
   gUnderUiSceneCount = 0;
   gUnderUiCompositePending = false;
   gUnderUiCompositePs = 0;
   gUnderUiRequestPending = false;
   gUnderUiPendingFrame = 0;
   gUnderUiPendingSince = 0;
}

static void underui_release_all()
{
   underui_release_scene();
   underui_release_views();
   underui_release_shared();
   underui_release_pipeline();
}

static void underui_set_ack(std::uintptr_t base, std::uint64_t size, std::uint64_t value)
{
   if (base == 0 || size < ::psbridge::kUnderUiAck + sizeof(std::uint64_t)) return;
   if (gUnderUiAckKnown && gUnderUiAckBase == base && gUnderUiAckValue == value) return;
   *reinterpret_cast<volatile std::uint64_t *>(base + ::psbridge::kUnderUiAck) = value;
   gUnderUiAckBase = base;
   gUnderUiAckValue = value;
   gUnderUiAckKnown = true;
}

static bool underui_requested(std::uintptr_t base, std::uint64_t size)
{
   if (base == 0 || size < ::psbridge::kUnderUiHeartbeat + sizeof(std::uint64_t)) return false;
   if (*reinterpret_cast<volatile std::uint64_t *>(base + ::psbridge::kUnderUi) == 0) {
      gUnderUiZeroBeatSince = 0;
      return false;
   }
   const std::uint64_t beat = *reinterpret_cast<volatile std::uint64_t *>(
      base + ::psbridge::kUnderUiHeartbeat);
   const ULONGLONG now = GetTickCount64();
   if (beat == 0) {
      // The switch is written before the first heartbeat.  An overlay that dies
      // in between would otherwise look fresh forever, so a zero beat is given
      // one grace period from the first frame it was seen.
      if (gUnderUiZeroBeatSince == 0) gUnderUiZeroBeatSince = now;
      return now - gUnderUiZeroBeatSince <= 500;
   }
   gUnderUiZeroBeatSince = 0;
   // The heartbeat is 100 ms; half a second is already five beats late.
   return !(now > beat && now - beat > 500);
}

static bool underui_ensure_pipeline(ID3D11Device *device)
{
   if (device == nullptr) return false;
   if (gUnderUiDevice == device) {
      device->Release();
      return gUnderUiDeferred != nullptr && gUnderUiVs != nullptr
         && gUnderUiPs != nullptr && gUnderUiRaster != nullptr;
   }
   underui_release_views();
   underui_release_shared();
   underui_release_pipeline();
   gUnderUiDevice = device;
   device->CreateVertexShader(g_underUiCopyVsBytes, sizeof(g_underUiCopyVsBytes),
      nullptr, &gUnderUiVs);
   device->CreatePixelShader(g_underUiCopyPsBytes, sizeof(g_underUiCopyPsBytes),
      nullptr, &gUnderUiPs);
   D3D11_RASTERIZER_DESC raster{};
   raster.FillMode = D3D11_FILL_SOLID;
   raster.CullMode = D3D11_CULL_NONE;
   raster.DepthClipEnable = TRUE;
   raster.ScissorEnable = TRUE;
   device->CreateRasterizerState(&raster, &gUnderUiRaster);
   device->CreateDeferredContext(0, &gUnderUiDeferred);
   const bool ready = gUnderUiDeferred != nullptr && gUnderUiVs != nullptr
      && gUnderUiPs != nullptr && gUnderUiRaster != nullptr;
   if (!ready) underui_release_pipeline();
   return ready;
}

static bool underui_ensure_shared(ID3D11Device *device, const UnderUiScene &scene)
{
   if (device == nullptr || scene.width == 0 || scene.height == 0
       || scene.depthWidth == 0 || scene.depthHeight == 0
       || scene.width > 16384 || scene.height > 16384
       || scene.depthWidth > 16384 || scene.depthHeight > 16384
       || scene.format == DXGI_FORMAT_UNKNOWN || scene.viewFormat == DXGI_FORMAT_UNKNOWN
       || scene.depthFormat == DXGI_FORMAT_UNKNOWN)
      return false;
   if (gUnderUiSharedColour != nullptr && gUnderUiColourMutex != nullptr
       && gUnderUiSharedDepth != nullptr && gUnderUiSharedDepthRtv != nullptr
       && gUnderUiSharedWidth == scene.width && gUnderUiSharedHeight == scene.height
       && gUnderUiSharedDepthWidth == scene.depthWidth
       && gUnderUiSharedDepthHeight == scene.depthHeight
       && gUnderUiSharedSceneColourFormat == scene.format
       && gUnderUiSharedSceneDepthFormat == scene.depthFormat
       && gUnderUiSharedViewFormat == scene.viewFormat)
      return true;

   underui_release_views();
   underui_release_shared();

   D3D11_TEXTURE2D_DESC colourDesc{};
   colourDesc.Width = scene.width;
   colourDesc.Height = scene.height;
   colourDesc.MipLevels = 1;
   colourDesc.ArraySize = 1;
   colourDesc.Format = scene.format;
   colourDesc.SampleDesc.Count = 1;
   colourDesc.Usage = D3D11_USAGE_DEFAULT;
   colourDesc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
   colourDesc.MiscFlags = D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX;
   DXGI_FORMAT colourFormat = scene.format;
   ID3D11Texture2D *colour = nullptr;
   HRESULT result = device->CreateTexture2D(&colourDesc, nullptr, &colour);
   if ((FAILED(result) || colour == nullptr) && scene.viewFormat != colourFormat) {
      if (colour != nullptr) { colour->Release(); colour = nullptr; }
      colourFormat = scene.viewFormat;
      colourDesc.Format = colourFormat;
      result = device->CreateTexture2D(&colourDesc, nullptr, &colour);
   }
   if (FAILED(result) || colour == nullptr) {
      if (colour != nullptr) colour->Release();
      return false;
   }
   IDXGIKeyedMutex *mutex = nullptr;
   if (FAILED(colour->QueryInterface(__uuidof(IDXGIKeyedMutex),
         reinterpret_cast<void **>(&mutex))) || mutex == nullptr) {
      colour->Release();
      return false;
   }
   IDXGIResource *resource = nullptr;
   HANDLE colourToken = nullptr;
   bool colourShared = false;
   if (SUCCEEDED(colour->QueryInterface(__uuidof(IDXGIResource),
         reinterpret_cast<void **>(&resource))) && resource != nullptr) {
      colourShared = SUCCEEDED(resource->GetSharedHandle(&colourToken)) && colourToken != nullptr;
      resource->Release();
   }
   if (!colourShared) {
      mutex->Release();
      colour->Release();
      return false;
   }

   // The shared depth is R32_TYPELESS on purpose: the engine views it as
   // R32_FLOAT, and the stub can CopyResource the client's typed D32_FLOAT
   // (same typeless family) into it.  Creating it typed and resolving a
   // single-sample source was the silent failure - ResolveSubresource needs a
   // multisampled source, so with a typed D32_FLOAT depth nothing was ever
   // written while ack still went 1.
   const DXGI_FORMAT depthFormat = DXGI_FORMAT_R32_TYPELESS;
   ID3D11Texture2D *depth = nullptr;
   ID3D11RenderTargetView *depthRtv = nullptr;
   {
      D3D11_TEXTURE2D_DESC depthDesc{};
      depthDesc.Width = scene.depthWidth;
      depthDesc.Height = scene.depthHeight;
      depthDesc.MipLevels = 1;
      depthDesc.ArraySize = 1;
      depthDesc.Format = depthFormat;
      depthDesc.SampleDesc.Count = 1;
      depthDesc.Usage = D3D11_USAGE_DEFAULT;
      depthDesc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
      depthDesc.MiscFlags = D3D11_RESOURCE_MISC_SHARED;
      result = device->CreateTexture2D(&depthDesc, nullptr, &depth);
      if (SUCCEEDED(result) && depth != nullptr) {
         D3D11_RENDER_TARGET_VIEW_DESC depthRtvDesc{};
         depthRtvDesc.Format = DXGI_FORMAT_R32_FLOAT;
         depthRtvDesc.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
         depthRtvDesc.Texture2D.MipSlice = 0;
         result = device->CreateRenderTargetView(depth, &depthRtvDesc, &depthRtv);
      }
      if (FAILED(result) || depth == nullptr || depthRtv == nullptr) {
         if (depthRtv != nullptr) { depthRtv->Release(); depthRtv = nullptr; }
         if (depth != nullptr) { depth->Release(); depth = nullptr; }
         mutex->Release();
         colour->Release();
         return false;
      }
   }
   resource = nullptr;
   HANDLE depthToken = nullptr;
   bool depthShared = false;
   if (SUCCEEDED(depth->QueryInterface(__uuidof(IDXGIResource),
         reinterpret_cast<void **>(&resource))) && resource != nullptr) {
      depthShared = SUCCEEDED(resource->GetSharedHandle(&depthToken)) && depthToken != nullptr;
      resource->Release();
   }
   if (!depthShared) {
      depthRtv->Release();
      depth->Release();
      mutex->Release();
      colour->Release();
      return false;
   }

   // The cache the copy-back samples.  Same shape and format as the shared
   // colour so one CopyResource fills it; not shared, because only this
   // process reads it.
   ID3D11Texture2D *graded = nullptr;
   ID3D11ShaderResourceView *gradedSrv = nullptr;
   {
      D3D11_TEXTURE2D_DESC gradedDesc = colourDesc;
      gradedDesc.MiscFlags = 0;
      gradedDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
      result = device->CreateTexture2D(&gradedDesc, nullptr, &graded);
      if (SUCCEEDED(result) && graded != nullptr) {
         D3D11_SHADER_RESOURCE_VIEW_DESC srv{};
         srv.Format = scene.viewFormat;
         srv.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
         srv.Texture2D.MipLevels = 1;
         result = device->CreateShaderResourceView(graded, &srv, &gradedSrv);
      }
   }
   if (FAILED(result) || gradedSrv == nullptr) {
      if (gradedSrv != nullptr) gradedSrv->Release();
      if (graded != nullptr) graded->Release();
      depthRtv->Release();
      depth->Release();
      mutex->Release();
      colour->Release();
      return false;
   }

   gUnderUiGraded = graded;
   gUnderUiGradedSrv = gradedSrv;
   gUnderUiGradedValid = false;

   gUnderUiSharedColour = colour;
   gUnderUiColourMutex = mutex;
   gUnderUiColourHandle = static_cast<std::uint64_t>(
      reinterpret_cast<std::uintptr_t>(colourToken));
   gUnderUiSharedColourFormat = colourFormat;
   gUnderUiSharedDepth = depth;
   gUnderUiSharedDepthRtv = depthRtv;
   gUnderUiDepthHandle = static_cast<std::uint64_t>(
      reinterpret_cast<std::uintptr_t>(depthToken));
   gUnderUiSharedDepthFormat = depthFormat;
   gUnderUiSharedSceneColourFormat = scene.format;
   gUnderUiSharedSceneDepthFormat = scene.depthFormat;
   gUnderUiSharedViewFormat = scene.viewFormat;
   gUnderUiSharedWidth = scene.width;
   gUnderUiSharedHeight = scene.height;
   gUnderUiSharedDepthWidth = scene.depthWidth;
   gUnderUiSharedDepthHeight = scene.depthHeight;
   return true;
}

static bool underui_ensure_views(ID3D11Device *device, UnderUiScene &scene)
{
   if (device == nullptr || gUnderUiSharedColour == nullptr || scene.texture == nullptr
       || scene.viewFormat == DXGI_FORMAT_UNKNOWN)
      return false;
   if (gUnderUiSceneRtv == nullptr || gUnderUiSceneRtvTexture != scene.texture
       || gUnderUiSceneRtvFormat != scene.viewFormat
       || gUnderUiSceneRtvSamples != scene.samples
       || gUnderUiSceneRtvWidth != scene.width
       || gUnderUiSceneRtvHeight != scene.height) {
      if (gUnderUiSceneRtv != nullptr) {
         gUnderUiSceneRtv->Release();
         gUnderUiSceneRtv = nullptr;
      }
      if (gUnderUiSceneRtvTexture != nullptr) {
         gUnderUiSceneRtvTexture->Release();
         gUnderUiSceneRtvTexture = nullptr;
      }
      D3D11_RENDER_TARGET_VIEW_DESC rtv{};
      rtv.Format = scene.viewFormat;
      if (scene.samples > 1) {
         rtv.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2DMS;
      } else {
         rtv.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
         rtv.Texture2D.MipSlice = 0;
      }
      if (FAILED(device->CreateRenderTargetView(scene.texture, &rtv, &gUnderUiSceneRtv))
          || gUnderUiSceneRtv == nullptr) {
         if (gUnderUiSceneRtv != nullptr) {
            gUnderUiSceneRtv->Release();
            gUnderUiSceneRtv = nullptr;
         }
         return false;
      }
      scene.texture->AddRef();
      gUnderUiSceneRtvTexture = scene.texture;
      gUnderUiSceneRtvFormat = scene.viewFormat;
      gUnderUiSceneRtvSamples = scene.samples;
      gUnderUiSceneRtvWidth = scene.width;
      gUnderUiSceneRtvHeight = scene.height;
   }
   return true;
}

static bool underui_copy_back(ID3D11DeviceContext *context)
{
   if (context == nullptr || gUnderUiDeferred == nullptr || gUnderUiVs == nullptr
       || gUnderUiPs == nullptr || gUnderUiRaster == nullptr
       || gUnderUiGradedSrv == nullptr || gUnderUiSceneRtv == nullptr)
      return false;
   const std::uint64_t *r = gUnderUiScene.rect;
   std::uint64_t left = r[0];
   std::uint64_t top = r[1];
   std::uint64_t right = r[2];
   std::uint64_t bottom = r[3];
   if (right <= left || bottom <= top || right > gUnderUiScene.width
       || bottom > gUnderUiScene.height) {
      left = 0;
      top = 0;
      right = gUnderUiScene.width;
      bottom = gUnderUiScene.height;
   }
   D3D11_VIEWPORT viewport{};
   viewport.TopLeftX = static_cast<FLOAT>(left);
   viewport.TopLeftY = static_cast<FLOAT>(top);
   viewport.Width = static_cast<FLOAT>(right - left);
   viewport.Height = static_cast<FLOAT>(bottom - top);
   viewport.MinDepth = 0.0f;
   viewport.MaxDepth = 1.0f;
   const D3D11_RECT scissor{static_cast<LONG>(left), static_cast<LONG>(top),
      static_cast<LONG>(right), static_cast<LONG>(bottom)};
   ID3D11RenderTargetView *targets[1] = {gUnderUiSceneRtv};
   ID3D11ShaderResourceView *views[1] = {gUnderUiGradedSrv};
   gUnderUiDeferred->OMSetRenderTargets(1, targets, nullptr);
   gUnderUiDeferred->RSSetViewports(1, &viewport);
   gUnderUiDeferred->RSSetScissorRects(1, &scissor);
   gUnderUiDeferred->RSSetState(gUnderUiRaster);
   gUnderUiDeferred->IASetInputLayout(nullptr);
   gUnderUiDeferred->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
   gUnderUiDeferred->VSSetShader(gUnderUiVs, nullptr, 0);
   gUnderUiDeferred->PSSetShader(gUnderUiPs, nullptr, 0);
   gUnderUiDeferred->PSSetShaderResources(0, 1, views);
   gUnderUiDeferred->OMSetBlendState(nullptr, nullptr, 0xFFFFFFFF);
   gUnderUiDeferred->OMSetDepthStencilState(nullptr, 0);
   gUnderUiDeferred->Draw(3, 0);
   ID3D11CommandList *list = nullptr;
   const bool recorded = SUCCEEDED(gUnderUiDeferred->FinishCommandList(FALSE, &list))
      && list != nullptr;
   if (list != nullptr) {
      if (recorded) context->ExecuteCommandList(list, TRUE);
      list->Release();
   }
   return recorded;
}

// Move a finished grade from the shared surface into the private cache.  Never
// waits: the overlay publishes done after releasing the key, and a busy key or
// an older done word simply means the result is collected on the next present.
static bool underui_collect_graded(ID3D11DeviceContext *context, std::uintptr_t base,
   std::uint64_t size)
{
   if (!gUnderUiRequestPending || context == nullptr || base == 0
       || size < ::psbridge::kUnderUiScene + 8 * sizeof(std::uint64_t)
       || gUnderUiSharedColour == nullptr || gUnderUiColourMutex == nullptr
       || gUnderUiGraded == nullptr)
      return false;
   auto *words = reinterpret_cast<volatile std::uint64_t *>(base + ::psbridge::kUnderUiScene);
   if (words[1] < gUnderUiPendingFrame) return false;
   if (gUnderUiColourMutex->AcquireSync(0, 0) != S_OK) return false;
   gUnderUiColourHeld = true;
   context->CopyResource(gUnderUiGraded, gUnderUiSharedColour);
   gUnderUiColourMutex->ReleaseSync(0);
   gUnderUiColourHeld = false;
   gUnderUiGradedValid = true;
   gUnderUiRequestPending = false;
   gUnderUiPendingFrame = 0;
   return true;
}

// Publish this frame's scene colour and depth to the overlay.  Only one
// request is in flight at a time: while the overlay is still rendering the
// previous frame the slot stays untouched and the client keeps showing the
// cached grade, so the client render thread never blocks on the chain.
static bool underui_publish_frame(ID3D11DeviceContext *context, std::uintptr_t base,
   std::uint64_t size)
{
   if (gUnderUiRequestPending || context == nullptr || base == 0
       || size < ::psbridge::kUnderUiScene + 8 * sizeof(std::uint64_t)
       || gUnderUiScene.rtv == nullptr || gUnderUiScene.texture == nullptr
       || gUnderUiScene.depthTexture == nullptr)
      return false;
   auto *words = reinterpret_cast<volatile std::uint64_t *>(base + ::psbridge::kUnderUiScene);
   if (words[7] == 0) return false;
   ID3D11Device *device = nullptr;
   gUnderUiScene.texture->GetDevice(&device);
   if (device == nullptr) return false;
   if (!underui_ensure_pipeline(device)) return false;
   if (!underui_ensure_shared(gUnderUiDevice, gUnderUiScene)) return false;
   if (!underui_ensure_views(gUnderUiDevice, gUnderUiScene)) return false;
   if (gUnderUiColourMutex == nullptr || gUnderUiSharedColour == nullptr
       || gUnderUiSharedDepth == nullptr)
      return false;
   if (gUnderUiColourMutex->AcquireSync(0, 0) != S_OK) return false;
   gUnderUiColourHeld = true;
   if (gUnderUiScene.samples > 1
       || gUnderUiScene.format != gUnderUiSharedColourFormat) {
      context->ResolveSubresource(gUnderUiSharedColour, 0, gUnderUiScene.texture, 0,
         gUnderUiSharedColourFormat);
   } else {
      context->CopyResource(gUnderUiSharedColour, gUnderUiScene.texture);
   }
   bool depthResolved = true;
   if (gUnderUiScene.depthSamples > 1) {
      // Multisampled depth has no D3D11 resolve; the shader pass writes the
      // R32_FLOAT view of the shared surface (the intentional MSAA combine).
      depthResolved = resolve_msaa_depth(context, gUnderUiScene.depthTexture,
         gUnderUiSharedDepthRtv, gUnderUiScene.depthWidth, gUnderUiScene.depthHeight);
   } else if (resolves_to_r32(gUnderUiScene.depthFormat)) {
      // Shared surface is R32_TYPELESS, the client's depth is in the same
      // family: CopyResource is the legal conversion.  A single-sample source is
      // never resolved - ResolveSubresource requires a multisampled one.
      context->CopyResource(gUnderUiSharedDepth, gUnderUiScene.depthTexture);
   } else {
      depthResolved = false;
   }
   if (!depthResolved) {
      gUnderUiColourMutex->ReleaseSync(0);
      gUnderUiColourHeld = false;
      return false;
   }
   // The overlay's scene worker reads the depth rect from kSceneViewport when
   // it picks up this request, so the engine can resample a smaller or
   // dynamic-resolution depth surface to the full composite size.
   publish_scene_viewport_rect(base, gUnderUiScene.depthRect);
   words[2] = gUnderUiColourHandle;
   words[3] = gUnderUiDepthHandle;
   words[4] = static_cast<std::uint64_t>(gUnderUiScene.width);
   words[5] = static_cast<std::uint64_t>(gUnderUiScene.height);
   words[6] = static_cast<std::uint64_t>(gUnderUiSharedColourFormat);
   const std::uint64_t request = words[0] + 1;
   words[0] = request;
   MemoryBarrier();
   gUnderUiColourMutex->ReleaseSync(0);
   gUnderUiColourHeld = false;
   gUnderUiRequestPending = true;
   gUnderUiPendingFrame = request;
   gUnderUiPendingSince = GetTickCount64();
   return true;
}

static void underui_record_scene(ID3D11RenderTargetView *rtv, ID3D11DepthStencilView *depth)
{
   if (rtv == nullptr || depth == nullptr) return;
   // The per-present reset (count, graded-present claim) happens at the top of
   // underui_om, before any bind of a new present can be graded.  Counting here
   // only records that this present has bound a scene target.
   ++gUnderUiSceneCount;
   if (gUnderUiScene.rtv == rtv && gUnderUiScene.depthView == depth && gUnderUiHaveScene) {
      // Dynamic resolution moves the viewport while the views stay the same, so
      // the rect is refreshed on every record; only the resource work is skipped.
      const std::uint64_t depthWidth = gUnderUiScene.depthWidth != 0
         ? gUnderUiScene.depthWidth : gUnderUiScene.width;
      const std::uint64_t depthHeight = gUnderUiScene.depthHeight != 0
         ? gUnderUiScene.depthHeight : gUnderUiScene.height;
      std::uint64_t rect[4] = {0, 0, depthWidth, depthHeight};
      scene_viewport_rect(depth, depthWidth, depthHeight, rect);
      if (rect[2] <= rect[0] || rect[3] <= rect[1]
          || rect[2] > depthWidth || rect[3] > depthHeight) {
         rect[0] = 0;
         rect[1] = 0;
         rect[2] = depthWidth;
         rect[3] = depthHeight;
      }
      for (int i = 0; i < 4; ++i) {
         gUnderUiScene.rect[i] = rect[i];
         gUnderUiScene.depthRect[i] = rect[i];
      }
      return;
   }
   if (gUnderUiScene.rtv != nullptr) gUnderUiScene.rtv->Release();
   if (gUnderUiScene.texture != nullptr) gUnderUiScene.texture->Release();
   if (gUnderUiScene.depthView != nullptr) gUnderUiScene.depthView->Release();
   if (gUnderUiScene.depthTexture != nullptr) gUnderUiScene.depthTexture->Release();
   gUnderUiScene = UnderUiScene{};
   gUnderUiHaveScene = false;
   D3D11_RENDER_TARGET_VIEW_DESC viewDesc{};
   rtv->GetDesc(&viewDesc);
   ID3D11Resource *resource = nullptr;
   rtv->GetResource(&resource);
   ID3D11Texture2D *texture = nullptr;
   ID3D11Texture2D *depthTexture = nullptr;
   if (resource != nullptr) {
      if (SUCCEEDED(resource->QueryInterface(__uuidof(ID3D11Texture2D),
             reinterpret_cast<void **>(&texture))) && texture != nullptr) {
         D3D11_TEXTURE2D_DESC desc{};
         texture->GetDesc(&desc);
         ID3D11Resource *depthResource = nullptr;
         depth->GetResource(&depthResource);
         if (depthResource != nullptr) {
            if (FAILED(depthResource->QueryInterface(__uuidof(ID3D11Texture2D),
                   reinterpret_cast<void **>(&depthTexture)))) {
               depthTexture = nullptr;
            }
            depthResource->Release();
         }
         D3D11_TEXTURE2D_DESC depthDesc{};
         if (depthTexture != nullptr) depthTexture->GetDesc(&depthDesc);
         if (desc.Width >= 640 && desc.Height >= 360 && desc.Width != desc.Height
             && viewDesc.Format != DXGI_FORMAT_UNKNOWN
             && depthTexture != nullptr && depthDesc.Width >= 640 && depthDesc.Height >= 360) {
            std::uint64_t rect[4] = {0, 0, depthDesc.Width, depthDesc.Height};
            scene_viewport_rect(depth, depthDesc.Width, depthDesc.Height, rect);
            if (rect[2] <= rect[0] || rect[3] <= rect[1]
                || rect[2] > depthDesc.Width || rect[3] > depthDesc.Height) {
               rect[0] = 0;
               rect[1] = 0;
               rect[2] = depthDesc.Width;
               rect[3] = depthDesc.Height;
            }
            rtv->AddRef();
            depth->AddRef();
            gUnderUiScene.rtv = rtv;
            gUnderUiScene.texture = texture;
            texture = nullptr;
            gUnderUiScene.format = desc.Format;
            gUnderUiScene.viewFormat = viewDesc.Format;
            gUnderUiScene.width = desc.Width;
            gUnderUiScene.height = desc.Height;
            gUnderUiScene.samples = desc.SampleDesc.Count;
            gUnderUiScene.rect[0] = rect[0];
            gUnderUiScene.rect[1] = rect[1];
            gUnderUiScene.rect[2] = rect[2];
            gUnderUiScene.rect[3] = rect[3];
            gUnderUiScene.depthRect[0] = rect[0];
            gUnderUiScene.depthRect[1] = rect[1];
            gUnderUiScene.depthRect[2] = rect[2];
            gUnderUiScene.depthRect[3] = rect[3];
            gUnderUiScene.depthView = depth;
            gUnderUiScene.depthTexture = depthTexture;
            depthTexture = nullptr;
            gUnderUiScene.depthFormat = depthDesc.Format;
            gUnderUiScene.depthWidth = depthDesc.Width;
            gUnderUiScene.depthHeight = depthDesc.Height;
            gUnderUiScene.depthSamples = depthDesc.SampleDesc.Count;
            gUnderUiHaveScene = true;
            // A resize or scene target recreation changes the shape of the
            // shared pair; abandon a request published for the old shape so the
            // new frame can publish instead of waiting for a reply it cannot use.
            if (gUnderUiRequestPending && gUnderUiSharedColour != nullptr
                && (gUnderUiSharedWidth != gUnderUiScene.width
                    || gUnderUiSharedHeight != gUnderUiScene.height
                    || gUnderUiSharedDepthWidth != gUnderUiScene.depthWidth
                    || gUnderUiSharedDepthHeight != gUnderUiScene.depthHeight)) {
               gUnderUiRequestPending = false;
               gUnderUiPendingFrame = 0;
               gUnderUiPendingSince = 0;
            }
            // Drop a cached copy-back RTV that still points at the previous
            // scene target; publish/ensure_views recreates it for this one.
            if (gUnderUiSceneRtvTexture != gUnderUiScene.texture) {
               if (gUnderUiSceneRtv != nullptr) {
                  gUnderUiSceneRtv->Release();
                  gUnderUiSceneRtv = nullptr;
               }
               if (gUnderUiSceneRtvTexture != nullptr) {
                  gUnderUiSceneRtvTexture->Release();
                  gUnderUiSceneRtvTexture = nullptr;
               }
            }
         }
      }
      resource->Release();
   }
   if (texture != nullptr) texture->Release();
   if (depthTexture != nullptr) depthTexture->Release();
}

// Replace the colour half of the recorded scene with the full-size display
// target the client binds after its scene pass; the depth stays the scene depth
// recorded for this present.  Roblox's post chain fills this pre-UI composite;
// grading it here means effects see the final post-processed image while the
// UI pass still draws on top ungraded.
static bool underui_record_composite(ID3D11RenderTargetView *rtv)
{
   if (rtv == nullptr || !gUnderUiHaveScene || gUnderUiScene.depthTexture == nullptr
       || gUnderUiScene.depthWidth < 640 || gUnderUiScene.depthHeight < 360)
      return false;
   D3D11_RENDER_TARGET_VIEW_DESC viewDesc{};
   rtv->GetDesc(&viewDesc);
   const DXGI_FORMAT format = viewDesc.Format;
   const bool display = (format == DXGI_FORMAT_R8G8B8A8_UNORM
      || format == DXGI_FORMAT_B8G8R8A8_UNORM
      || format == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB
      || format == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB);
   if (!display) return false;
   ID3D11Resource *resource = nullptr;
   rtv->GetResource(&resource);
   if (resource == nullptr) return false;
   ID3D11Texture2D *texture = nullptr;
   bool valid = false;
   D3D11_TEXTURE2D_DESC desc{};
   if (SUCCEEDED(resource->QueryInterface(__uuidof(ID3D11Texture2D),
          reinterpret_cast<void **>(&texture))) && texture != nullptr) {
      texture->GetDesc(&desc);
      valid = desc.Width == gUnderUiScene.depthWidth
         && desc.Height == gUnderUiScene.depthHeight;
   }
   resource->Release();
   if (!valid) {
      if (texture != nullptr) texture->Release();
      return false;
   }
   if (gUnderUiScene.rtv != nullptr) gUnderUiScene.rtv->Release();
   if (gUnderUiScene.texture != nullptr) gUnderUiScene.texture->Release();
   rtv->AddRef();
   gUnderUiScene.rtv = rtv;
   gUnderUiScene.texture = texture; // ownership transferred
   gUnderUiScene.format = desc.Format;
   gUnderUiScene.viewFormat = viewDesc.Format;
   gUnderUiScene.width = desc.Width;
   gUnderUiScene.height = desc.Height;
   gUnderUiScene.samples = desc.SampleDesc.Count;
   gUnderUiScene.rect[0] = 0;
   gUnderUiScene.rect[1] = 0;
   gUnderUiScene.rect[2] = desc.Width;
   gUnderUiScene.rect[3] = desc.Height;
   // A resize or composite target recreation changes the shape of the shared
   // pair; abandon a request published for the old shape so the new composite
   // can publish instead of waiting on a reply it cannot use.
   if (gUnderUiRequestPending && gUnderUiSharedColour != nullptr
       && (gUnderUiSharedWidth != gUnderUiScene.width
           || gUnderUiSharedHeight != gUnderUiScene.height
           || gUnderUiSharedDepthWidth != gUnderUiScene.depthWidth
           || gUnderUiSharedDepthHeight != gUnderUiScene.depthHeight)) {
      gUnderUiRequestPending = false;
      gUnderUiPendingFrame = 0;
      gUnderUiPendingSince = 0;
   }
   // Drop a cached copy-back RTV that still points at the previous target;
   // publish/ensure_views recreates it for the composite target.
   if (gUnderUiSceneRtvTexture != gUnderUiScene.texture) {
      if (gUnderUiSceneRtv != nullptr) {
         gUnderUiSceneRtv->Release();
         gUnderUiSceneRtv = nullptr;
      }
      if (gUnderUiSceneRtvTexture != nullptr) {
         gUnderUiSceneRtvTexture->Release();
         gUnderUiSceneRtvTexture = nullptr;
      }
   }
   return true;
}

// Runs in the PSSetShader detour: the first shader set after the composite
// target bind belongs to the composite pass itself; the second belongs to the
// UI pass and executes after the composite draw has filled the target.  Grade
// there, so Roblox's own post chain (AO, bloom, tonemap, AA) has finished and
// no UI has been drawn yet.
static void underui_ps_boundary(ID3D11DeviceContext *context)
{
   if (!gUnderUiCompositePending || !gUnderUiBridgeRequested || context == nullptr)
      return;
   if (context->GetType() != D3D11_DEVICE_CONTEXT_IMMEDIATE)
      return;
   if (++gUnderUiCompositePs < 2)
      return;
   gUnderUiCompositePending = false;
   const std::uintptr_t base = gUnderUiBridgeBase;
   const std::uint64_t size = gUnderUiBridgeSize;
   if (base == 0 || size == 0) return;
   const LONG presents = present_colour_count();
   if (gUnderUiGradedPresent == presents) return;
   if (InterlockedExchange(&gUnderUiGradedPresent, presents) == presents) return;
   bool ready = false;
   bool collected = false;
   __try {
      if (size >= ::psbridge::kUnderUiScene + 8 * sizeof(std::uint64_t)) {
         ready = *reinterpret_cast<volatile std::uint64_t *>(
            base + ::psbridge::kUnderUiScene + 7 * sizeof(std::uint64_t)) != 0;
      }
      if (ready) {
         if (gUnderUiRequestPending && gUnderUiPendingSince != 0
             && GetTickCount64() - gUnderUiPendingSince > kUnderUiPendingTimeoutMilliseconds) {
            // The overlay stopped answering a request (dropped acquire or a
            // missed service) while still advertising ready.  Expire the slot
            // so this frame can publish instead of starving the scene service.
            gUnderUiRequestPending = false;
            gUnderUiPendingFrame = 0;
            gUnderUiPendingSince = 0;
         }
         collected = underui_collect_graded(context, base, size);
         underui_publish_frame(context, base, size);
         if (collected && gUnderUiGradedValid) underui_set_ack(base, size, 1);
         // Paint the cached grade over the pre-UI composite only after
         // publishing the raw composite, so the next grade never re-grades a
         // graded image.  The UI pass then draws on top.
         if (gUnderUiGradedValid && gUnderUiAckValue != 0) {
            if (gUnderUiDevice != nullptr && gUnderUiScene.texture != nullptr
                && gUnderUiSceneRtvTexture != gUnderUiScene.texture) {
               (void)underui_ensure_views(gUnderUiDevice, gUnderUiScene);
            }
            underui_copy_back(context);
         }
      }
   } __except (EXCEPTION_EXECUTE_HANDLER) {
      collected = false;
      // A fault after the key was taken must not leave the client's shared
      // colour locked for the rest of the session: hand it back here.
      if (gUnderUiColourHeld && gUnderUiColourMutex != nullptr) {
         gUnderUiColourMutex->ReleaseSync(0);
         gUnderUiColourHeld = false;
      }
   }
   if (!ready) {
      InterlockedExchange(&gUnderUiGradedPresent, -1);
      underui_set_ack(base, size, 0);
      // Abandon a request the overlay cannot collect/service; otherwise a
      // ready=0 / resize transition leaves the single slot pending forever.
      gUnderUiRequestPending = false;
      gUnderUiPendingFrame = 0;
      gUnderUiPendingSince = 0;
   }
}

extern "C" __declspec(dllexport) void STDMETHODCALLTYPE DxCachePsHook(
   ID3D11DeviceContext *context, ID3D11PixelShader *shader,
   ID3D11ClassInstance *const *instances, UINT count)
{
   if (gShuttingDown == 0) {
      __try {
         underui_ps_boundary(context);
      } __except (EXCEPTION_EXECUTE_HANDLER) {
      }
   }
   const auto original = reinterpret_cast<SetShaderFn>(
      static_cast<std::uintptr_t>(gHostSeed.originalPs));
   if (original != nullptr) original(context, shader, instances, count);
}

static void underui_om(ID3D11DeviceContext *context, UINT count,
   ID3D11RenderTargetView *const *targets, ID3D11DepthStencilView *depth,
   std::uintptr_t base, std::uint64_t size, bool requested)
{
   // Deferred contexts only record: the keyed-mutex handshake runs immediately
   // while copies would land in a command list, so the whole service runs on
   // the immediate context only (same rule as the colour ring copy).
   if (context == nullptr || context->GetType() != D3D11_DEVICE_CONTEXT_IMMEDIATE)
      return;
   if (!requested) {
      gUnderUiBridgeRequested = false;
      gUnderUiCompositePending = false;
      if (gUnderUiRequestedLast) {
         gUnderUiRequestedLast = false;
         underui_release_all();
      }
      underui_set_ack(base, size, 0);
      return;
   }
   gUnderUiBridgeRequested = true;
   gUnderUiBridgeBase = base;
   gUnderUiBridgeSize = size;
   if (!gUnderUiRequestedLast) {
      gUnderUiRequestedLast = true;
      gUnderUiScenePresent = -1;
      gUnderUiGradedPresent = -1;
      gUnderUiSceneCount = 0;
      gUnderUiCompositePending = false;
      gUnderUiCompositePs = 0;
   }
   // Per-present state resets here, at the top of the OM path, so a depthless
   // bind before the new frame's first scene bind can never grade the previous
   // frame's target or allow a second grade in the same present.
   const LONG presents = present_colour_count();
   if (presents != gUnderUiScenePresent) {
      gUnderUiScenePresent = presents;
      gUnderUiGradedPresent = -1;
      gUnderUiSceneCount = 0;
      gUnderUiCompositePending = false;
      gUnderUiCompositePs = 0;
   }
   // A release (ring rebuild, resize, view recreation) invalidates whatever the
   // last ack stood for; the ack can only be written from here.
   const LONG generation = InterlockedCompareExchange(&gUnderUiReleaseGeneration, 0, 0);
   if (generation != gUnderUiAckGeneration) {
      gUnderUiAckGeneration = generation;
      underui_set_ack(base, size, 0);
   }
   if (is_frame_depth(depth, count, targets)) {
      gUnderUiCompositePending = false;
      gUnderUiCompositePs = 0;
      underui_record_scene(targets[0], depth);
      return;
   }
   if (depth != nullptr || !gUnderUiHaveScene) {
      gUnderUiCompositePending = false;
      return;
   }
   // A display-format full-size depthless bind after the scene pass is the
   // pre-UI composite target.  Any other bind clears the candidate; only the
   // last such bind before the PS calls is the one that gets graded.
   if (gUnderUiSceneCount < 1 || gUnderUiGradedPresent == presents) {
      gUnderUiCompositePending = false;
      return;
   }
   if (count == 1 && targets != nullptr && targets[0] != nullptr) {
      if (gUnderUiCompositePending && targets[0] == gUnderUiScene.rtv) {
         // The UI pass can re-bind the composite target before setting its
         // shader.  Keep the shader count so that shader is still recognised
         // as the UI boundary instead of restarting the sequence mid-UI.
         return;
      }
      if (underui_record_composite(targets[0])) {
         gUnderUiCompositePending = true;
         gUnderUiCompositePs = 0;
         return;
      }
   }
   gUnderUiCompositePending = false;
}
#pragma code_seg(pop)
// ---- measured camera -------------------------------------------------------
// The game's own camera, published into the bridge page for the overlay's
// camera-following effects.  Read-only: this is the same VisualEngine pointer and
// combined world-to-clip matrix the external depth path already walks
// (windows/external/MSExternalScene.cpp), read in-process because this image can
// dereference a pointer but may not open a process or a file.  A constant-buffer
// readback would be the build-independent route, but it means creating a staging
// buffer and mapping it on the client's render thread every sampled frame - GPU
// sync on the one thread this client has never tolerated a stall on.  Two reads
// against a static structure cost nothing by comparison.
// The RVAs move with the client build.  A stale one reads junk, every value
// below is validated, and a mismatch publishes nothing: the block stays invalid
// rather than carrying a plausible wrong camera.
constexpr std::uintptr_t kVisualEnginePointer = 0x8e87878;  // exe RVA -> VisualEngine* (0.751.0.7511602)
constexpr std::uintptr_t kVisualEngineViewMatrix = 0x1b0;   // 16 x f32 world-to-clip
// The pointer RVA and view-matrix offset move with the client build.  The
// injector delivers both from the offsets dump before the stub runs; the
// constants above are only the fallback for a build whose cache was not
// delivered.  When the delivered or fallback RVA stops validating, scan the
// image's writable data once for a pointer whose matrix passes camera_extract.
static std::uintptr_t gVisualEnginePointerRva = kVisualEnginePointer;
static std::uintptr_t gVisualEngineViewMatrix = kVisualEngineViewMatrix;
static bool gVisualEngineScanned = false;
constexpr std::uintptr_t kMinUserAddress = 0x10000;
constexpr std::uintptr_t kMaxUserAddress = 0x00007FFFFFFFFFFFULL;

// No CRT math: the stub's import table is part of what it is, so the root is one
// SSE instruction and the arctangent is a polynomial (error under 2e-4 rad).
static float camera_sqrt(float value)
{
   return _mm_cvtss_f32(_mm_sqrt_ss(_mm_set_ss(value)));
}

static float camera_atan(float value)
{
   if (!(value > 0.0f)) return 0.0f;
   const bool inverted = value > 1.0f;
   const float x = inverted ? 1.0f / value : value;
   const float x2 = x * x;
   float angle = x * (0.9998660f + x2 * (-0.3302995f + x2 * (0.1801410f
      + x2 * (-0.0851330f + x2 * 0.0208351f))));
   if (inverted) angle = 1.57079632679f - angle;
   return angle;
}

static bool camera_finite(float value)
{
   return value > -3.4e38f && value < 3.4e38f;
}

static float camera_dot(const float a[3], const float b[3])
{
   return a[0] * b[0] + a[1] * b[1] + a[2] * b[2];
}

static float camera_det(const float a[3], const float b[3], const float c[3])
{
   return a[0] * (b[1] * c[2] - b[2] * c[1])
      - a[1] * (b[0] * c[2] - b[2] * c[0])
      + a[2] * (b[0] * c[1] - b[1] * c[0]);
}

// Splits world-to-clip into the view 3x4 and the projection terms.  The clip
// convention is column-vector (clip = M * world), the one the external reader's
// projection probe already proved for this matrix.  The view rows are the
// camera's right, up and back axes; w = row3 . world is view depth, so row3 is
// the back axis up to its sign, and the sign is the one that makes the basis
// right-handed.  The projection is recovered from the same rows: its diagonal is
// the length of rows 0 and 1, and its z row is read off row 2.
static bool camera_extract(const float m[16], float out[17])
{
   for (int i = 0; i < 16; ++i)
      if (!camera_finite(m[i])) return false;

   const float row0[3] = {m[0], m[1], m[2]};
   const float row1[3] = {m[4], m[5], m[6]};
   const float row3[3] = {m[12], m[13], m[14]};
   const float len0 = camera_sqrt(camera_dot(row0, row0));
   const float len1 = camera_sqrt(camera_dot(row1, row1));
   const float len3 = camera_sqrt(camera_dot(row3, row3));
   if (!(len0 > 0.01f && len0 < 1000.0f)) return false;
   if (!(len1 > 0.01f && len1 < 1000.0f)) return false;
   // The w row is a unit view axis: a fourth row that is not unit-length is not
   // this matrix.
   if (!(len3 > 0.98f && len3 < 1.02f)) return false;

   float axis0[3], axis1[3], axis2[3];
   for (int i = 0; i < 3; ++i) {
      axis0[i] = row0[i] / len0;
      axis1[i] = row1[i] / len1;
   }
   // Row 3 is +/- the third basis row.  Pick the sign that makes (right, up,
   // back) right-handed, which is the only basis a view matrix is built from.
   const float sign = camera_det(axis0, axis1, row3) >= 0.0f ? 1.0f : -1.0f;
   for (int i = 0; i < 3; ++i) axis2[i] = sign * row3[i] / len3;
   if (!(camera_det(axis0, axis1, axis2) > 0.95f)) return false;

   // View translation, one component per row: row i = (axis_i, t_i).
   const float t0 = m[3] / len0;
   const float t1 = m[7] / len1;
   const float t2 = sign * m[15] / len3;
   float position[3];
   for (int i = 0; i < 3; ++i)
      position[i] = -(t0 * axis0[i] + t1 * axis1[i] + t2 * axis2[i]);
   for (int i = 0; i < 3; ++i)
      if (!camera_finite(position[i]) || position[i] < -1.0e7f || position[i] > 1.0e7f)
         return false;

   const float projX = len0;
   const float projY = len1;
   const float aspect = projY / projX;
   if (!(aspect > 0.05f && aspect < 20.0f)) return false;
   const float fov = 2.0f * camera_atan(1.0f / projY);
   const float fovDegrees = fov * 57.2957795f;
   if (!(fovDegrees > 5.0f && fovDegrees < 175.0f)) return false;

   // Projection z row: row2 = p22 * axis2 + p23 * (0,0,0,1).
   const float p22 = m[8] * axis2[0] + m[9] * axis2[1] + m[10] * axis2[2];
   const float p23 = m[11] - p22 * t2;
   // Near plane: the w row's sign fixes the handedness, so each depth range gives
   // one closed form, and exactly one plausible near plane is the only accepted
   // answer.  More than one means the matrix cannot be told apart; none means it
   // is not a perspective.
   const float nearCandidates[2] = {
      sign < 0.0f ? p23 / p22 : -p23 / p22,                // near maps to 0
      sign < 0.0f ? p23 / (1.0f + p22) : p23 / (1.0f - p22) // reversed depth
   };
   float nearPlane = 0.0f;
   int nearMatches = 0;
   for (int i = 0; i < 2; ++i) {
      const float candidate = nearCandidates[i];
      if (candidate > 0.0005f && candidate < 10.0f) {
         nearPlane = candidate;
         ++nearMatches;
      }
   }
   if (nearMatches != 1) return false;

   // Self-check, the same one the external projection probe uses: a point ten
   // units in front of the camera must land at w = 10 on the screen centre.
   const float forward[3] = {sign * axis2[0], sign * axis2[1], sign * axis2[2]};
   const float probe[3] = {position[0] + forward[0] * 10.0f,
      position[1] + forward[1] * 10.0f, position[2] + forward[2] * 10.0f};
   const float w = m[12] * probe[0] + m[13] * probe[1] + m[14] * probe[2] + m[15];
   const float x = m[0] * probe[0] + m[1] * probe[1] + m[2] * probe[2] + m[3];
   const float y = m[4] * probe[0] + m[5] * probe[1] + m[6] * probe[2] + m[7];
   if (!(w > 9.0f && w < 11.0f)) return false;
   if (!(x / w > -0.2f && x / w < 0.2f)) return false;
   if (!(y / w > -0.2f && y / w < 0.2f)) return false;

   for (int i = 0; i < 3; ++i) out[i] = axis0[i];
   out[3] = t0;
   for (int i = 0; i < 3; ++i) out[4 + i] = axis1[i];
   out[7] = t1;
   for (int i = 0; i < 3; ++i) out[8 + i] = axis2[i];
   out[11] = t2;
   out[12] = projX;
   out[13] = projY;
   out[14] = nearPlane;
   out[15] = fov;
   out[16] = aspect;
   return true;
}

static bool camera_readable(const void *address)
{
   MEMORY_BASIC_INFORMATION info{};
   if (VirtualQuery(address, &info, sizeof(info)) != sizeof(info)) return false;
   if (info.State != MEM_COMMIT) return false;
   if ((info.Protect & (PAGE_NOACCESS | PAGE_GUARD)) != 0) return false;
   return true;
}

// One-time scan of the image's writable data for the VisualEngine global.  The
// object's first word is a vtable inside the image and its +0x1b0 matrix must
// pass camera_extract, which is strict enough to make the hit unique.
static bool camera_discover_visual_engine_rva(std::uintptr_t moduleBase,
   std::uintptr_t viewMatrixOffset)
{
   const auto *dos = reinterpret_cast<const IMAGE_DOS_HEADER *>(moduleBase);
   if (dos->e_magic != IMAGE_DOS_SIGNATURE || dos->e_lfanew <= 0
       || dos->e_lfanew > 0x1000) return false;
   const auto *nt = reinterpret_cast<const IMAGE_NT_HEADERS64 *>(moduleBase + dos->e_lfanew);
   if (nt->Signature != IMAGE_NT_SIGNATURE
       || nt->OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR64_MAGIC) return false;
   const std::uintptr_t imageEnd = moduleBase + nt->OptionalHeader.SizeOfImage;
   const auto *sections = IMAGE_FIRST_SECTION(nt);
   for (WORD index = 0; index < nt->FileHeader.NumberOfSections; ++index) {
      const IMAGE_SECTION_HEADER &section = sections[index];
      if ((section.Characteristics & IMAGE_SCN_MEM_WRITE) == 0
          || (section.Characteristics & IMAGE_SCN_MEM_EXECUTE) != 0) continue;
      const std::uintptr_t size = section.Misc.VirtualSize;
      if (size < 8 || size > 64u * 1024u * 1024u) continue;
      const std::uintptr_t start = moduleBase + section.VirtualAddress;
      const std::uintptr_t end = start + size;
      for (std::uintptr_t address = (start + 7) & ~static_cast<std::uintptr_t>(7);
           address + 8 <= end; address += 8) {
         const std::uintptr_t candidate =
            *reinterpret_cast<const volatile std::uintptr_t *>(address);
         if (candidate < kMinUserAddress || candidate > kMaxUserAddress
             || (candidate & 7) != 0) continue;
         if (!camera_readable(reinterpret_cast<const void *>(candidate))) continue;
         const std::uintptr_t vtable =
            *reinterpret_cast<const volatile std::uintptr_t *>(candidate);
         if (vtable < moduleBase || vtable >= imageEnd) continue;
         if (!camera_readable(reinterpret_cast<const void *>(
                candidate + viewMatrixOffset))) continue;
         float vp[16];
         const volatile float *source = reinterpret_cast<const volatile float *>(
            candidate + viewMatrixOffset);
         for (int i = 0; i < 16; ++i) vp[i] = source[i];
         float out[17];
         if (camera_extract(vp, out)) {
            gVisualEnginePointerRva = address - moduleBase;
            return true;
         }
      }
   }
   return false;
}

// Reads the matrix and accepts either storage order: a row-major world-to-clip
// validates as it is, a column-major one validates once transposed.  Anything
// else publishes nothing.
static bool camera_capture(float out[17])
{
   const std::uintptr_t moduleBase =
      reinterpret_cast<std::uintptr_t>(GetModuleHandleW(nullptr));
   if (moduleBase == 0) return false;
   std::uintptr_t pointerRva = gVisualEnginePointerRva;
   std::uintptr_t viewMatrixOffset = gVisualEngineViewMatrix;
   {
      std::uint64_t bridgeBase = 0;
      std::uint64_t bridgeSize = 0;
      if (dsv_base_size(&bridgeBase, &bridgeSize) != 0
          && bridgeSize >= ::psbridge::kVisualEngineRva + sizeof(std::uint64_t)) {
         const std::uint64_t delivered = *reinterpret_cast<volatile const std::uint64_t *>(
            static_cast<std::uintptr_t>(bridgeBase) + ::psbridge::kVisualEngineRva);
         if (delivered >= 0x1000 && delivered < 0x10000000) {
            pointerRva = static_cast<std::uintptr_t>(delivered);
            if (bridgeSize >= ::psbridge::kVisualEngineViewMatrix + sizeof(std::uint64_t)) {
               const std::uint64_t deliveredMatrix =
                  *reinterpret_cast<volatile const std::uint64_t *>(
                     static_cast<std::uintptr_t>(bridgeBase)
                     + ::psbridge::kVisualEngineViewMatrix);
               if (deliveredMatrix >= 0x40 && deliveredMatrix < 0x4000
                   && (deliveredMatrix & 7) == 0) {
                  viewMatrixOffset = static_cast<std::uintptr_t>(deliveredMatrix);
                  gVisualEngineViewMatrix = viewMatrixOffset;
               }
            }
         }
      }
   }
   for (int attempt = 0; attempt < 2; ++attempt) {
      std::uintptr_t visualEngine = 0;
      __try {
         visualEngine = *reinterpret_cast<const std::uintptr_t *>(
            moduleBase + pointerRva);
      } __except (EXCEPTION_EXECUTE_HANDLER) {
         visualEngine = 0;
      }
      if (visualEngine >= kMinUserAddress && visualEngine <= kMaxUserAddress
          && (visualEngine & 7) == 0) {
         float vp[16];
         bool read = false;
         __try {
            const volatile float *source = reinterpret_cast<const volatile float *>(
               visualEngine + viewMatrixOffset);
            for (int i = 0; i < 16; ++i) vp[i] = source[i];
            read = true;
         } __except (EXCEPTION_EXECUTE_HANDLER) {
            read = false;
         }
         if (read) {
            if (camera_extract(vp, out)) return true;
            float transposed[16];
            for (int r = 0; r < 4; ++r)
               for (int c = 0; c < 4; ++c)
                  transposed[r * 4 + c] = vp[c * 4 + r];
            if (camera_extract(transposed, out)) return true;
         }
      }
      if (attempt == 0 && !gVisualEngineScanned) {
         gVisualEngineScanned = true;
         if (camera_discover_visual_engine_rva(moduleBase, viewMatrixOffset)) {
            pointerRva = gVisualEnginePointerRva;
            continue;
         }
      }
      break;
   }
   return false;
}

// Publishes the camera block.  The 17 floats are bracketed by an odd sequence
// while writing and an even one after, so a reader that sees an even value on
// both sides of its copy holds a whole block.  invalid only clears the valid
// word: the sequence stays even and no float is touched.
static void camera_publish(std::uintptr_t base, std::uint64_t size,
   const float values[17], bool valid)
{
   if (base == 0 || size < ::psbridge::kCameraWanted + sizeof(std::uint64_t)) return;
   auto *validWord = reinterpret_cast<volatile std::uint64_t *>(base + ::psbridge::kCameraValid);
   if (!valid) {
      *validWord = 0;
      return;
   }
   auto *sequence = reinterpret_cast<volatile std::uint64_t *>(
      base + ::psbridge::kCameraSequence);
   *sequence = *sequence + 1;
   MemoryBarrier();   // odd, before any float lands
   auto *out = reinterpret_cast<volatile float *>(base + ::psbridge::kCamera);
   for (int i = 0; i < 17; ++i) out[i] = values[i];
   MemoryBarrier();
   *validWord = 1;
   *reinterpret_cast<volatile std::uint64_t *>(base + ::psbridge::kCameraTick) =
      GetTickCount64();
   MemoryBarrier();   // every field is visible before the sequence goes even
   *sequence = *sequence + 1;
}

// Runs on the client's render thread at the scene bind, and only while the
// overlay asks for the camera.  With the flag clear it costs one shared-page
// read; the block is cleared once on the falling edge so a stale camera never
// outlives the consumer that wanted it.
static void camera_service(ID3D11DepthStencilView *depth, UINT count,
   ID3D11RenderTargetView *const *targets)
{
   std::uintptr_t base = 0;
   std::uint64_t size = 0;
   if (dsv_base_size(&base, &size) == 0) return;
   if (size < ::psbridge::kCameraWanted + sizeof(std::uint64_t)) return;
   const std::uint64_t wanted = *reinterpret_cast<volatile std::uint64_t *>(
      base + ::psbridge::kCameraWanted);
   static bool requestedLast = false;
   if (wanted == 0) {
      if (requestedLast) {
         requestedLast = false;
         camera_publish(base, size, nullptr, false);
      }
      return;
   }
   requestedLast = true;
   // Only the scene bind: the same depth-and-colour pair the scene recording
   // accepts, never a shadow pass or a post-process target.
   if (!is_frame_depth(depth, count, targets)) return;
   // At most one capture per frame edge, and never twice in one millisecond.
   const ULONGLONG now = GetTickCount64();
   static ULONGLONG lastTick = 0;
   static LONG lastPresent = -1;
   const LONG presents = present_colour_count();
   if (presents == lastPresent && now - lastTick < 16) return;
   lastPresent = presents;
   lastTick = now;
   float values[17];
   if (!camera_capture(values)) {
      // A single torn/rejected view-matrix read must not flip the published
      // block to invalid and back (that reads as a camera-reset flash). Leave
      // the last valid block in place; the overlay's 500 ms freshness check
      // still drops a camera that stays unavailable.
      return;
   }
   camera_publish(base, size, values, true);
}

// Exported so the host can write its address into slot 34 without creating a
// thread in the client: every remote-thread attempt from this image has been
// accepted and never executed, so the install is done from outside.
static void ensure_function_table();
// Borrowed from the OM bind: the one place this image sees the client's own
// immediate context.  AddRef once, released at stop.
static ID3D11DeviceContext *gPresentContext = nullptr;

// One body for both OM slots, with the forwarding call kept to the arity of the
// slot that was hooked.  Calling the eight-argument UAV original from the
// four-argument OMSetRenderTargets slot reads whatever sits past the four real
// arguments as the UAV list - a garbage uavCount and pointer pair on every
// client bind.
template <bool IsUav>
static void om_record_body(ID3D11DeviceContext *context, UINT count,
   ID3D11RenderTargetView *const *targets, ID3D11DepthStencilView *depth,
   UINT firstUav, UINT uavCount, ID3D11UnorderedAccessView *const *uavs,
   const UINT *counts)
{
   if (gShuttingDown != 0) {
      if constexpr (IsUav) {
         auto forward = gOriginalOmRecord;
         if (forward == nullptr && gHostSeed.originalOm != 0)
            forward = reinterpret_cast<OMSetRenderTargetsAndUAVsFn>(gHostSeed.originalOm);
         if (forward != nullptr)
            forward(context, count, targets, depth, firstUav, uavCount, uavs, counts);
      } else {
         auto forward = gOriginalOmRecordSet;
         if (forward == nullptr && gHostSeed.originalOm != 0)
            forward = reinterpret_cast<OMSetRenderTargetsFn>(gHostSeed.originalOm);
         if (forward != nullptr) forward(context, count, targets, depth);
      }
      return;
   }
   ensure_function_table();
   // ---- MV's route: the copied swapchain table, Present redirected ----------
   // Copy the chain's method table, point its Present slot at our body, and flip
   // the object to the copy.  That is the whole of MV's client-side hook, and it
   // is installed from this export because it is the only entry that runs here.
   // Nothing else of the client's is written: no vtable page, no code, no OM slot.
   void *liveChain = gHostSeed.swapchain != 0
      ? reinterpret_cast<void *>(static_cast<std::uintptr_t>(gHostSeed.swapchain))
      : gBringupSwapchain;
   if (liveChain != nullptr && gSwapchainTable == nullptr && gAttachTriedSwap != liveChain) {
      gAttachTriedSwap = liveChain;
      __try {
         attach_swapchain(static_cast<IDXGISwapChain *>(liveChain));
      } __except (EXCEPTION_EXECUTE_HANDLER) {
      }
   }
   if (gPresentContext == nullptr && context != nullptr) {
      context->AddRef();
      InterlockedExchangePointer(reinterpret_cast<void **>(&gPresentContext), context);
   }
   // These words are read by the host only for diagnostics/offset dumps; plain
   // stores replace a lock prefix on every render-target bind.  The count stays
   // atomic because it is a progress signal the host polls.
   gOmRecordDsv = static_cast<void *>(depth);
   ++gOmRecordCount;
   // The live table and its clear entry, read off the context the client handed
   // us.  Slot 34 is this body once the host has patched, so the forward target
   // comes from the saved original, never from the table.
   if (context != nullptr) {
      void **liveTable = *reinterpret_cast<void ***>(context);
      if (liveTable != nullptr) {
         void *clear = liveTable[kOmClearSlot];
         if (gOmTable != static_cast<void *>(liveTable) || gOmClear != clear) {
            gOmTable = static_cast<void *>(liveTable);
            gOmClear = clear;
         }
      }
   }
   OMSetRenderTargetsAndUAVsFn original8 = nullptr;
   OMSetRenderTargetsFn original4 = nullptr;
   if constexpr (IsUav) {
      original8 = gOriginalOmRecord;
      if (original8 == nullptr && gHostSeed.originalOm != 0)
         original8 = reinterpret_cast<OMSetRenderTargetsAndUAVsFn>(gHostSeed.originalOm);
      if (original8 != nullptr && gOmForward != reinterpret_cast<void *>(original8))
         gOmForward = reinterpret_cast<void *>(original8);
   } else {
      original4 = gOriginalOmRecordSet;
      if (original4 == nullptr && gHostSeed.originalOm != 0)
         original4 = reinterpret_cast<OMSetRenderTargetsFn>(gHostSeed.originalOm);
      if (original4 != nullptr && gOmForward != reinterpret_cast<void *>(original4))
         gOmForward = reinterpret_cast<void *>(original4);
   }
   publish_om_record();
   record_dsv(context, depth, count, targets);
   // Measured camera, while the overlay asks for it: one scene-bind publish per
   // frame, nothing at all when the flag is clear.  Guarded like every other
   // block here, so a stale pointer costs a frame of camera, never the client.
   __try {
      camera_service(depth, count, targets);
   } __except (EXCEPTION_EXECUTE_HANDLER) {
   }
   // Once a view has been published it stays the published one, so a frame that
   // binds it without a matching colour target does not drop the handoff.  The
   // gate reads the client's own view and target pointers, so it is guarded as
   // well - a wild pointer there is the one way this hook could fault before it
   // reaches the guarded block below.
   bool publishNow = false;
   std::uint64_t frameArea = 0;
   // A sustained smaller frame target is the new truth.  The "largest wins" pin
   // exists so a shadow or effect target cannot replace the frame's depth, but
   // it also refused the frame itself after an un-fullscreen, and going back to
   // fullscreen was the only way out.  A frame target that stays smaller for a
   // long run is a resize, not a cascade.
   static std::uint64_t smallerFrameBinds = 0;
   __try {
      // Keep the original predicate order: the downsize counter resets only
      // when the bound view also matches the frame target, which matters when
      // the client alternates the old published view with a resized one.
      const bool frame = is_frame_depth(depth, count, targets);
      publishNow = frame || (depth != nullptr
         && (depth == gPublishedView || is_best_view(depth)));
      if (frame) {
         std::uint64_t width = 0, height = 0, format = 0;
         if (cached_texture_shape(depth, gDepthShapeCache, &width, &height, &format)) {
            frameArea = width * height;
            // A smaller target must never replace the frame's own depth, so the
            // largest one seen wins and stays until a larger one appears (a
            // resolution change), never a cascade that happened to bind later.
            if (depth != gPublishedView && frameArea < gBestArea) {
               if (++smallerFrameBinds < 120) {
                  publishNow = false;
               } else {
                  smallerFrameBinds = 0;
                  gPublishedView = nullptr;
                  gBestArea = 0;
               }
            } else {
               smallerFrameBinds = 0;
            }
         }
      }
   } __except (EXCEPTION_EXECUTE_HANDLER) {
      publishNow = false;
   }
   const bool alreadyPaired = publishNow && gPresentColourLive != 0 && depth == gPublishedView
      && present_colour_count() == present_pair_count();
   if (alreadyPaired) {
      // This present's pair was published on an earlier OM bind with this same
      // depth view; the rest of the frame's binds have nothing left to do.
      gColourAfterFrameBind = true;
   } else if (publishNow) {
      gPublishedView = depth;
      if (frameArea > gBestArea) gBestArea = frameArea;
      const std::uintptr_t page = static_cast<std::uintptr_t>(
         gHostSeed.bridgeBase != 0 ? gHostSeed.bridgeBase : gBridge.base);
      // 0 (an untouched page) means the GPU path: it is the shape that should
      // run when nobody has chosen.  3 is count-only, the baseline for the
      // frame-rate measurement; 2 adds the CPU readback on top of the GPU copy.
      const std::uint64_t raw = page != 0 ? gpu_mode(page) : 0;
      const std::uint64_t mode = raw == 0 ? 1 : raw;
      // Everything below runs on the client's render thread, so a fault in our
      // own copy would take the game down with it.  The forward call is outside
      // the guard: whatever happens in here, the client's own bind still runs.
      __try {
         // The scene viewport, for dynamic resolution, must come from somewhere
         // that is not this context: querying the immediate context from inside
         // one of its own hooked methods crashed the client twice.  The crop
         // below stays dormant until the viewport is delivered another way.
         // Depth is always published at the bind: that is the route that has
         // worked in every session.  The Present copy can add a same-frame depth
         // later, but it must never be the only source.
         // One depth copy per frame, at the frame boundary the colour copy uses:
         // the first bind after a present.  Copying on every bind made the newest
         // depth the last bind of the frame - after rendering - while the colour was
         // still the previous present, so the two were a frame apart no matter what
         // frame number they carried.
         // One pair per frame, but not one attempt per frame: a transient
         // failure (busy colour slot, shape wait/rebuild, exception) is retried
         // on later OM binds of the same present until the pair lands or the
         // next Present starts a new frame.
         static LONG copiedPresents = 0;
         // Before the first Present there is no colour pair yet: depth alone keeps
         // the early frames alive.
         {
            const LONG framePresents = present_colour_count();
            static LONG depthPresents = -1;
            if (mode != 3 && framePresents == 0 && framePresents != depthPresents) {
               depthPresents = framePresents;
               bool copied = false;
               __try { copied = gpu_copy_depth(context, depth, 0); } __except (EXCEPTION_EXECUTE_HANDLER) { copied = false; }
               if (copied) {
                  gGpuPublishedSlot = 0;
                  publish_gpu_handoff(page);
               }
            }
         }
         // One pair per frame: the colour buffer presented at the previous
         // Present and the depth bound at this boundary are the same finished
         // frame, into ring slot N.  Both surfaces are plain shared and the
         // publish names both handles, so the overlay samples one client frame
         // without any cross-process key wait (the pair gate throttled the
         // producer and collapsed fps - docs/re/2026-12-02-client-colour.md).
         {
            const LONG presents = present_colour_count();
            IDXGISwapChain *presenting =
               static_cast<IDXGISwapChain *>(presenting_swapchain());
            if (mode != 3 && presenting != nullptr && presents > 0
                && presents != copiedPresents) {
               unsigned colourSlot = 0;
               unsigned depthSlot = 0;
               std::uint64_t seen = 0;
               std::uint64_t viewport[4] = {0, 0, 0, 0};
               bool paired = false;
               __try {
                  paired = copy_presented_colour(presenting, context, depth, &colourSlot,
                     &depthSlot, &seen, viewport);
               } __except (EXCEPTION_EXECUTE_HANDLER) {
                  paired = false;
               }
               if (paired) {
                  gGpuPublishedSlot = depthSlot;
                  publish_gpu_handoff(page);
                  publish_scene_viewport_rect(page, viewport);
                  publish_colour_handoff(page, colourSlot);
                  publish_colour_source(page, 2);
                  ++gColourFrames;
                  copiedPresents = presents;
                  InterlockedExchange(&gPresentColourLive, 1);
                  gPairedPresents.store(presents, std::memory_order_relaxed);
                  note_colour_stage(13, seen);
               }
            }
         }
         gColourAfterFrameBind = true;
         publish_colour_sync(page);
         const bool shared = gGpuToken[0] != nullptr;
         if (mode == 2) sample_depth_probe(context, depth);
         // The staging readback is the fallback for a host with no shared surface,
         // so it is skipped once the handoff exists: it allocates and maps a
         // full-size staging texture, and that is the most expensive thing here.
         if (!shared) sample_depth_thumb(context, depth);
      } __except (EXCEPTION_EXECUTE_HANDLER) {
         // Nothing to report: the frame still renders and the next bind retries.
      }
   }
   // Colour on every OM call, not only the frame bind: the composite/UI pass is
   // a later bind whose target is the display-format one, and that is the frame
   // that carries the interface and display gamma.  Its own guard keeps a fault
   // there from suppressing the client's forward call.
   __try {
      gpu_copy_colour(context, (count != 0 && targets != nullptr) ? targets[0] : nullptr);
   } __except (EXCEPTION_EXECUTE_HANDLER) {
   }
   __try {
      std::uint64_t underBase = 0;
      std::uint64_t underSize = 0;
      dsv_base_size(&underBase, &underSize);
      const bool underRequested = underui_requested(
         static_cast<std::uintptr_t>(underBase), underSize);
      underui_om(context, count, targets, depth, static_cast<std::uintptr_t>(underBase),
         underSize, underRequested);
   } __except (EXCEPTION_EXECUTE_HANDLER) {
   }
   if constexpr (IsUav) {
      if (original8 != nullptr)
         original8(context, count, targets, depth, firstUav, uavCount, uavs, counts);
   } else {
      if (original4 != nullptr) original4(context, count, targets, depth);
   }
}

extern "C" __declspec(dllexport) void STDMETHODCALLTYPE DxCacheOmRecord(
   ID3D11DeviceContext *context, UINT count, ID3D11RenderTargetView *const *targets,
   ID3D11DepthStencilView *depth, UINT firstUav, UINT uavCount,
   ID3D11UnorderedAccessView *const *uavs, const UINT *counts)
{
   om_record_body<true>(context, count, targets, depth, firstUav, uavCount, uavs, counts);
}

extern "C" __declspec(dllexport) void STDMETHODCALLTYPE DxCacheOmRecordSet(
   ID3D11DeviceContext *context, UINT count, ID3D11RenderTargetView *const *targets,
   ID3D11DepthStencilView *depth)
{
   om_record_body<false>(context, count, targets, depth, 0, 0, nullptr, nullptr);
}

// Both OM slots on the immediate context's live table, each with the body that
// matches its signature, so whichever slot the client calls is captured and
// forwarded with real arguments.
static bool install_om_record(ID3D11DeviceContext *context)
{
   if (context == nullptr) return false;
   void **object = *reinterpret_cast<void ***>(context);
   if (object == nullptr) return false;
   bool set = true;
   if (object[kOMSetSlot] == reinterpret_cast<void *>(&DxCacheOmRecordSet)) {
      // patchom already placed the slot hook and seeded the real module entry;
      // never read our own address back as the forward target.
      if (gOriginalOmRecordSet == nullptr && gHostSeed.originalOm != 0)
         gOriginalOmRecordSet = reinterpret_cast<OMSetRenderTargetsFn>(gHostSeed.originalOm);
   } else {
      set = patch_live_slot(object, kOMSetSlot,
         reinterpret_cast<void *>(&DxCacheOmRecordSet),
         reinterpret_cast<void **>(&gOriginalOmRecordSet));
   }
   bool uav = true;
   if (object[kOMSetUAVSlot] == reinterpret_cast<void *>(&DxCacheOmRecord)) {
      if (gOriginalOmRecord == nullptr && gHostSeed.originalOm != 0
          && gHostSeed.originalOm != reinterpret_cast<std::uint64_t>(&DxCacheOmRecord))
         gOriginalOmRecord = reinterpret_cast<OMSetRenderTargetsAndUAVsFn>(gHostSeed.originalOm);
   } else {
      uav = patch_live_slot(object, kOMSetUAVSlot,
         reinterpret_cast<void *>(&DxCacheOmRecord),
         reinterpret_cast<void **>(&gOriginalOmRecord));
   }
   return set || uav;
}

// ---- colour at Present -----------------------------------------------------
// The composited target we copy from the OM call is only a relative of the
// presented frame.  This is the depth strategy applied to colour: one live slot
// in the swapchain's own table, a body that copies the presented buffer and
// then forwards.  No vptr flip, no copied table.
static HRESULT(STDMETHODCALLTYPE *gOriginalPresentColour)(IDXGISwapChain *, UINT, UINT) = nullptr;

// The immediate context is borrowed from the OM bind, which is the one place
// this image sees the client's own context.  AddRef once, release at stop.


// A manually mapped image is absent from the loader's module list, so the
// system holds no function table for it.  Any exception inside a __try block
// then has no unwind data: the dispatcher cannot walk the frame and the process
// dies with a stack-cookie fastfail (c0000409), which is what took the client
// down on the first hooked Present.  Register the image's own .pdata once.
static bool gFunctionTableRegistered = false;

static void ensure_function_table()
{
   if (gFunctionTableRegistered) return;
   static volatile LONG registered = 0;
   if (InterlockedCompareExchange(&registered, 1, 0) != 0) return;
   std::uintptr_t base = reinterpret_cast<std::uintptr_t>(&ensure_function_table) & ~0xFFFFull;
   for (int step = 0; step < 32 && base != 0; ++step, base -= 0x10000) {
      MEMORY_BASIC_INFORMATION info{};
      if (VirtualQuery(reinterpret_cast<const void *>(base), &info, sizeof(info)) == 0
          || info.State != MEM_COMMIT || (info.Protect & PAGE_NOACCESS) != 0
          || (info.Protect & PAGE_GUARD) != 0) {
         continue;
      }
      const auto *dos = reinterpret_cast<const IMAGE_DOS_HEADER *>(base);
      if (dos->e_magic != IMAGE_DOS_SIGNATURE || dos->e_lfanew <= 0
          || dos->e_lfanew > 0x1000) {
         continue;
      }
      const auto *nt = reinterpret_cast<const IMAGE_NT_HEADERS64 *>(base + dos->e_lfanew);
      if (nt->Signature != IMAGE_NT_SIGNATURE
          || nt->OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR64_MAGIC) {
         continue;
      }
      const auto &entry = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXCEPTION];
      if (entry.VirtualAddress == 0
          || entry.Size < sizeof(RUNTIME_FUNCTION)
          || entry.Size > 0x40000) {
         return;
      }
      RtlAddFunctionTable(
         reinterpret_cast<PRUNTIME_FUNCTION>(base + entry.VirtualAddress),
         entry.Size / sizeof(RUNTIME_FUNCTION), base);
      gFunctionTableRegistered = true;
      return;
   }
}

// The body of the Present hook.  It must not create anything: no texture, no
// device, no context.  This runs inside the client's Present, under dxgi's own
// locks, and creating a shared resource there is what ended the client on the
// first hooked frame.  The ring is created on the OM path, outside Present, and
// this body only copies into it.
static void write_pair_debug(std::uintptr_t page)
{
   auto *debug = reinterpret_cast<volatile std::uint64_t *>(page + ::psbridge::kPairDebug);
   debug[0] = gPairDebugChoice;
   debug[1] = gPairDebugChanges;
}

static bool copy_presented_colour(IDXGISwapChain *swap, ID3D11DeviceContext *depthContext,
   ID3D11DepthStencilView *depth, unsigned *outColourSlot, unsigned *outDepthSlot,
   std::uint64_t *outSeen, std::uint64_t outViewport[4])
{
   if (swap == nullptr) return false;
   // From the first Present on, the OM path stops publishing: one producer only.
   InterlockedExchange(&gPresentColourArmed, 1);
   // The colour copy stays on the context the Present path borrowed, exactly as
   // before; depth uses the context this OM bind arrived on.
   ID3D11DeviceContext *context = gPresentContext;
   if (context == nullptr) {
      note_colour_stage(2, 0);
      return false;
   }
   // Pair the colour with the depth frame this OM bind is about to copy.  Same
   // depth resource as the last pair: with one reused depth view the depth at
   // this boundary already holds the newer frame while the presented colour is
   // this frame; with a rotating back-buffer wrapper the same holds for the
   // colour.  Either way the newest depth is parked and the previous pair's
   // depth is published beside this colour.  A different depth resource: the
   // client alternates depth buffers and this one holds the frame before that,
   // so copy the previous presented buffer now.  Compare the resource, not the
   // view: two views can alternate over one depth surface.
   void *depthResource = nullptr;
   if (depth != nullptr) {
      ID3D11Resource *resource = nullptr;
      depth->GetResource(&resource);
      if (resource != nullptr) {
         depthResource = resource;
         resource->Release();
      }
      if (depthResource == nullptr) {
         depthResource = depth;
      }
   }
   const LONG presents = present_colour_count();
   // Decide once per presented frame: retries of the same OM frame must keep
   // the same choice (and must not compare the depth resource with itself).
   if (gPairChoicePresent != presents) {
      const bool reusedBuffer = InterlockedCompareExchange(&gPresentBufferReused, 0, 0) != 0;
      const bool depthChanged = depthResource != nullptr && gLastPairDepth != nullptr
         && depthResource != gLastPairDepth;
      const bool delayed = reusedBuffer || !depthChanged;
      if (depthResource != nullptr) {
         if (depthChanged) {
            ++gPairDebugChanges;
         }
         gLastPairDepth = depthResource;
         gPairDebugChoice = delayed ? 2 : 0;
      }
      gPairChoicePresent = presents;
      gPairDelayedChoice = delayed;
   }
   const bool delayedDepth = gPairDelayedChoice;
   ID3D11Texture2D *texture = nullptr;
   // On a reused wrapper gPresentedTexture and gPreviousPresentedTexture are the
   // same texture; the non-reused path keeps choosing by depth alternation.
   const bool choosePresented = delayedDepth;
   ID3D11Texture2D *recorded = static_cast<ID3D11Texture2D *>(
      InterlockedCompareExchangePointer(reinterpret_cast<void *volatile *>(
         choosePresented ? &gPresentedTexture : &gPreviousPresentedTexture), nullptr, nullptr));
   if (recorded == nullptr) {
      recorded = static_cast<ID3D11Texture2D *>(
         InterlockedCompareExchangePointer(reinterpret_cast<void *volatile *>(
            choosePresented ? &gPreviousPresentedTexture : &gPresentedTexture), nullptr, nullptr));
   }
   if (recorded != nullptr) {
      recorded->AddRef();
      texture = recorded;
   } else {
      UINT index = 0;
      const LONG presented = InterlockedCompareExchange(&gPresentedColourIndex, 0, 0);
      if (presented >= 0) {
         index = static_cast<UINT>(presented);
      } else {
         IDXGISwapChain3 *chain3 = nullptr;
         if (SUCCEEDED(swap->QueryInterface(__uuidof(IDXGISwapChain3),
                reinterpret_cast<void **>(&chain3))) && chain3 != nullptr) {
            index = chain3->GetCurrentBackBufferIndex();
            chain3->Release();
         }
      }
      if (FAILED(swap->GetBuffer(index, __uuidof(ID3D11Texture2D),
             reinterpret_cast<void **>(&texture))) || texture == nullptr) {
         return false;
      }
   }
   D3D11_TEXTURE2D_DESC desc{};
   texture->GetDesc(&desc);
   const std::uint64_t seen = colour_seen(desc);
   const std::uintptr_t page = gHostSeed.bridgeBase != 0
      ? gHostSeed.bridgeBase : gBridge.base;
   const bool eligible = colour_format_shareable(desc.Format)
      && desc.SampleDesc.Count == 1 && desc.ArraySize == 1 && desc.MipLevels == 1
      && desc.Width >= 320 && desc.Height >= 200;
   if (!eligible) {
      note_colour_stage(5, seen);
      texture->Release();
      return false;
   }
   if (page == 0) {
      texture->Release();
      return false;
   }
   // This body runs on the OM export, outside Present, so a mismatched ring can
   // be built here instead of deferring the presented frame to a later pass.
   // The want word stays as the bridge-visible request/fallback if creation fails.
   bool ringReady = desc.Width == gColourWidth && desc.Height == gColourHeight
      && desc.Format == gColourFormat;
   for (unsigned i = 0; ringReady && i < kColourSlots; ++i) {
      ringReady = gColourShared[i] != nullptr && gColourOwnership[i] != nullptr;
   }
   if (!ringReady) {
      // Retry a failed creation at most twice a second instead of rebuilding
      // eight shared surfaces on every bind of the same frame.
      static std::uint64_t lastFailSeen = 0;
      static std::uint64_t lastFailTick = 0;
      const std::uint64_t now = GetTickCount64();
      if (seen == lastFailSeen && now - lastFailTick <= 500) {
         note_colour_stage(5, seen);
         texture->Release();
         return false;
      }
      *reinterpret_cast<volatile std::uint64_t *>(page + ::psbridge::kColourWant) = seen;
      gColourWantPending = 1;
      ID3D11Device *device = nullptr;
      texture->GetDevice(&device);
      const bool created = build_colour_ring(device, desc);
      if (device != nullptr) device->Release();
      if (!created) {
         lastFailSeen = seen;
         lastFailTick = now;
         note_colour_stage(5, seen);
         texture->Release();
         return false;
      }
      *reinterpret_cast<volatile std::uint64_t *>(page + ::psbridge::kColourWant) = 0;
      gColourWantPending = 0;
   }
   if (delayedDepth) {
      // Park the newest depth for the next presented frame and publish the
      // previous pair's depth beside this colour.  The depth slot advances by
      // one per parked copy and never lands on the parked partner, so writing
      // the new depth cannot overwrite the surface published with this pair.
      // The partner for this present is cached so retries after a transient
      // colour/depth failure do not consume it or copy depth twice.
      if (gDelayedPartnerPresent != presents) {
         gDelayedPartner = gDelayedPending;
         gDelayedPartnerPresent = presents;
      }
      const DelayedDepth partner = gDelayedPartner;
      bool depthCopied = gDelayedPending.slot >= 0
         && gDelayedPending.present == presents
         && gDelayedParkedView == static_cast<void *>(depth);
      if (!depthCopied) {
         unsigned newDepthSlot = gDelayedNextSlot % kGpuDepthSlots;
         if (partner.slot >= 0
             && static_cast<unsigned>(partner.slot) == newDepthSlot) {
            newDepthSlot = (newDepthSlot + 1) % kGpuDepthSlots;
         }
         bool copied = false;
         __try {
            copied = gpu_copy_depth(depthContext, depth, newDepthSlot);
         } __except (EXCEPTION_EXECUTE_HANDLER) {
            copied = false;
         }
         DelayedDepth next{};
         if (copied) {
            next.slot = static_cast<int>(newDepthSlot);
            next.epoch = gGpuRingEpoch;
            next.present = presents;
            next.width = gGpuWidth;
            next.height = gGpuHeight;
            scene_viewport_rect(depth, next.width, next.height, next.viewport);
            gDelayedNextSlot = (newDepthSlot + 1) % kGpuDepthSlots;
         }
         gDelayedPending = next;
         gDelayedParkedView = copied ? static_cast<void *>(depth) : nullptr;
         depthCopied = copied;
      }
      // The shared depth is cropped to the scene viewport under dynamic
      // resolution, so its shape matches the depth ring (gGpuWidth/Height), not
      // the full-size colour target; the overlay resamples it with sceneRect.
      const bool partnerValid = depthCopied && partner.slot >= 0
         && static_cast<unsigned>(partner.slot) < kGpuDepthSlots
         && partner.epoch == gGpuRingEpoch
         && partner.present > 0 && presents == partner.present + 1
         && partner.slot != static_cast<int>(gDelayedPending.slot)
         && partner.width != 0 && partner.height != 0
         && partner.width == gGpuWidth && partner.height == gGpuHeight;
      if (!partnerValid) {
         note_colour_stage(16, seen);
         texture->Release();
         return false;
      }
      unsigned slot = 0;
      bool locked = false;
      for (unsigned attempt = 0; attempt < kColourSlots; ++attempt) {
         const unsigned candidate = (gColourSlot + attempt) % kColourSlots;
         if (gColourOwnership[candidate]->AcquireSync(0, 0) != S_OK) continue;
         slot = candidate;
         locked = true;
         break;
      }
      if (!locked) {
         note_colour_stage(6, seen);
         texture->Release();
         return false;
      }
      __try {
         context->CopyResource(gColourShared[slot], texture);
      } __except (EXCEPTION_EXECUTE_HANDLER) {
         gColourOwnership[slot]->ReleaseSync(0);
         note_colour_stage(14, seen);
         texture->Release();
         return false;
      }
      gColourOwnership[slot]->ReleaseSync(0);
      gColourSlot = (slot + 1) % kColourSlots;
      gColourLastTick = GetTickCount64();
      *outColourSlot = slot;
      *outDepthSlot = static_cast<unsigned>(partner.slot);
      *outSeen = seen;
      for (int i = 0; i < 4; ++i) outViewport[i] = partner.viewport[i];
      write_pair_debug(page);
      texture->Release();
      return true;
   }
   // Moving to the instant-pairing path: any parked depth belongs to the other
   // swapchain shape and must not leak into the next pair.
   gDelayedPending = DelayedDepth{};
   gDelayedPartner = DelayedDepth{};
   gDelayedPartnerPresent = -1;
   gDelayedParkedView = nullptr;
   // One slot per frame, plain key-0 lock held for the pair: choose and lock the
   // slot first, then copy depth into it, and only copy colour if depth landed.
   // The producer never waits on the overlay (docs/re/2026-12-02-client-colour.md).
   unsigned slot = 0;
   bool locked = false;
   for (unsigned attempt = 0; attempt < kColourSlots; ++attempt) {
      const unsigned candidate = (gColourSlot + attempt) % kColourSlots;
      if (gColourOwnership[candidate]->AcquireSync(0, 0) != S_OK) continue;
      slot = candidate;
      locked = true;
      break;
   }
   if (!locked) {
      note_colour_stage(6, seen);
      texture->Release();
      return false;
   }
   bool depthCopied = false;
   __try {
      depthCopied = gpu_copy_depth(depthContext, depth, slot);
   } __except (EXCEPTION_EXECUTE_HANDLER) {
      depthCopied = false;
   }
   if (!depthCopied) {
      // The depth never landed, so nothing is copied and gColourSlot does not
      // advance; the key is released and the same slot stays reusable.
      gColourOwnership[slot]->ReleaseSync(0);
      note_colour_stage(14, seen);
      texture->Release();
      return false;
   }
   __try {
      context->CopyResource(gColourShared[slot], texture);
   } __except (EXCEPTION_EXECUTE_HANDLER) {
      gColourOwnership[slot]->ReleaseSync(0);
      note_colour_stage(14, seen);
      texture->Release();
      return false;
   }
   gColourOwnership[slot]->ReleaseSync(0);
   gColourSlot = (slot + 1) % kColourSlots;
   gColourLastTick = GetTickCount64();
   *outColourSlot = slot;
   *outDepthSlot = slot;
   *outSeen = seen;
   scene_viewport_rect(depth, gGpuWidth, gGpuHeight, outViewport);
   write_pair_debug(page);
   texture->Release();
   return true;
}

extern "C" __declspec(dllexport) HRESULT STDMETHODCALLTYPE DxCachePresentHook(
   IDXGISwapChain *swap, UINT sync, UINT flags)
{
   ensure_function_table();
   // Record the presented frame here when this hook is the only Present entry
   // (patchom patched the module table, but no copied table was installed yet).
   // The colour copy itself still runs on the OM export; nothing GPU-side
   // happens inside Present.  A test-only Present does not flip a frame, so it
   // must not advance the frame clock or rotate the captured buffers.
   if ((flags & DXGI_PRESENT_TEST) == 0
       && InterlockedCompareExchange(&gPresentHookNested, 0, 0) == 0) {
      record_present_call(swap);
   }
   if (gHostSeed.originalPresent != 0) {
      using PresentFn = HRESULT(STDMETHODCALLTYPE *)(IDXGISwapChain *, UINT, UINT);
      const auto original = reinterpret_cast<PresentFn>(
         static_cast<std::uintptr_t>(gHostSeed.originalPresent));
      return original(swap, sync, flags);
   }
   return E_FAIL;
}

static volatile LONG gPresentedCount = 0;
static void *gPresentingSwap = nullptr;

static LONG present_colour_count()
{
   return *static_cast<volatile LONG *>(&gPresentedCount);
}

static void *presenting_swapchain()
{
   return *static_cast<void *volatile *>(&gPresentingSwap);
}

static void record_present_call(IDXGISwapChain *swap)
{
   if (swap == nullptr) return;
   InterlockedExchangePointer(&gPresentingSwap, swap);
   InterlockedIncrement(&gPresentedCount);
   // Remember which buffer Present is about to flip: after Present returns
   // GetCurrentBackBufferIndex names the NEXT buffer (an older frame), so the
   // copy at the OM boundary has to use the index recorded here instead.
   IDXGISwapChain3 *chain3 = nullptr;
   if (SUCCEEDED(swap->QueryInterface(__uuidof(IDXGISwapChain3),
          reinterpret_cast<void **>(&chain3))) && chain3 != nullptr) {
      InterlockedExchange(&gPresentedColourIndex, static_cast<LONG>(chain3->GetCurrentBackBufferIndex()));
      chain3->Release();
   }
   ID3D11Texture2D *buffer = nullptr;
   const UINT at = static_cast<UINT>(InterlockedCompareExchange(&gPresentedColourIndex, 0, 0));
   if (SUCCEEDED(swap->GetBuffer(at, __uuidof(ID3D11Texture2D),
          reinterpret_cast<void **>(&buffer))) && buffer != nullptr) {
      ID3D11Texture2D *previous = static_cast<ID3D11Texture2D *>(
         InterlockedExchangePointer(reinterpret_cast<void *volatile *>(&gPresentedTexture), buffer));
      if (previous != nullptr) {
         // The same pointer returned on two consecutive Presents is a
         // rotating back-buffer wrapper: after the flip it addresses the
         // next buffer (older content), not the frame just presented.
         InterlockedExchange(&gPresentBufferReused, previous == buffer ? 1 : 0);
         ID3D11Texture2D *older = static_cast<ID3D11Texture2D *>(
            InterlockedExchangePointer(reinterpret_cast<void *volatile *>(&gPreviousPresentedTexture), previous));
         if (older != nullptr) older->Release();
      }
   }
}

static HRESULT STDMETHODCALLTYPE hook_present_colour(IDXGISwapChain *swap, UINT sync, UINT flags)
{
   if (gShuttingDown != 0) {
      if (gOriginalPresent == nullptr) return E_FAIL;
      using PresentForwardFn = HRESULT(STDMETHODCALLTYPE *)(IDXGISwapChain *, UINT, UINT);
      return reinterpret_cast<PresentForwardFn>(gOriginalPresent)(swap, sync, flags);
   }
   // MV's install is kept exactly: this body is the copied table's Present slot
   // and it forwards through the original.  The copy itself is not done here:
   // inside Present the driver finishes the frame before dxgi takes it, which at
   // 120 Hz measured 22-25 fps.  The chain pointer is recorded here, fresh on
   // every present, and the copy runs on the OM export later in the frame.
   if ((flags & DXGI_PRESENT_TEST) == 0) record_present_call(swap);
   if (gOriginalPresent != nullptr) {
      using PresentFn = HRESULT(STDMETHODCALLTYPE *)(IDXGISwapChain *, UINT, UINT);
      InterlockedIncrement(&gPresentHookNested);
      const HRESULT result = reinterpret_cast<PresentFn>(gOriginalPresent)(swap, sync, flags);
      InterlockedDecrement(&gPresentHookNested);
      return result;
   }
   return E_FAIL;
}

static void install_present_colour()
{
   if (gOriginalPresentColour != nullptr || gSwapchain == nullptr) return;
   void **object = *reinterpret_cast<void ***>(gSwapchain);
   if (object == nullptr) return;
   // The multithread guard is set by present_context on first use, so the copy
   // runs protected without a second QueryInterface here.
   patch_live_slot(object, kPresentSlot,
      reinterpret_cast<void *>(&hook_present_colour),
      reinterpret_cast<void **>(&gOriginalPresentColour));
}

// The immediate context is where a depth target is set, so the hook goes on its
// live table.  One device per swapchain, so this runs once.
// Acquires the device and immediate context the sampler reads through, and
// optionally patches the OM slots for the depth capture.  The per-frame path
// needs the objects but not the patch, so a client is spared the write.
void attach_context(IDXGISwapChain *swap, bool swapTable)
{
   if (swap == nullptr || gContext != nullptr) return;
   ID3D11Device *device = nullptr;
   if (FAILED(swap->GetDevice(__uuidof(ID3D11Device), reinterpret_cast<void **>(&device)))
      || device == nullptr) return;
   ID3D11DeviceContext *context = nullptr;
   device->GetImmediateContext(&context);
   if (context == nullptr) {
      device->Release();
      return;
   }
   if (swapTable) {
      if (gBodyStage == 25) {
         // Minimal route: the one slot, then hand the objects back.  Nothing is
         // copied, sampled or armed.  The bisect stages must come through here
         // too: the full path falls back to the copied table and the vptr swap
         // when the page refuses, and that fallback is the known-fatal write.
         install_om_record(context);
         gContext = context;
         gDevice = device;
         gSwapchain = swap;
         gCluster.reset();
         return;
      }
      void **object = *reinterpret_cast<void ***>(context);
      // MV's install shape, read out of its client-side payload: the detour is
      // written into the live d3d11 vtable page (one protection change through
      // the delivered syscall, write, restore), never into a copied table with
      // the object's vptr flipped.  The vptr swap is the write this client has
      // ended on every run that made it.
      const bool omInstalled = patch_live_slot(object, kOMSetSlot,
         reinterpret_cast<void *>(&hook_om_set_targets), &gOriginalOMSet);
      const bool uavInstalled = patch_live_slot(object, kOMSetUAVSlot,
         reinterpret_cast<void *>(&hook_om_set_targets_uavs), &gOriginalOMSetUAV);
      // ... and the deferred table, which MV obtains the same way: create one
      // deferred context, patch its table, release it.  Part of a frame is
      // recorded through a deferred context, and an immediate-only hook misses it.
      ID3D11DeviceContext *deferred = nullptr;
      if (SUCCEEDED(device->CreateDeferredContext(0, &deferred)) && deferred != nullptr) {
         void **deferredTable = *reinterpret_cast<void ***>(deferred);
         patch_live_slot(deferredTable, kOMSetUAVSlot,
            reinterpret_cast<void *>(&hook_om_set_targets_uavs), &gOriginalOMSetUAV);
         deferred->Release();
      }
      if (!omInstalled && !uavInstalled) {
         // The page refused the write: fall back to the copied table so the run
         // still reports what it managed, rather than silently installing nothing.
         void **table = copy_table(context, kTableSlots);
         if (table == nullptr) {
            context->Release();
            device->Release();
            return;
         }
         gOriginalSetShader = object[kSetShaderSlot];
         table[kSetShaderSlot] = reinterpret_cast<void *>(&hook_set_shader);
         InterlockedExchangePointer(reinterpret_cast<void *volatile *>(context), static_cast<void *>(table));
         gContextTable = table;
         gContextObjectTable = object;
      }
   }
   gContext = context;
   gDevice = device;
   gSwapchain = swap;
   install_present_colour();
   gCluster.reset();
}

bool attach_swapchain(IDXGISwapChain *swap)
{
   if (swap == nullptr || gSwapchainTable != nullptr) return false;
   void **table = copy_table(swap, 41);
   if (table == nullptr) return false;
   void **object = *reinterpret_cast<void ***>(swap);
   gOriginalPresent = object[kPresentSlot];
   table[kPresentSlot] = reinterpret_cast<void *>(&hook_present_colour);
   // Hold the chain while its vptr points at the copy: teardown restores the
   // vptr through this object, and a chain the client released in the meantime
   // would turn that restore into a write into freed memory.
   swap->AddRef();
   InterlockedExchangePointer(reinterpret_cast<void *volatile *>(swap), static_cast<void *>(table));
   gSwapchainTable = table;
   gSwapchainObjectTable = object;
   gSwapchainObject = swap;
   return true;
}

// ---- factory path: adopt chains at creation ------------------------------
// The injector hands over every IDXGIFactory it found.  Each factory's table is
// copied and its CreateSwapChain slots are pointed at these detours, so a chain
// that does not exist yet is hooked the moment it is returned - before its
// first Present, on the same object the client will render with.
// One passthrough per factory create slot.  Each detour forwards every register
// argument untouched and only bumps a counter, so a wrong guess about which
// method the client uses cannot corrupt the call - it just records itself.
using StubGenericFn = HRESULT (STDMETHODCALLTYPE *)(void *, void *, void *, void *,
   void *, void *);

static StubGenericFn gFactoryOriginals[5] = {};
static volatile LONG gFactorySlotCalls[5] = {};
static volatile LONG gFactoryTables = 0;
static volatile LONG gFactoryHooked = 0;
static volatile LONG gFactoryAdopted = 0;
static volatile LONG gFactoryAttempts = 0;

static void publish_factory_counters()
{
   if (!gBridge.usable()) return;
   auto *slot = reinterpret_cast<volatile std::uint64_t *>(
      static_cast<std::uintptr_t>(gBridge.base) + ::psbridge::kFactoryCounters);
   slot[0] = static_cast<std::uint64_t>(gFactoryTables);
   slot[1] = static_cast<std::uint64_t>(gFactoryHooked);
   slot[2] = static_cast<std::uint64_t>(gFactoryAdopted);
   slot[3] = static_cast<std::uint64_t>(gFactoryAttempts);
}

static HRESULT call_factory_slot(int slot, void *a1, void *a2, void *a3, void *a4,
   void *a5, void *a6)
{
   StubGenericFn original = gFactoryOriginals[slot];
   if (gShuttingDown != 0)
      return original != nullptr ? original(a1, a2, a3, a4, a5, a6) : E_FAIL;
   InterlockedIncrement(&gFactorySlotCalls[slot]);
   if (gBridge.usable()) {
      auto *slotCounters = reinterpret_cast<volatile std::uint64_t *>(
         static_cast<std::uintptr_t>(gBridge.base) + ::psbridge::kFactorySlots);
      for (int i = 0; i < 5; ++i)
         slotCounters[i] = static_cast<std::uint64_t>(gFactorySlotCalls[i]);
   }
   if (original == nullptr) return E_FAIL;
   return original(a1, a2, a3, a4, a5, a6);
}

#define PS_FACTORY_SLOT_DETOUR(n)    static HRESULT STDMETHODCALLTYPE stub_factory_slot##n(void *a1, void *a2, void *a3,       void *a4, void *a5, void *a6)    { return call_factory_slot(n - 9, a1, a2, a3, a4, a5, a6); }

PS_FACTORY_SLOT_DETOUR(9)
PS_FACTORY_SLOT_DETOUR(10)
PS_FACTORY_SLOT_DETOUR(11)
PS_FACTORY_SLOT_DETOUR(12)
PS_FACTORY_SLOT_DETOUR(13)

#undef PS_FACTORY_SLOT_DETOUR

static bool hook_factory(void *factory)
{
   if (factory == nullptr) return false;
   void **object = *reinterpret_cast<void ***>(factory);
   if (object == nullptr) return false;
   // Slots 9..13 are the factory create family across IDXGIFactory versions.
   // Each keeps its own original and counter; the passthrough forwards the call
   // as it was, so this pass can only observe.  The slot is patched in the live
   // table through the delivered syscall stub - the factory object keeps its own
   // vptr, so nothing the client can validate on the heap object changes and
   // there is no copied table to restore or free at teardown.
   void *detours[5] = {
      reinterpret_cast<void *>(&stub_factory_slot9),
      reinterpret_cast<void *>(&stub_factory_slot10),
      reinterpret_cast<void *>(&stub_factory_slot11),
      reinterpret_cast<void *>(&stub_factory_slot12),
      reinterpret_cast<void *>(&stub_factory_slot13)};
   bool patched = false;
   for (int i = 0; i < 5; ++i) {
      void *original = nullptr;
      if (!patch_live_slot(object, static_cast<std::size_t>(9 + i), detours[i], &original))
         continue;
      if (original != nullptr) gFactoryOriginals[i] = reinterpret_cast<StubGenericFn>(original);
      patched = true;
   }
   if (!patched) return false;
   InterlockedIncrement(&gFactoryHooked);
   return true;
}

// The client resolves dxgi!CreateDXGIFactory1 by name and keeps the address in
// its own writable data.  Swapping that pointer for this thunk is a data write:
// no instruction byte is touched, and every factory the client creates lands in
// hook_factory before a chain exists.
static std::uint64_t gRealCreateFactory1 = 0;

static HRESULT WINAPI factory_pointer_thunk(const GUID *iid, void **factory)
{
   auto real = reinterpret_cast<HRESULT (WINAPI *)(const GUID *, void **)>(
      static_cast<std::uintptr_t>(gRealCreateFactory1));
   if (real == nullptr || factory == nullptr) return E_FAIL;
   const HRESULT hr = real(iid, factory);
   if (SUCCEEDED(hr) && *factory != nullptr && gShuttingDown == 0) hook_factory(*factory);
   return hr;
}

// FF 25 delay-load slot patch.  The client resolves dxgi!CreateDXGIFactory1
// through "jmp qword ptr [rip+disp32]" stubs; the qword is writable data, so
// swapping it for our thunk is the one swap path this build keeps.  Scanned
// from inside the process, so no host-side scan and no client object write.
static std::size_t patch_factory_delay_thunks()
{
   HMODULE dxgi = GetModuleHandleW(L"dxgi.dll");
   if (dxgi == nullptr) return 0;
   gRealCreateFactory1 = reinterpret_cast<std::uint64_t>(
      GetProcAddress(dxgi, "CreateDXGIFactory1"));
   if (gRealCreateFactory1 == 0) return 0;

   auto *base = reinterpret_cast<unsigned char *>(GetModuleHandleW(nullptr));
   if (base == nullptr) return 0;
   auto *dos = reinterpret_cast<IMAGE_DOS_HEADER *>(base);
   if (dos->e_magic != IMAGE_DOS_SIGNATURE) return 0;
   auto *nt = reinterpret_cast<IMAGE_NT_HEADERS *>(base + dos->e_lfanew);
   if (nt->Signature != IMAGE_NT_SIGNATURE) return 0;

   std::size_t patched = 0;
   for (const wchar_t *module : {L"RobloxPlayerBeta.exe", L"RobloxPlayerBeta.dll"}) {
      HMODULE handle = GetModuleHandleW(module);
      if (handle == nullptr) continue;
      auto *image = reinterpret_cast<unsigned char *>(handle);
      auto *headers = reinterpret_cast<IMAGE_NT_HEADERS *>(
         image + reinterpret_cast<IMAGE_DOS_HEADER *>(image)->e_lfanew);
      const std::size_t span = headers->OptionalHeader.SizeOfImage;
      for (std::size_t offset = 0; offset + 6 <= span && patched < 8; ++offset) {
         if (image[offset] != 0xFF || image[offset + 1] != 0x25) continue;
         std::int32_t displacement = 0;
         std::memcpy(&displacement, image + offset + 2, sizeof(displacement));
         const std::uintptr_t instruction = reinterpret_cast<std::uintptr_t>(image) + offset;
         auto *slot = reinterpret_cast<std::uint64_t *>(
            instruction + 6 + static_cast<std::int64_t>(displacement));
         if (*slot != gRealCreateFactory1) continue;
         // Same rule as every other write: the delivered syscall stub flips the
         // page, or nothing is written.
         PageAccess access = make_writable(slot, sizeof(*slot), PAGE_READWRITE);
         if (access.changed) {
            *slot = reinterpret_cast<std::uint64_t>(&factory_pointer_thunk);
            restore_page(access);
            ++patched;
         }
      }
   }
   return patched;
}

static void install_factory_hooks(pw::ManualMapArg *a)
{
   if (a == nullptr || a->factoryCount == 0) { publish_factory_counters(); return; }
   const unsigned limit = a->factoryCount < 8 ? a->factoryCount : 8;
   for (unsigned i = 0; i < limit; ++i) {
      InterlockedIncrement(&gFactoryTables);
      hook_factory(reinterpret_cast<void *>(
         static_cast<std::uintptr_t>(a->factoryObjects[i])));
   }
   publish_factory_counters();
}

}

// The bring-up itself, kept free of any caller contract: it runs on a thread
// this image created, so nothing here can hand a client thread a wrecked
// register or a misaligned stack.  The reference internal does exactly this --
// it is entered once, starts its own worker, and returns.
static DWORD run_init(pw::ManualMapArg *a)
{
   if (a == nullptr) return ERROR_INVALID_PARAMETER;
   // A host built from an older header writes a shorter struct, and the fields
   // after the shift are read as the wrong things - on 21:12 a stale host left
   // hookLimit (1) sitting where patchSwapchain lives, so the stub installed the
   // very hook the caller had turned off and the client aborted.  Zero means no
   // mapper of this revision wrote the page, so refuse instead of guessing.
   if (a->structSize != sizeof(pw::ManualMapArg)) return ERROR_REVISION_MISMATCH;
   gStage = &a->stage;
   gLastError = &a->eventHandle;
   gNtProtect = a->ntStub != 0
      ? reinterpret_cast<NtProtectVirtualMemoryFn>(static_cast<std::uintptr_t>(a->ntStub) + 16)
      : nullptr;
   a->stage = 1;
   // Unwind data before any hook: a manually mapped image is not in the loader's
   // module list, so the first __try in a detour would otherwise fastfail
   // (c0000409) instead of catching.  The mapper already resolved the table and
   // passed it here; the header scan in ensure_function_table stays as fallback.
   if (a->pdataTable != 0 && a->pdataCount != 0 && a->imageBase != 0) {
      RtlAddFunctionTable(
         reinterpret_cast<PRUNTIME_FUNCTION>(static_cast<std::uintptr_t>(a->pdataTable)),
         a->pdataCount, static_cast<DWORD64>(a->imageBase));
      gFunctionTableRegistered = true;
   }

   gSampleOnPresent = a->sampleOnPresent != 0;
   gBodyStage = a->bodyStage != 0 ? a->bodyStage : 4;
   gBridge.base = a->bridgeBase;
   gBridge.size = a->bridgeSize;
   // Stage 2 means the argument arrived but the page it points at is not one:
   // a map delivered with bringUp off gets here with both words zero.
   a->stage = 2;
   if (gBridge.usable()) {
      gBridge.key = *reinterpret_cast<volatile std::uint64_t *>(
         static_cast<std::uintptr_t>(gBridge.base) + pw::BridgeKeyOffset);
      // Stamp the layout this build speaks, so a reader from another build
      // refuses the page instead of reinterpreting offsets (zero is legacy).
      if (gBridge.size >= ::psbridge::kBridgeIdentity + sizeof(std::uint64_t)) {
         *reinterpret_cast<volatile std::uint64_t *>(
            static_cast<std::uintptr_t>(gBridge.base) + ::psbridge::kBridgeIdentity) =
            ::psbridge::kBridgeIdentityValue;
      }
   }
   if (!gBridge.usable()) return ERROR_INVALID_HANDLE;
   a->stage = 3;

   // A private mapping with intact DOS/PE headers is terminated by this client
   // with 0xC0000141 (STATUS_ILLEGAL_DLL_RELOCATION) inside half a second.  The
   // host used to blank the header page after the entry returned, and no entry
   // on this route ever returns - so it is done here, first, before any part of
   // the client's own state is read.
   if (a->imageBase != 0
       && GetEnvironmentVariableW(L"PRISMSHADE_KEEP_HEADERS", nullptr, 0) == 0) {
      // The host owns this write: it holds the mapping handle and can flip the
      // page without a syscall from inside the image.  A store from here lands
      // on a read-only page and is the 0xC0000005 that ended the 16:44 cell.
      a->stage = 145;   // 145: header page blanked by the host, image resident
   }

   wchar_t diagMode[8]{};
   if (GetEnvironmentVariableW(L"PRISMSHADE_DEPTH_DIAG", diagMode, 8) > 0
       && diagMode[0] == L'1')
      gDepthDiagOn = true;
   wchar_t producerMode[8]{};
   if (GetEnvironmentVariableW(L"PRISMSHADE_PRODUCER", producerMode, 8) > 0) {
      if (producerMode[0] == L'1') gBodyStage = 15;
      if (producerMode[0] == L'2') gBodyStage = 16;
      if (producerMode[0] == L'3') gBodyStage = 17;
   }
   wchar_t swapMode[8]{};
   if (GetEnvironmentVariableW(L"PRISMSHADE_TABLE_SWAP", swapMode, 8) > 0
       && swapMode[0] == L'1')
      gBodyStage = 18;
   // Direct switch for the OM install, set in the client's own environment at
   // launch.  Two runs asked the argument page for 24 and the stub still entered
   // the producer route, so the test needs a channel that cannot be misread.
   wchar_t omOnly[8]{};
   if (GetEnvironmentVariableW(L"PRISMSHADE_OM_ONLY", omOnly, 8) > 0
       && omOnly[0] == L'1')
      gBodyStage = 24;
   // 2 selects the minimal record: slot 34 only, no sampling, no arm.
   if (GetEnvironmentVariableW(L"PRISMSHADE_OM_ONLY", omOnly, 8) > 0
       && omOnly[0] == L'2')
      gBodyStage = 25;

   // The injector scans the client's dxgi image for the live swapchain and
   // passes the object in; this image never has to find it.
   auto *swap = reinterpret_cast<IDXGISwapChain *>(static_cast<std::uintptr_t>(a->swapchainObject));
   if (swap == nullptr) return ERROR_NOT_FOUND;
   gBringupSwapchain = swap;
   a->stage = 4;
   // 25: the minimal OM record.  One live slot (34), one body that stores the
   // depth view and forwards.  No sampling, no producer, no debug register.
   if (gBodyStage == 25) {
      gSampleOnPresent = false;
      __try {
         attach_context(swap, true);
      } __except (EXCEPTION_EXECUTE_HANDLER) {
         a->stage = 92;   // 92: the chain refused its device
         return ERROR_INVALID_ADDRESS;
      }
      if (gOriginalOmRecord == nullptr && gOriginalOmRecordSet == nullptr) {
         a->stage = 93;   // 93: both slots were refused, nothing installed
         return ERROR_NOT_SUPPORTED;
      }
      a->stage = 91;      // 91: slot 34 installed, body minimal
      return ERROR_SUCCESS;
   }
   // MV's shape: the host patched dxgi!Present to jump into this image and left
   // a trampoline holding the stolen prologue.  The detour body is hook_present;
   // it forwards through gOriginalPresent, which now points at that trampoline.
   // Factory hooks land before the present gate: the client recreates its chain
   // on resize and device changes, and adoption at creation is the only way to
   // own the object it actually renders with.
   install_factory_hooks(a);
   {
      // Opt-in only: this is the swap path that can put a foreign pointer in
      // front of the client's factory resolution, so it stays off unless a run
      // asks for it by name.
      std::size_t thunks = 0;
      wchar_t ff25[8]{};
      if (GetEnvironmentVariableW(L"PRISMSHADE_FF25_PATCH", ff25, 8) > 0 && ff25[0] == L'1')
         thunks = patch_factory_delay_thunks();
      if (gBridge.usable()) {
         auto *thunkSlot = reinterpret_cast<volatile std::uint64_t *>(
            static_cast<std::uintptr_t>(gBridge.base) + ::psbridge::kFactoryThunk);
         *thunkSlot = static_cast<std::uint64_t>(thunks);
      }
   }

   // The pointer write in attach_swapchain is the only member of the client's
   // own objects this image ever touches, and stage 4 is the last thing the host
   // sees before the client exits with 0x80004004.  The injector decides, so a
   // map-only run can prove the image is safe with nothing of ours in the
   // client's tables: zero (the default) maps and touches nothing.
   if (a->patchSwapchain == 0) {
      // The read-only sampler rides this gate: with the swapchain write off
      // (the shape that survives this client) the context is still attached -
      // a read of the chain's device, no write anywhere - and the depth-view
      // sampler runs on the private pool's own timer.  The host has already
      // published the DSV vtable anchor and heap candidates at 0xA00/0xA08
      // (d3d11 RTTI walk, read-only), and the mode word at 0xA58 = 2 arms it.
      if (gBridge.usable() && gBridge.size > 0xA58
          && *reinterpret_cast<volatile std::uint64_t *>(
               static_cast<std::uintptr_t>(gBridge.base) + 0xA58) == 2) {
         a->stage = 140;
         __try {
            attach_context(swap, false);
         } __except (EXCEPTION_EXECUTE_HANDLER) {
            a->stage = 141;   // the chain refused its device
            return ERROR_INVALID_ADDRESS;
         }
         if (gContext == nullptr) {
            a->stage = 142;   // attach completed with no context
            return ERROR_NOT_SUPPORTED;
         }
         arm_read_only_sampler();
         a->stage = 143;   // the read-only sampler is armed
         return ERROR_SUCCESS;
      }
      a->stage = 6;
      return ERROR_SUCCESS;
   }

   // Stop-early bisect, read straight from the bridge so it can be set without a
   // rebuild: 1 stops immediately after the swapchain object is accepted (proves
   // mapping alone is harmless), 2 right after the context is attached, 3 before
   // the entry patch, 4 before the trampoline copy (the builder reads that one).
   // Every crash so far lands between 4 and 90, so the gap is bisected instead
   // of guessed at.
   const std::uint64_t earlySwitch = gBridge.usable()
      && gBridge.size > ::psbridge::kBisectEarlyStop + 8
      ? *reinterpret_cast<volatile std::uint64_t *>(
            static_cast<std::uintptr_t>(gBridge.base)
            + ::psbridge::kBisectEarlyStop) : 0;
   if (gBodyStage >= 18 && gBodyStage <= 24 && earlySwitch == 1) {
      a->stage = 6;   // mapped and entered, nothing of the client's touched
      return ERROR_SUCCESS;
   }
   if (gBodyStage >= 18 && gBodyStage <= 24) {
      // External table swap.  This image patches nothing, allocates nothing and
      // protects nothing: it reads the chain's real Present, publishes the
      // address of its own entry, and the host writes the dispatch table and
      // flips the object's pointer from outside the process.
      void **chainTable = nullptr;
      __try {
         chainTable = *reinterpret_cast<void ***>(swap);
      } __except (EXCEPTION_EXECUTE_HANDLER) {
         a->stage = 87;   // 87: the object the host picked has no readable table
         return ERROR_INVALID_ADDRESS;
      }
      if (chainTable == nullptr) {
         a->stage = 88;
         return ERROR_NOT_SUPPORTED;
      }
      __try {
         gOriginalPresent = chainTable[kPresentSlot];
      } __except (EXCEPTION_EXECUTE_HANDLER) {
         a->stage = 86;   // 86: the table exists but its Present slot is unreadable
         return ERROR_INVALID_ADDRESS;
      }
      if (gOriginalPresent == nullptr) {
         a->stage = 89;
         return ERROR_NOT_SUPPORTED;
      }
      // The context table stays the client's: the sky-cluster trigger is not in
      // play on this route, and a second table write is the last thing wanted.
      // Sampling stays a host decision here: with it off the run tests the clone
      // and the pointer flip alone, which is how the one-frame death gets split
      // between "the flipped object faults" and "the sample on top of it faults".
      gSampleOnPresent = a->sampleOnPresent != 0;
      gSwapchainObject = swap;
      gSwapchain = swap;
      // The host's table flip is not always hit: the chain kept the entry it
      // cached at creation, so hook_present never runs and the capture request
      // is never published - which is exactly what "capture no-request" after a
      // structural keep means.  Acquiring the context here, on our own thread,
      // is the same call the producer route makes, and publishing from here
      // takes Present out of the dependency chain entirely.  90 = about to ask
      // the chain for its device, 91 = done, 92 = the chain refused.
      if (a->stage < 90) a->stage = 90;
      __try {
         // The safe point, installed on purpose: slot 9 on a copy of the
         // context table.  The capture then runs on the client's own render
         // thread, inside its PSSetShader, during the sky pass - no thread is
         // created, borrowed or held on this route.
         attach_context(swap, true);
         a->stage = 91;
      } __except (EXCEPTION_EXECUTE_HANDLER) {
         a->stage = 92;
      }
      // The trampoline page is delivered for the inline route as well, so the
      // entry patch has somewhere to keep the client's displaced prologue.
      if (a->trampolineBase != 0) {
         gTrampolineCursor = reinterpret_cast<unsigned char *>(
            static_cast<std::uintptr_t>(a->trampolineBase));
         gTrampolineRemaining = static_cast<std::size_t>(a->trampolineSize);
      }
      // A silent attach leaves gContext null with the stage still reading 91, and
      // the only symptom is a route that never patches anything.  Say which.
      // Which entry does this client actually call?  The host patches whatever
      // table its scan found; the renderer calls whatever the immediate context
      // holds.  Publish both, so one read from outside answers whether they are
      // the same address on this build.
      if (gContext != nullptr && gBridge.usable() && gBridge.size > 0x720) {
         auto *b = reinterpret_cast<unsigned char *>(
            static_cast<std::uintptr_t>(gBridge.base));
         void **ctxTable = nullptr;
         __try {
            ctxTable = *reinterpret_cast<void ***>(gContext);
         } __except (EXCEPTION_EXECUTE_HANDLER) {
            ctxTable = nullptr;
         }
         *reinterpret_cast<volatile std::uint64_t *>(b + 0x700) =
            static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(gContext));
         *reinterpret_cast<volatile std::uint64_t *>(b + 0x708) =
            static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(ctxTable));
         *reinterpret_cast<volatile std::uint64_t *>(b + 0x710) =
            ctxTable ? static_cast<std::uint64_t>(
               reinterpret_cast<std::uintptr_t>(ctxTable[kOMSetSlot])) : 0;
         *reinterpret_cast<volatile std::uint64_t *>(b + 0x718) =
            // Slot 53, the clear entry: a device context has no Present, so the
            // old kPresentSlot read here was PSSetShaderResources under a
            // right-looking label.
            ctxTable ? static_cast<std::uint64_t>(
               reinterpret_cast<std::uintptr_t>(ctxTable[kOmClearSlot])) : 0;
         *reinterpret_cast<volatile std::uint64_t *>(b + 0x720) =
            static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(&hook_om_set_targets));
      }
      if (gContext == nullptr && a->stage == 91) a->stage = 93;
      if (earlySwitch == 2 && gContext != nullptr) {
         a->stage = 84;   // attached only: no publish, no trampoline, no arm
         return ERROR_SUCCESS;
      }
      if (gContext != nullptr) {
         publish_capture_request();
         if (a->stage == 91) a->stage = 77;   // request published, about to gate
         if (earlySwitch == 3) {
            a->stage = 95;   // 95: request published, entry patch never started
            return ERROR_SUCCESS;
         }
         if (a->stage == 77) a->stage = 79;   // 79: request published, builder next
         // The install is not gated on 0x360 any more.  That word only says
         // "patch the OM entry instead of using a debug register"; the relay
         // route (kBisectInlineOm) and the clone route both live in the same
         // builder, and gating the whole call on the inline word is what left the
         // live run of 06:32 at stage 78 with om33=0 for 40 seconds: the bridge
         // gate read zero, the detour was never installed, and the only thing
         // that still worked was Present.  install_om_detour_inner picks its
         // mechanism from the switches inside the page and records its own
         // refusal.
         // Only a route that asks for it.  Without either switch the capture comes
         // from the clone the mapper installs on the context table, and arming here
         // would fall through to the Dr1 arm - the step that ended the 16:55 client -
         // for a producer that is already running.  Nothing of the client's code is
         // touched on the clone route, which is the whole point of it.
         bool entryRouteWanted = false;
         if (gBridge.usable() && gBridge.size > ::psbridge::kBisectInlineOm + 8) {
            entryRouteWanted =
               *reinterpret_cast<volatile std::uint64_t *>(
                  static_cast<std::uintptr_t>(gBridge.base)
                  + ::psbridge::kBisectInlineOm) != 0
               || *reinterpret_cast<volatile std::uint64_t *>(
                  static_cast<std::uintptr_t>(gBridge.base)
                  + ::psbridge::kBisectNoTrampoline) != 0;
         }
         if (entryRouteWanted) {
            install_om_detour();
         } else {
            // Option 1: the sampler is armed here, during our own bring-up, before
            // anything of the frame has been published.  Leaving it to the host's
            // post-map pass put every live run at stage 112 with om33=0 - the
            // client was already gone by the time that pass would have run, so no
            // counter ever moved and the publish had no reader.  Arming first is
            // the only order in which a live frame can be sampled at all.
            const DWORD armStage = a->stage;
            install_om_detour();
            // A refusal is the answer.  66/71/73..76 name the step that stopped
            // the arm, and writing 112 over them turned every diagnosable run
            // into the same unreadable number.
            if (a->stage == armStage && (armStage == 79 || armStage == 77)) {
               a->stage = 112;   // 112: armed-or-refused, stage preserved above
            }
         }
         // The capture slot gives us a depth view, but nothing may copy it if
         // Present never runs.  The paced producer is clocked by the chain's own
         // present counter instead of by our detour, so sampling survives a
         // route whose detour is never entered.
         // Sampling on 23/24 rides hook_om_set_targets, on the client's own render
         // thread.  No producer thread here: two threads recording into one
         // immediate context is what the last live run died of.
      }
      if (gBridge.usable()) {
         auto *slot = reinterpret_cast<volatile std::uint64_t *>(
            static_cast<std::uintptr_t>(gBridge.base) + pw::BridgeDetourOffset);
         *slot = static_cast<std::uint64_t>(
            reinterpret_cast<std::uintptr_t>(&hook_present));
      }
      // Only the stages that mean "this route finished" fold to 8.  A blanket
      // 8 erased every trampoline refusal, because the builder's refusal codes
      // all sit below 70: the live run that reached 76 and never armed left the
      // word reading 8, which is indistinguishable from a clean attach.  A
      // refusal now keeps the number that names it (49, 51..60, 66, 67), and
      // the bisect answers (65 build-only, 69 decode-only) survive as before.
      switch (a->stage) {
      case 1: case 2: case 3: case 5:
      case 41: case 42: case 45: case 46:
      case 61:
         a->stage = 8;
         break;
      default:
         break;
      }
      return ERROR_SUCCESS;
   }

   // Producer route: the client's Present counter drives sampling, and nothing
   // of the client's is patched, swapped or armed.  This is the only route that
   // has survived every guard interaction measured so far.
   if (gBodyStage == 15 || gBodyStage == 16 || gBodyStage == 17) {
      if (!start_paced_producer(swap)) {
         a->stage = 76;
         return ERROR_NOT_SUPPORTED;
      }
      a->stage = 5;
      return ERROR_SUCCESS;
   }

   // Present's address and a trampoline page within range of it are both
   // delivered by the mapper, so the reference route runs first: patch the
   // function, touch no object of the client's.
   if (a->hookTargets[0] != 0 && a->trampolineBase != 0) {
      if (gStage != nullptr) *gStage = 45;
      auto *present = reinterpret_cast<unsigned char *>(
         static_cast<std::uintptr_t>(a->hookTargets[0]));
      auto *trampoline = reinterpret_cast<unsigned char *>(
         static_cast<std::uintptr_t>(a->trampolineBase));       gTrampolineCursor = trampoline;
       gTrampolineRemaining = static_cast<std::size_t>(a->trampolineSize);
       gSwapchainObject = swap;
       // The chain calls whatever its slot 8 holds, and that can be a thunk in
       // front of the implementation an export scan names.  Patch the entry the
       // chain itself uses.
       if (swap != nullptr) {
          void **chainTable = *reinterpret_cast<void ***>(swap);
          void *chainPresent = chainTable != nullptr ? chainTable[kPresentSlot] : nullptr;
          if (chainPresent != nullptr) present = reinterpret_cast<unsigned char *>(chainPresent);
       }
       if (gStage != nullptr) *gStage = 46;
       // Dr0 on Present is the route: no byte of the client's code is written,
       // which is the one thing the guard reacted to on every inline attempt.
       // bodyStage 12 keeps the old write path reachable for comparison.
       const bool writePatch = gBodyStage == 12;
       if (install_present_detour(present, reinterpret_cast<void *>(&hook_present), writePatch)) {
          a->stage = 5;
         return ERROR_SUCCESS;
      }
   }
   // Fail closed.  The object swap writes the client's own vtable, and every
   // attempt to touch it has ended a session; when the inline route declines,
   // the client is left exactly as it was.  The breadcrumb from the install is
   // kept when there is one: overwriting 44/50/53 with a generic 7 is what made
   // the last three live runs indistinguishable.
   if (a->stage < 40) a->stage = 7;
   return ERROR_NOT_SUPPORTED;
}

// The delivery thread is held here, not parked and not returned: returning it to
// the client's pool ends the process in under a second, and an unconditional park
// has no way back.  The host names a release event and writes the name into the
// bridge before the entry; this wait is that park with a valve on it.
static HANDLE gReleaseEvent = nullptr;

// The callback environment comment lives with the declarations at the top of
// this file: the pool globals are shared with the read-only sampler's timer,
// which is armed long before this point in the file is reached.

// The private-pool proof lives outside the stage word: run_init rewrites the
// stage within microseconds of the worker entering, so 136 alone never proves
// the pool ran.  0 = pool never queued (borrowed-worker fallback), 1 = work
// queued on the private pool, 2 = the pool's worker entered the init.
static void set_pool_marker(pw::ManualMapArg *a, std::uint64_t value)
{
   if (a == nullptr || a->bridgeBase == 0
       || a->bridgeSize <= 0x908 + sizeof(std::uint64_t)) return;
   *reinterpret_cast<volatile std::uint64_t *>(
      static_cast<std::uintptr_t>(a->bridgeBase) + 0x908) = value;
}

static void CALLBACK init_pool_entry(PTP_CALLBACK_INSTANCE, void *param, PTP_WORK)
{
   auto *a = static_cast<pw::ManualMapArg *>(param);
   set_pool_marker(a, 2);
   run_init(a);
}

static void open_release_event()
{
   if (gReleaseEvent != nullptr || !gBridge.usable()) return;
   if (gBridge.size <= 0x900 + 2 * 128) return;
   const wchar_t *name = reinterpret_cast<const wchar_t *>(
      static_cast<std::uintptr_t>(gBridge.base) + 0x900);
   if (name[0] == L'\0') return;
   gReleaseEvent = OpenEventW(SYNCHRONIZE, FALSE, name);
}

// What the manual mapper calls in the live client.  It validates the argument
// and schedules the work, then returns immediately: the pool worker that
// delivered us keeps its stack and its non-volatile registers, and nothing is
// parked inside the client.
//
// The scheduling is a timer queue, not CreateThread.  A thread of ours never
// starts in this client - CreateThread hands back a live handle whose routine
// never runs (HANDOFF 15 Nov: stage=1, peak=1, one clean entry return) - while a
// timer-queue callback does run, which is the shape the producer already uses
// for its own clock.  The queue is private and the callback runs on the timer
// thread, so the work owns that thread for as long as it lives and never touches
// the client's own pool again.
extern "C" __declspec(dllexport) DWORD WINAPI DxCacheStartThread(void *arg)
{
   auto *a = static_cast<pw::ManualMapArg *>(arg);
   if (a == nullptr) return ERROR_INVALID_PARAMETER;
   if (a->structSize != sizeof(pw::ManualMapArg)) return ERROR_REVISION_MISMATCH;
   // A host may stop and restart the stub in one process; End left the switch
   // set, so a new bring-up clears it before any work is submitted.
   InterlockedExchange(&gShuttingDown, 0);
   a->stage = 1;
   // A pool of our own, inside the client: its workers are started by ntdll, not
   // by a CreateThread we hand a routine to, which is the one shape this client
   // has never let run.  The borrowed worker returns at once instead of being
   // held, and the capture owns threads the client's pool never counts.
   if (gPrivatePool == nullptr) {
      gPrivatePool = CreateThreadpool(nullptr);
      if (gPrivatePool != nullptr) {
         SetThreadpoolThreadMaximum(gPrivatePool, 1);
         SetThreadpoolThreadMinimum(gPrivatePool, 1);
InitializeThreadpoolEnvironment(&gPrivateEnv);
         SetThreadpoolCallbackPool(&gPrivateEnv, gPrivatePool);
                  gPrivateWork = CreateThreadpoolWork(init_pool_entry, a, &gPrivateEnv);
         if (gPrivateWork != nullptr) set_pool_marker(a, 1);
      }
   }
   if (gPrivateWork != nullptr) {
      SubmitThreadpoolWork(gPrivateWork);
      a->stage = 136;   // 136: private pool accepted, work queued
      return ERROR_SUCCESS;
   }
   // run_init on the worker the pool gave us: every attempt to hand the work to
   // another thread is accepted and never starts (CreateThread, timer queue).
   const DWORD code = run_init(a);
   open_release_event();
   if (gReleaseEvent != nullptr) {
      // Held in the kernel: no CPU, and the host can hand the worker back.
      WaitForSingleObject(gReleaseEvent, INFINITE);
   }
   return code;
}

// Synchronous entry, kept because the self-test has to see the work finished
// before it asserts on the installed hook.
extern "C" __declspec(dllexport) DWORD WINAPI DxCacheBegin(void *arg)
{
   auto *a = static_cast<pw::ManualMapArg *>(arg);
   if (a == nullptr) return ERROR_INVALID_PARAMETER;
   if (a->structSize != sizeof(pw::ManualMapArg)) return ERROR_REVISION_MISMATCH;
   // Same restart rule as the threaded entry: a previous End left the switch set.
   InterlockedExchange(&gShuttingDown, 0);
   a->stage = 1;
   return run_init(a);
}

// Attach for the loader route.  LoadLibraryA gives a module its DllMain and
// nothing else - no argument page, no bridge - so this export builds its own:
// one RW page for the bridge, one static argument, then the same bring-up the
// manual map runs.  Called by the injector right after the load, while the
// client is still in the loader.
extern "C" __declspec(dllexport) DWORD WINAPI MsDxProbeAttach(void *)
{
   static pw::ManualMapArg argument{};
   static void *bridge = nullptr;
   if (bridge == nullptr) {
      bridge = VirtualAlloc(nullptr, 0x1000, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
      if (bridge == nullptr) return ERROR_NOT_ENOUGH_MEMORY;
      *reinterpret_cast<std::uint64_t *>(bridge) = 0x5053444BULL;   // bridge key
   }
   argument = {};
   argument.structSize = sizeof(pw::ManualMapArg);
   argument.bridgeBase = reinterpret_cast<DWORD64>(bridge);
   argument.bridgeSize = 0x1000;
   argument.bodyStage = 24;
   argument.sampleOnPresent = 1;
   argument.patchSwapchain = 0;
   return DxCacheBegin(&argument);
}

// Test seam: samples whatever depth is bound, so the publish path can be
// exercised without waiting for a real sky pass.
extern "C" __declspec(dllexport) int MsDxProbeSampleOnce()
{
   return sample_bound_depth() ? 1 : 0;
}

extern "C" __declspec(dllexport) DWORD WINAPI DxCacheEnd(void *)
{
   // Order matters: first the switch every callback reads, then the producers,
   // then the objects they were using, and only then the objects themselves.
   InterlockedExchange(&gShuttingDown, 1);
   InterlockedExchange(&gProducerStop, 1);
   gProducerMode = false;
   // Hardware breakpoints and the vectored handler go before anything they can
   // still reach is released; the handler's globals are nulled inside.
   disarm_breakpoints();

   // Bring-up work first: run_init may still be arming timers, so wait until it
   // has returned before anything it could arm is cancelled.  Then the work and
   // the pool it runs on are closed (the sampler timer below belongs to that
   // pool, so it has to be closed first).
   if (gPrivateWork != nullptr) {
      WaitForThreadpoolWorkCallbacks(gPrivateWork, TRUE);
   }
   // The read-only sampler's timer: cancel it, wait for a callback that already
   // started, close it.  A timer left armed fires every 50 ms into freed memory.
   if (gSamplerTimer != nullptr) {
      SetThreadpoolTimer(gSamplerTimer, nullptr, 0, 0);
      WaitForThreadpoolTimerCallbacks(gSamplerTimer, TRUE);
      CloseThreadpoolTimer(gSamplerTimer);
      gSamplerTimer = nullptr;
   }
   // The paced producer runs inside a timer-queue callback.  The stop flag above
   // makes it leave within one poll, and INVALID_HANDLE_VALUE waits for it, so
   // the chain reference it releases is the only one left.
   if (gProducerTimer != nullptr) {
      DeleteTimerQueueTimer(nullptr, gProducerTimer, INVALID_HANDLE_VALUE);
      gProducerTimer = nullptr;
   }
   if (gPrivateWork != nullptr) {
      CloseThreadpoolWork(gPrivateWork);
      gPrivateWork = nullptr;
   }
   if (gPrivatePool != nullptr) {
      CloseThreadpool(gPrivatePool);
      gPrivatePool = nullptr;
      DestroyThreadpoolEnvironment(&gPrivateEnv);
   }

   if (gContextObjectTable != nullptr && gContext != nullptr) {
      InterlockedExchangePointer(reinterpret_cast<void *volatile *>(gContext),
         static_cast<void *>(gContextObjectTable));
   }
   // The object must be given its own table back before the copy is released.
   // Freeing the copy while the client's swapchain still points at it turns the
   // next Present into `call [freed page + 8*slot]`, which is an execute fault
   // on a non-module address -- the same signature as a wrecked register, from a
   // completely different cause.  Restore first, then release, exactly as the
   // immediate context above does.  The chain holds a reference taken when its
   // vptr was flipped, so this object cannot have been destroyed under us.
   if (gSwapchainObject != nullptr && gSwapchainObjectTable != nullptr
       && *reinterpret_cast<void **>(gSwapchainObject) == static_cast<void *>(gSwapchainObjectTable)) {
      InterlockedExchangePointer(reinterpret_cast<void *volatile *>(gSwapchainObject),
         static_cast<void *>(gSwapchainObjectTable));
   }
   if (gSwapchainObjectTable != nullptr && gSwapchainObject != nullptr) {
      static_cast<IUnknown *>(gSwapchainObject)->Release();
      gSwapchainObject = nullptr;
   }
   gSwapchainObjectTable = nullptr;
   for (int i = 0; i < 5; ++i) gFactoryOriginals[i] = nullptr;

   // The shared depth surface and the selection are used by the sampler timer,
   // the OM detour and the Present thread.  The lock makes sure a publication
   // that was already in flight has finished before either is released.
   ID3D11Texture2D *shared = nullptr;
   ID3D11Texture2D *selected = nullptr;
   {
      DepthLock lock;
      shared = gShared;
      selected = gSelected;
      gShared = nullptr;
      gSharedDevice = nullptr;
      gSelected = nullptr;
      gSelectedScore = 0;
      gSelectedMissed = 0;
      gHandle = 0;
   }
   if (shared != nullptr) shared->Release();
   if (selected != nullptr) selected->Release();

   if (gMultithread != nullptr) {
      gMultithread->Release();
      gMultithread = nullptr;
   }
   if (gContext != nullptr) {
      gContext->Release();
      gContext = nullptr;
   }
   // Present's own context: borrowed from the OM bind, one reference kept, freed
   // on the same stop.
   if (gPresentContext != nullptr) {
      gPresentContext->Release();
      gPresentContext = nullptr;
   }
   {
      ID3D11Texture2D *presented = static_cast<ID3D11Texture2D *>(
         InterlockedExchangePointer(reinterpret_cast<void *volatile *>(&gPresentedTexture), nullptr));
      if (presented != nullptr) presented->Release();
      ID3D11Texture2D *previous = static_cast<ID3D11Texture2D *>(
         InterlockedExchangePointer(reinterpret_cast<void *volatile *>(&gPreviousPresentedTexture), nullptr));
      if (previous != nullptr) previous->Release();
   }
   // Latches are per session: a restarted stub must not believe a Present has
   // already published, or that a colour pair is still pending.
   InterlockedExchange(&gPresentBufferReused, 0);
   InterlockedExchange(&gPresentColourArmed, 0);
   InterlockedExchange(&gPresentColourLive, 0);
   InterlockedExchange(&gColourWantPending, 0);
   gBringupSwapchain = nullptr;
   gAttachTriedSwap = nullptr;
   InterlockedExchange(&gPresentHookNested, 0);
   InterlockedExchange(&gPresentedColourIndex, -1);
   gPairedPresents.store(-1, std::memory_order_relaxed);
   gColourAfterFrameBind = false;
   gColourTarget = nullptr;
   gDelayedPending = DelayedDepth{};
   gDelayedPartner = DelayedDepth{};
   gDelayedPartnerPresent = -1;
   gDelayedParkedView = nullptr;
   gDelayedNextSlot = 0;
   gPairChoicePresent = -1;
   gPairDelayedChoice = false;
   ++gGpuRingEpoch;
   // Under-UI holds keyed-mutex surfaces and views on the same device, and the
   // colour ring holds shared textures created from it: both go before gDevice.
   underui_release_all();
   gUnderUiRequestedLast = false;
   gUnderUiAckBase = 0;
   gUnderUiAckValue = 0;
   gUnderUiAckKnown = false;
   release_colour_ring();
   release_view_shape_caches();
   for (ViewportRecord &slot : gViewportRecords) clear_viewport_record(slot);
   gViewportNextSlot = 0;
   gViewportLastDsv = nullptr;
   gViewportLastResource = nullptr;
   gViewportLastLeft = 0;
   gViewportLastTop = 0;
   gViewportLastRight = 0;
   gViewportLastBottom = 0;
   release_msaa_views();
   release_msaa_device();
   if (gScannedView != nullptr) {
      gScannedView->Release();
      gScannedView = nullptr;
   }
   if (gThumbStaging != nullptr) {
      gThumbStaging->Release();
      gThumbStaging = nullptr;
   }
   gThumbWidth = 0;
   gThumbHeight = 0;
   gThumbFormat = DXGI_FORMAT_UNKNOWN;
   if (gProbeStaging != nullptr) {
      gProbeStaging->Release();
      gProbeStaging = nullptr;
   }
   gProbeWidth = 0;
   gProbeHeight = 0;
   gProbeFormat = DXGI_FORMAT_UNKNOWN;
   for (unsigned i = 0; i < kGpuDepthSlots; ++i) {
      if (gGpuSharedRtv[i] != nullptr) {
         gGpuSharedRtv[i]->Release();
         gGpuSharedRtv[i] = nullptr;
      }
      if (gGpuShared[i] != nullptr) {
         gGpuShared[i]->Release();
         gGpuShared[i] = nullptr;
      }
      gGpuToken[i] = nullptr;
   }
   if (gDevice != nullptr) {
      gDevice->Release();
      gDevice = nullptr;
   }
   if (gContextTable != nullptr) {
      VirtualFree(gContextTable, 0, MEM_RELEASE);
      gContextTable = nullptr;
   }
   if (gSwapchainTable != nullptr) {
      VirtualFree(gSwapchainTable, 0, MEM_RELEASE);
      gSwapchainTable = nullptr;
   }
   if (gCapturedView != nullptr) {
      gCapturedView->Release();
      gCapturedView = nullptr;
   }
   gSwapchain = nullptr;
   gContextObjectTable = nullptr;
   gSwapchainObjectTable = nullptr;
   gSwapchainObject = nullptr;
   gOriginalSetShader = nullptr;
   gOriginalPresent = nullptr;
   gCluster.reset();
   return ERROR_SUCCESS;
}

BOOL WINAPI DllMain(HINSTANCE module, DWORD reason, LPVOID)
{
   if (reason == DLL_PROCESS_ATTACH) DisableThreadLibraryCalls(module);
   return TRUE;
}
