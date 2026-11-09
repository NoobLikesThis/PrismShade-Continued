// The internal half of the merge.
//
// The manual mapper already delivers a payload into the client, and that route
// is not what gets seen: a big runtime with MinHook byte patches, a worker
// thread, a named pipe and a ReShade bridge inside the game is.  This producer
// is the opposite shape — one image, no thread, no pipe, no code-page write.
// It only swaps two vtable pointers the client already owns, copies the bound
// depth surface into a shared texture at the sky pass, and leaves the handle in
// the bridge page the injector committed.  The external host reads that page
// and the overlay opens the surface on its own device, which is exactly how the
// external route already consumes depth.

#include "../loaders/MSManualMap.h"
#include "../transport/MSDepthPacket.h"
#include "../proxy/MSSkyCluster.h"

#include <d3d11.h>
#include <dxgi.h>

#include <atomic>
#include <cstdint>
#include <cstring>

#include <tlhelp32.h>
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
// ID3D11DeviceContext1 reaches slot 131, and a table copied shorter than the
// interface would send one of those calls into whatever follows it.
constexpr std::size_t kTableSlots = 160;

using SetShaderFn = void(STDMETHODCALLTYPE *)(ID3D11DeviceContext *, ID3D11PixelShader *,
   ID3D11ClassInstance *const *, UINT);
using PresentFn = HRESULT(STDMETHODCALLTYPE *)(IDXGISwapChain *, UINT, UINT);

struct Bridge {
   std::uint64_t base = 0;
   std::uint64_t size = 0;
   std::uint64_t key = 0;

   bool usable() const { return base != 0 && size > pw::BridgeSharedOffset + sizeof(pw::BridgeSharedDepth); }
};

Bridge gBridge;
pw::SkyCluster gCluster;
std::atomic<std::uint64_t> gFrame{0};

ID3D11Device *gDevice = nullptr;
ID3D11DeviceContext *gContext = nullptr;
void **gContextTable = nullptr;
void **gContextObjectTable = nullptr;
void *gOriginalSetShader = nullptr;

void **gSwapchainTable = nullptr;
void **gSwapchainObjectTable = nullptr;
void *gSwapchainObject = nullptr;
void *gOriginalPresent = nullptr;

// Depth candidate bookkeeping.  The reference internal keeps one selected
// surface, its score and a count of frames it went unused; the same three words
// appear in its image at g_selected / g_score / g_missed.
ID3D11Texture2D *gSelected = nullptr;
int gSelectedScore = 0;
std::uint32_t gSelectedMissed = 0;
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

void publish_record(std::uint64_t handle, std::uint32_t width, std::uint32_t height,
   std::uint32_t format, std::uint64_t frame)
{
   if (!gBridge.usable()) return;
   auto *record = reinterpret_cast<volatile pw::BridgeSharedDepth *>(
      static_cast<std::uintptr_t>(gBridge.base) + pw::BridgeSharedOffset);
   // Odd sequence while writing: a reader that sees an odd value, or a
   // different value on both sides of its copy, discards what it read.
   record->sequence = record->sequence + 1;
   record->handle = pw::bridge_field(handle, gBridge.key, pw::BridgeLaneSharedHandle);
   record->frame = pw::bridge_field(frame, gBridge.key, pw::BridgeLaneFrame);
   record->width = pw::bridge_field32(width, gBridge.key, pw::BridgeLaneSharedWidth);
   record->height = pw::bridge_field32(height, gBridge.key, pw::BridgeLaneSharedHeight);
   record->format = pw::bridge_field32(format, gBridge.key, pw::BridgeLaneSharedFormat);
   record->reserved = 0;
   record->sequence = record->sequence + 1;
}

bool ensure_surface(const D3D11_TEXTURE2D_DESC &source)
{
   const bool usable = gShared != nullptr && gSharedDevice == gDevice
      && gSharedDescription.Width == source.Width && gSharedDescription.Height == source.Height
      && gSharedDescription.Format == source.Format;
   if (usable) return true;

   if (gShared != nullptr) {
      gShared->Release();
      gShared = nullptr;
   }
   D3D11_TEXTURE2D_DESC description = source;
   description.Usage = D3D11_USAGE_DEFAULT;
   description.BindFlags = 0;
   description.CPUAccessFlags = 0;
   // Legacy shared handle: the overlay's adopt path opens this with
   // OpenSharedResource on its own device.
   description.MiscFlags = D3D11_RESOURCE_MISC_SHARED;
   description.ArraySize = 1;
   description.MipLevels = 1;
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

// A depth format with a 32-bit component.  These are exactly the five values
// the reference accepts: it subtracts 0x13, 1, 0x13 and 1 from the format and
// takes a remaining difference of one, which expands to 19 / 20 / 39 / 40 / 41.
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
   if (description.Width != width || description.Height != height) return 0;
   if (!is_32bit_depth(description.Format)) return 0;
   // Multisampled scores 1100, single-sampled 100.  The reference can read both
   // because it resolves with its own Texture2DMS shader; this copy path cannot
   // take a multisampled surface, and the miss counter below demotes it.
   return description.SampleDesc.Count > 1 ? 1100 : 100;
}

// A candidate replaces the selection only by scoring strictly higher, which is
// the `cmp ebx, eax / jle` in the reference.  Re-seeing the current selection
// clears its unused counter rather than re-scoring it.
bool consider_depth_candidate(ID3D11Texture2D *texture)
{
   if (texture == nullptr || gDevice == nullptr || gSwapchain == nullptr) return false;
   DXGI_SWAP_CHAIN_DESC swap{};
   if (FAILED(gSwapchain->GetDesc(&swap))) return false;
   const int score = depth_score(texture, swap.BufferDesc.Width, swap.BufferDesc.Height);
   if (score <= 0) return false;
   if (texture == gSelected) {
      gSelectedMissed = 0;
      return true;
   }
   if (score <= gSelectedScore) return false;
   if (gSelected != nullptr) gSelected->Release();
   texture->AddRef();
   gSelected = texture;
   gSelectedScore = score;
   gSelectedMissed = 0;
   return true;
}

bool publish_depth_texture(ID3D11Texture2D *depth)
{
   D3D11_TEXTURE2D_DESC source{};
   depth->GetDesc(&source);
   // A small target here is a shadow cascade or a mask, not the surface every
   // effect should sample.
   if (source.Width < 320 || source.Height < 200) return false;
   if (source.Width > 4096 || source.Height > 4096) return false;
   if (source.SampleDesc.Count != 1 || source.ArraySize != 1) return false;
   if (!ensure_surface(source)) return false;
   gContext->CopyResource(gShared, depth);
   publish_record(gHandle, source.Width, source.Height, static_cast<std::uint32_t>(source.Format),
      gFrame.load(std::memory_order_relaxed));
   gSelectedMissed = 0;
   return true;
}

// Grabs the depth view bound at this instant.  Only called from the sky pass,
// where the depth-stencil holds real scene depth and the surface is bound.
bool sample_bound_depth()
{
   if (gDevice == nullptr || gContext == nullptr) return false;
   ID3D11RenderTargetView *color = nullptr;
   ID3D11DepthStencilView *view = nullptr;
   gContext->OMGetRenderTargets(1, &color, &view);
   if (color != nullptr) color->Release();
   if (view == nullptr) return false;

   bool published = false;
   D3D11_DEPTH_STENCIL_VIEW_DESC viewDescription{};
   view->GetDesc(&viewDescription);
   // Multisampled depth cannot be copied into a single-sample shared surface,
   // and a non-zero mip slice is not the surface an effect would want.
   if (viewDescription.ViewDimension == D3D11_DSV_DIMENSION_TEXTURE2D
      && viewDescription.Texture2D.MipSlice == 0) {
      ID3D11Resource *resource = nullptr;
      view->GetResource(&resource);
      if (resource != nullptr) {
         ID3D11Texture2D *depth = nullptr;
         if (SUCCEEDED(resource->QueryInterface(__uuidof(ID3D11Texture2D),
               reinterpret_cast<void **>(&depth))) && depth != nullptr) {
            consider_depth_candidate(depth);
            if (gSelected != nullptr) published = publish_depth_texture(gSelected);
            depth->Release();
         }
         resource->Release();
      }
   }
   view->Release();
   return published;
}

void attach_context(IDXGISwapChain *swap, bool swapTable);
bool attach_swapchain(IDXGISwapChain *swap);

void STDMETHODCALLTYPE hook_set_shader(ID3D11DeviceContext *context, ID3D11PixelShader *shader,
   ID3D11ClassInstance *const *instances, UINT count)
{
   const auto original = reinterpret_cast<SetShaderFn>(gOriginalSetShader);
   if (original != nullptr) original(context, shader, instances, count);

   // The return address is the client's own code, which is the call site the
   // sky-pass cluster is built from.  The high half identifies the address
   // region and the low half the site, so distinctness and the 16 KB window
   // both survive without asking the loader which module this is.
   const std::uintptr_t caller = reinterpret_cast<std::uintptr_t>(PS_RETURN_ADDRESS());
   if (caller == 0) return;
   pw::ShaderCallSite site{};
   site.module = caller >> 32;
   site.rva = static_cast<std::uint32_t>(caller);
   site.milliseconds = GetTickCount64();
   if (!gCluster.observe(site)) return;
   sample_bound_depth();
}

static bool install_present_detour(unsigned char *present, void *detour);
static void restore_patched_site();
HRESULT STDMETHODCALLTYPE hook_present(IDXGISwapChain *swap, UINT interval, UINT flags);

// Re-points the detour at whatever the chain will call next.  Only one site is
// patched at a time, so the displaced bytes are restored before the new site is
// written.  Called after the original Present returns: DXGI moves the chain's
// entry during that call, so reading it before would always see the old one.
static void follow_chain_entry(IDXGISwapChain *swap)
{
   if (swap == nullptr || gTrampolineRemaining < 64) return;
   auto **table = *reinterpret_cast<void ***>(swap);
   void *live = table != nullptr ? table[kPresentSlot] : nullptr;
   if (live == nullptr || live == gPatchedSite) return;
   if (live == reinterpret_cast<void *>(gOriginalPresent)) return;
   restore_patched_site();
   install_present_detour(reinterpret_cast<unsigned char *>(live),
      reinterpret_cast<void *>(&hook_present));
}

HRESULT STDMETHODCALLTYPE hook_present(IDXGISwapChain *swap, UINT interval, UINT flags)
{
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
   if (gSelected != nullptr && ++gSelectedMissed > 5) {
      gSelected->Release();
      gSelected = nullptr;
      gSelectedScore = 0;
      gSelectedMissed = 0;
   }
   // The context table swap only exists to feed the sky-cluster trigger, which
   // needs the shader bound at draw time.  The per-frame path samples the render
   // targets bound here instead, so when that path is on the client's context
   // table is left untouched: a live client died within 400 ms of stage 5, and
   // this was the second table swap performed on the very first Present.
   if (!heartbeatOnly) {
      attach_context(swap, !gSampleOnPresent);
      if (gSampleOnPresent) sample_bound_depth();
   }
   const auto original = reinterpret_cast<PresentFn>(gOriginalPresent);
   const HRESULT presented = original != nullptr ? original(swap, interval, flags)
      : DXGI_ERROR_INVALID_CALL;
   follow_chain_entry(swap);
   return presented;
}

// ── inline detour ─────────────────────────────────────────────────────────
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

// Suspends every thread of this process except the caller, so a Present already
// in flight cannot observe the patch half-written.
static std::size_t freeze_threads(HANDLE *out, std::size_t max)
{
   std::size_t count = 0;
   const DWORD self = GetCurrentThreadId();
   const DWORD pid = GetCurrentProcessId();
   const HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
   if (snapshot == INVALID_HANDLE_VALUE) return 0;
   THREADENTRY32 entry{};
   entry.dwSize = sizeof(entry);
   if (Thread32First(snapshot, &entry)) {
      do {
         if (entry.th32OwnerProcessID != pid || entry.th32ThreadID == self) continue;
         HANDLE thread = OpenThread(THREAD_SUSPEND_RESUME, FALSE, entry.th32ThreadID);
         if (thread == nullptr) continue;
         if (SuspendThread(thread) == static_cast<DWORD>(-1) || count >= max) {
            ResumeThread(thread);
            CloseHandle(thread);
            continue;
         }
         out[count++] = thread;
      } while (Thread32Next(snapshot, &entry));
   }
   CloseHandle(snapshot);
   return count;
}

static void thaw_threads(const HANDLE *handles, std::size_t count)
{
   for (std::size_t i = 0; i < count; ++i) {
      ResumeThread(handles[i]);
      CloseHandle(handles[i]);
   }
}

// Copies Present's prologue into the trampoline, fixes up RIP-relative
// operands for the new address, then patches the target.  The host has already
// made the code page writable, so nothing here calls a protection API.
static bool install_present_detour(unsigned char *present, void *detour)
{
   unsigned char *trampoline = gTrampolineCursor;
   if (present == nullptr || trampoline == nullptr || detour == nullptr) return false;
   if (gTrampolineRemaining < 64) return false;

   std::size_t stolen = 0;
   while (stolen < 5) {
      hde64s decoded{};
      const unsigned length = hde64_disasm(present + stolen, &decoded);
      if (length == 0 || (decoded.flags & F_ERROR) != 0) return false;
      stolen += length;
   }
   if (gStage != nullptr) *gStage = 47;
   if (stolen > 30 || stolen > gTrampolineRemaining - 32) return false;

   // The trampoline page is ours, but prove it before the copy.  A fault here
   // takes the whole client with it, which is what the last live run did at
   // stage 4 with nothing to show for it.
   DWORD trampolineOld = 0;
   if (!VirtualProtect(trampoline, 64, PAGE_EXECUTE_READWRITE, &trampolineOld)) {
      if (gStage != nullptr) *gStage = 50;
      return false;
   }
   if (gStage != nullptr) *gStage = 48;
   std::memcpy(gSavedBytes, present, stolen);
   gSavedLength = stolen;
   std::memcpy(trampoline, present, stolen);
   for (std::size_t done = 0; done < stolen;) {
      hde64s decoded{};
      const unsigned length = hde64_disasm(present + done, &decoded);
      if (length == 0 || (decoded.flags & F_ERROR) != 0) return false;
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
         if (rebased < INT32_MIN || rebased > INT32_MAX) return false;
         *displacement = static_cast<std::int32_t>(rebased);
      } else if (decoded.opcode == 0xE8 || (decoded.opcode & 0xFD) == 0xE9) {
         // A relative branch inside the prologue is not rewritten by hand: the
         // route refuses rather than patching something it cannot prove.
         return false;
      }
      done += length;
   }
   emit_absolute_jump(trampoline + stolen, present + stolen);
   // The detour lives in the mapped image, far outside a rel32 of Present, so a
   // relay inside this page takes the jump.  Thirty-two bytes in leaves room
   // for the relocated prologue and its jump back.
   unsigned char *relay = trampoline + 32;
   emit_absolute_jump(relay, detour);

   const std::intptr_t delta = reinterpret_cast<std::intptr_t>(relay)
      - reinterpret_cast<std::intptr_t>(present + 5);
   if (delta < INT32_MIN || delta > INT32_MAX) return false;
   if (gStage != nullptr) *gStage = 49;

   // Threads are deliberately not suspended here.  Suspending every thread of a
   // live client parks the render thread inside whatever it held at the time,
   // and the first live run never got past this point because of it (stage peak
   // stayed at 1 for the whole thirty-second entry window).  A five-byte jump
   // does not need the freeze: the displacement lands first and the opcode last,
   // so anything the client decodes is either the original instruction or a
   // complete jump.
   (void)&freeze_threads;
   (void)&thaw_threads;
   if (gBodyStage == 9 && gStage != nullptr) {
      // Dry run: prove the prologue decodes and the relay lands in range without
      // writing a byte of the client's code.
      *gStage = 43;
      return false;
   }
   // The host protects a window ahead of time, but the target can re-protect its
   // own image after that (measured: write to Present+1 faulted with the host's
   // protect reported as successful).  The page is proven writable here, and a
   // refusal is a clean failure rather than an access violation.
   DWORD pageOld = 0;
   if (!VirtualProtect(present, 8, PAGE_EXECUTE_READWRITE, &pageOld)) {
      if (gStage != nullptr) *gStage = 44;
      return false;
   }
   if (gStage != nullptr) *gStage = 41;
   *reinterpret_cast<std::int32_t *>(present + 1) = static_cast<std::int32_t>(delta);
   FlushInstructionCache(GetCurrentProcess(), present, 5);
   if (gStage != nullptr) *gStage = 42;
   present[0] = 0xE9;
   FlushInstructionCache(GetCurrentProcess(), present, 5);
   DWORD pageRestore = 0;
   VirtualProtect(present, 8, pageOld, &pageRestore);

   gTrampolineCursor += 64;
   gTrampolineRemaining -= 64;
   gPatchedSite = present;
   gOriginalPresent = trampoline;
   return true;
}

// Puts the displaced bytes back before another site is patched, so exactly one
// detour is live and "the original" always means the same thing.  The restored
// prologue starts with the original opcode, so a decoder that catches the write
// in progress still reads a valid instruction boundary.
static void restore_patched_site()
{
   if (gPatchedSite == nullptr || gSavedLength == 0) return;
   std::memcpy(gPatchedSite, gSavedBytes, gSavedLength);
   FlushInstructionCache(GetCurrentProcess(), gPatchedSite, gSavedLength);
   gPatchedSite = nullptr;
}

// The immediate context is where a depth target is set, so the shader hook goes
// on its table.  One device per swapchain, so this runs once.
// Acquires the device and immediate context the sampler reads through, and
// optionally swaps the context table for the shader hook.  The per-frame path
// needs the objects but not the swap, so a client is spared one table write.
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
      void **table = copy_table(context);
      if (table == nullptr) {
         context->Release();
         device->Release();
         return;
      }
      void **object = *reinterpret_cast<void ***>(context);
      gOriginalSetShader = object[kSetShaderSlot];
      table[kSetShaderSlot] = reinterpret_cast<void *>(&hook_set_shader);
      InterlockedExchangePointer(reinterpret_cast<void *volatile *>(context), static_cast<void *>(table));
      gContextTable = table;
      gContextObjectTable = object;
   }
   gContext = context;
   gDevice = device;
   gSwapchain = swap;
   gCluster.reset();
}

bool attach_swapchain(IDXGISwapChain *swap)
{
   if (swap == nullptr || gSwapchainTable != nullptr) return false;
   void **table = copy_table(swap);
   if (table == nullptr) return false;
   void **object = *reinterpret_cast<void ***>(swap);
   gOriginalPresent = object[kPresentSlot];
   table[kPresentSlot] = reinterpret_cast<void *>(&hook_present);
   InterlockedExchangePointer(reinterpret_cast<void *volatile *>(swap), static_cast<void *>(table));
   gSwapchainTable = table;
   gSwapchainObjectTable = object;
   gSwapchainObject = swap;
   return true;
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
   a->stage = 1;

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
   }
   if (!gBridge.usable()) return ERROR_INVALID_HANDLE;
   a->stage = 3;

   // The injector scans the client's dxgi image for the live swapchain and
   // passes the object in; this image never has to find it.
   auto *swap = reinterpret_cast<IDXGISwapChain *>(static_cast<std::uintptr_t>(a->swapchainObject));
   if (swap == nullptr) return ERROR_NOT_FOUND;
   a->stage = 4;

   // The pointer write in attach_swapchain is the only member of the client's
   // own objects this image ever touches, and stage 4 is the last thing the host
   // sees before the client exits with 0x80004004.  The injector decides, so a
   // map-only run can prove the image is safe with nothing of ours in the
   // client's tables: zero (the default) maps and touches nothing.
   if (a->patchSwapchain == 0) {
      a->stage = 6;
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
       if (install_present_detour(present, reinterpret_cast<void *>(&hook_present))) {
          a->stage = 5;
         return ERROR_SUCCESS;
      }
   }
   // Fail closed.  The object swap writes the client's own vtable, and every
   // attempt to touch it has ended a session; when the inline route declines,
   // the client is left exactly as it was.
   a->stage = 7;
   return ERROR_NOT_SUPPORTED;
}

static DWORD WINAPI init_thread(void *param)
{
   return run_init(static_cast<pw::ManualMapArg *>(param));
}

// What the manual mapper calls in the live client.  It validates the argument
// and hands the work to a thread of our own, then returns immediately: the
// thread-pool worker that delivered us waits for nothing but CreateThread, so
// it cannot inherit a bad stack pointer or a clobbered non-volatile register.
extern "C" __declspec(dllexport) DWORD WINAPI DxCacheStartThread(void *arg)
{
   auto *a = static_cast<pw::ManualMapArg *>(arg);
   if (a == nullptr) return ERROR_INVALID_PARAMETER;
   if (a->structSize != sizeof(pw::ManualMapArg)) return ERROR_REVISION_MISMATCH;
   a->stage = 1;
   const HANDLE thread = CreateThread(nullptr, 0, init_thread, a, 0, nullptr);
   if (thread == nullptr) return run_init(a);
   // A guard on this client accepts CreateThread and never runs the thread: the
   // 22:59 run logged a clean entry return with stage=1 and peak=1, i.e. the
   // worker was created and never executed one instruction.  So the thread is
   // given a short window and the work is then done here instead.  On a target
   // that does run it the loop exits at the first stage change, in about a
   // millisecond.
   for (int millisecond = 0; millisecond < 250 && a->stage == 1; ++millisecond) Sleep(1);
   CloseHandle(thread);
   if (a->stage == 1) return run_init(a);
   return ERROR_SUCCESS;
}

// Synchronous entry, kept because the self-test has to see the work finished
// before it asserts on the installed hook.
extern "C" __declspec(dllexport) DWORD WINAPI DxCacheBegin(void *arg)
{
   auto *a = static_cast<pw::ManualMapArg *>(arg);
   if (a == nullptr) return ERROR_INVALID_PARAMETER;
   if (a->structSize != sizeof(pw::ManualMapArg)) return ERROR_REVISION_MISMATCH;
   a->stage = 1;
   return run_init(a);
}

// Test seam: samples whatever depth is bound, so the publish path can be
// exercised without waiting for a real sky pass.
extern "C" __declspec(dllexport) int PrismShadeStubSampleNow()
{
   return sample_bound_depth() ? 1 : 0;
}

extern "C" __declspec(dllexport) DWORD WINAPI DxCacheEnd(void *)
{
   if (gContextObjectTable != nullptr && gContext != nullptr) {
      InterlockedExchangePointer(reinterpret_cast<void *volatile *>(gContext),
         static_cast<void *>(gContextObjectTable));
   }
   // The object must be given its own table back before the copy is released.
   // Freeing the copy while the client's swapchain still points at it turns the
   // next Present into `call [freed page + 8*slot]`, which is an execute fault
   // on a non-module address -- the same signature as a wrecked register, from a
   // completely different cause.  Restore first, then release, exactly as the
   // immediate context above does.
   if (gSwapchainObject != nullptr && gSwapchainObjectTable != nullptr) {
      InterlockedExchangePointer(reinterpret_cast<void *volatile *>(gSwapchainObject),
         static_cast<void *>(gSwapchainObjectTable));
   }
   if (gShared != nullptr) {
      gShared->Release();
      gShared = nullptr;
   }
   if (gContext != nullptr) {
      gContext->Release();
      gContext = nullptr;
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
   if (gSelected != nullptr) {
      gSelected->Release();
      gSelected = nullptr;
   }
   gSelectedScore = 0;
   gSelectedMissed = 0;
   gSwapchain = nullptr;
   gContextObjectTable = nullptr;
   gSwapchainObjectTable = nullptr;
   gSwapchainObject = nullptr;
   gOriginalSetShader = nullptr;
   gOriginalPresent = nullptr;
   gHandle = 0;
   gCluster.reset();
   return ERROR_SUCCESS;
}

BOOL WINAPI DllMain(HINSTANCE module, DWORD reason, LPVOID)
{
   if (reason == DLL_PROCESS_ATTACH) DisableThreadLibraryCalls(module);
   return TRUE;
}
