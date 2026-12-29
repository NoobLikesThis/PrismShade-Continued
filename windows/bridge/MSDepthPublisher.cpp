#include "MSBridgeLayout.h"
#include "MSDepthPublisher.h"
#include "../transport/MSWindowsPipe.h"
#include "../platform/MSProcessLog.h"

#include <cstring>
#include <mutex>
#include <process.h>
#include <exception>

namespace prismshade::windows {

static Handle stop;
static Handle updated;
static Handle worker;
static SrwMutex mailbox;
static DepthHeader newest{};
static std::vector<float> newestPixels;
static bool available = false;

// Bridge state.  Written once before capture_start and read from the render
// thread; unsigned long long stores are atomic on x64, so no lock is taken on
// the path that must never fault.
static unsigned long long bridgeBase = 0;
static unsigned long long bridgeKey = 0;
static unsigned long long bridgeSize = 0;

static bool bridge_usable()
{
   return bridgeBase != 0
      && ::psbridge::bridge_identity_ok(static_cast<std::uintptr_t>(bridgeBase),
         static_cast<std::size_t>(bridgeSize));
}

void publisher_set_bridge(unsigned long long base, unsigned long long size)
{
   const bool usable = base != 0 && size > BridgePayloadOffset + DepthHeaderSize;
   bridgeBase = usable ? base : 0;
   bridgeKey = usable
      ? *reinterpret_cast<volatile std::uint64_t *>(static_cast<std::uintptr_t>(base) + BridgeKeyOffset)
      : 0;
   bridgeSize = usable ? size : 0;
   if (usable) {
      // Stamp the layout this build speaks.  A reader from another build sees
      // the version and refuses the page instead of reinterpreting offsets.
      *reinterpret_cast<volatile std::uint64_t *>(
         static_cast<std::uintptr_t>(base) + ::psbridge::kBridgeIdentity) =
         ::psbridge::kBridgeIdentityValue;
   }
}

void publisher_shared_depth(std::uint64_t handle, std::uint32_t width,
   std::uint32_t height, std::uint32_t format, std::uint64_t frame)
{
   if (!bridge_usable()) return;
   auto *record = reinterpret_cast<volatile BridgeSharedDepth *>(
      static_cast<std::uintptr_t>(bridgeBase) + BridgeSharedOffset);
   // Two writers share this record (the stub and this runtime), so the sequence
   // transition is a claim: only one writer may move it to odd.  A plain
   // increment let two writers interleave their fields under one even sequence
   // and the reader accepted the mix.  A writer that finds it odd leaves the
   // record to its owner.  (The stub still increments plainly; it needs the same
   // claim before the record is fully ordered between the two.)
   const std::uint64_t before = record->sequence;
   if ((before & 1) != 0) return;
   if (InterlockedCompareExchange64(reinterpret_cast<volatile LONG64 *>(&record->sequence),
          static_cast<LONG64>(before + 1), static_cast<LONG64>(before))
       != static_cast<LONG64>(before))
      return;
   MemoryBarrier();
   record->handle = bridge_field(handle, bridgeKey, BridgeLaneSharedHandle);
   record->frame = bridge_field(frame, bridgeKey, BridgeLaneFrame);
   record->width = bridge_field32(width, bridgeKey, BridgeLaneSharedWidth);
   record->height = bridge_field32(height, bridgeKey, BridgeLaneSharedHeight);
   record->format = bridge_field32(format, bridgeKey, BridgeLaneSharedFormat);
   record->reserved = 0;
   MemoryBarrier();
   InterlockedIncrement64(reinterpret_cast<volatile LONG64 *>(&record->sequence));
}

bool publisher_bridge_active()
{
   return bridgeBase != 0;
}

void publisher_mark_detour()
{
   if (!bridge_usable()) return;
   auto *marker = reinterpret_cast<volatile unsigned long long *>(
      static_cast<std::uintptr_t>(bridgeBase) + BridgeMarkerOffset);
   *marker = *marker + 1;
}

// Plain stores onto the injector's page.  A frame that does not fit is
// recorded header-only rather than truncated: the reader can tell them apart
// by payloadBytes, and a short copy would hand it a corrupt depth image.
static void bridge_write(const DepthHeader &header, std::vector<float> &pixels)
{
   if (!bridge_usable()) return;
   auto *frame = reinterpret_cast<volatile BridgeFrame *>(
      static_cast<std::uintptr_t>(bridgeBase));
   const std::size_t bytes = depth_payload_bytes(header);
   // A header-only record carries no payload by design; only a real payload can
   // fail to fit.  When it does not fit, say the candidate was dropped for size
   // instead of blaming the client's format.
   const bool room = bytes == 0 || bytes <= bridgeSize - BridgePayloadOffset;
   const bool fits = bytes == 0 || (room && pixels.size() >= bytes / sizeof(float));
   const DepthReason reason = fits ? header.reason
      : room ? DepthReason::UnsupportedFormat : DepthReason::NoCandidate;
   // One writer at a time: the detour can run on more than one render thread.
   const std::uint64_t before = frame->sequence;
   if ((before & 1) != 0) return;
   if (InterlockedCompareExchange64(reinterpret_cast<volatile LONG64 *>(&frame->sequence),
          static_cast<LONG64>(before + 1), static_cast<LONG64>(before))
       != static_cast<LONG64>(before))
      return;
   MemoryBarrier();
   frame->headerBytes = bridge_field32(static_cast<std::uint32_t>(DepthHeaderSize), bridgeKey,
      BridgeLaneHeaderBytes);
   frame->payloadBytes = bridge_field32(fits ? static_cast<std::uint32_t>(bytes) : 0, bridgeKey,
      BridgeLanePayloadBytes);
   frame->frame = bridge_field(header.frame, bridgeKey, BridgeLaneFrame);
   frame->capturedMilliseconds = bridge_field(header.capturedMilliseconds, bridgeKey,
      BridgeLaneMilliseconds);
   frame->drawVertices = bridge_field(header.drawVertices, bridgeKey, BridgeLaneVertices);
   frame->process = bridge_field32(header.process, bridgeKey, BridgeLaneProcess);
   frame->reason = bridge_field32(static_cast<std::uint32_t>(reason), bridgeKey, BridgeLaneReason);
   frame->width = bridge_field32(header.width, bridgeKey, BridgeLaneWidth);
   frame->height = bridge_field32(header.height, bridgeKey, BridgeLaneHeight);
   frame->samples = bridge_field32(header.samples, bridgeKey, BridgeLaneSamples);
   frame->reserved = 0;
   if (fits) std::memcpy(reinterpret_cast<void *>(static_cast<std::uintptr_t>(bridgeBase)
      + BridgePayloadOffset), pixels.data(), bytes);
   MemoryBarrier();
   InterlockedIncrement64(reinterpret_cast<volatile LONG64 *>(&frame->sequence));
}

namespace {

// A DACL that grants only this user and SYSTEM.  This code runs inside the game
// process, which links no security API, so the SID comes from ntdll and the ACL
// is laid out by hand - the same shape the injector uses for its private
// handoff records.
bool account_descriptor(std::vector<std::uint8_t> &descriptor)
{
   using OpenTokenFn = LONG (NTAPI *)(HANDLE, ULONG, PHANDLE);
   using QueryTokenFn = LONG (NTAPI *)(HANDLE, ULONG, PVOID, ULONG, PULONG);
   const HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
   const auto openToken = ntdll == nullptr ? nullptr
      : reinterpret_cast<OpenTokenFn>(GetProcAddress(ntdll, "NtOpenProcessToken"));
   const auto queryToken = ntdll == nullptr ? nullptr
      : reinterpret_cast<QueryTokenFn>(GetProcAddress(ntdll, "NtQueryInformationToken"));
   if (openToken == nullptr || queryToken == nullptr) return false;
   HANDLE token = nullptr;
   if (openToken(GetCurrentProcess(), 0x0008 /* TOKEN_QUERY */, &token) < 0 || token == nullptr)
      return false;
   ULONG bytes = 0;
   queryToken(token, 1 /* TokenUser */, nullptr, 0, &bytes);
   std::vector<std::uint8_t> buffer(bytes);
   const LONG status = queryToken(token, 1, buffer.data(), bytes, &bytes);
   CloseHandle(token);
   if (status < 0 || bytes < sizeof(TOKEN_USER)) return false;
   const auto *user = reinterpret_cast<const TOKEN_USER *>(buffer.data());
   if (user->User.Sid == nullptr) return false;
   const auto *raw = reinterpret_cast<const std::uint8_t *>(user->User.Sid);
   const std::size_t length = 8 + 4 * static_cast<std::size_t>(
      reinterpret_cast<const SID *>(user->User.Sid)->SubAuthorityCount);
   if (static_cast<std::size_t>(raw - buffer.data()) + length > bytes) return false;

   constexpr std::uint8_t kSystemSid[] = {0x01, 0x01, 0, 0, 0, 0, 0, 5, 0x12, 0, 0, 0};
   const std::size_t userAce = sizeof(ACCESS_ALLOWED_ACE) - sizeof(DWORD) + length;
   const std::size_t systemAce = sizeof(ACCESS_ALLOWED_ACE) - sizeof(DWORD) + sizeof(kSystemSid);
   const std::size_t aclBytes = sizeof(ACL) + userAce + systemAce;
   descriptor.assign(sizeof(SECURITY_DESCRIPTOR) + aclBytes, 0);
   auto *sd = reinterpret_cast<SECURITY_DESCRIPTOR *>(descriptor.data());
   auto *acl = reinterpret_cast<ACL *>(descriptor.data() + sizeof(SECURITY_DESCRIPTOR));
   sd->Revision = SECURITY_DESCRIPTOR_REVISION;
   sd->Control = SE_SELF_RELATIVE | SE_DACL_PRESENT;
   sd->Dacl = acl;
   acl->AclRevision = ACL_REVISION;
   acl->AclSize = static_cast<WORD>(aclBytes);
   acl->AceCount = 2;
   std::uint8_t *at = reinterpret_cast<std::uint8_t *>(acl) + sizeof(ACL);
   const auto add = [&at](const std::uint8_t *sid, std::size_t sidLength) {
      auto *ace = reinterpret_cast<ACCESS_ALLOWED_ACE *>(at);
      ace->Header.AceType = ACCESS_ALLOWED_ACE_TYPE;
      ace->Header.AceSize =
         static_cast<WORD>(sizeof(ACCESS_ALLOWED_ACE) - sizeof(DWORD) + sidLength);
      ace->Mask = 0x1F01FF;   // FILE_ALL_ACCESS
      std::memcpy(&ace->SidStart, sid, sidLength);
      at += ace->Header.AceSize;
   };
   add(raw, length);
   add(kSystemSid, sizeof(kSystemSid));
   return true;
}

} // namespace

// One named-pipe instance with the account-only DACL.  Declared by the colour
// publisher in the same library; the pipe route is development-only and these
// are its only two callers.
Handle create_publisher_pipe(const wchar_t *name, DWORD openMode, DWORD pipeMode, DWORD buffer)
{
   std::vector<std::uint8_t> descriptor;
   SECURITY_ATTRIBUTES attributes{sizeof(SECURITY_ATTRIBUTES), nullptr, FALSE};
   if (account_descriptor(descriptor)) attributes.lpSecurityDescriptor = descriptor.data();
   return Handle(CreateNamedPipeW(name,
      openMode | FILE_FLAG_OVERLAPPED | FILE_FLAG_FIRST_PIPE_INSTANCE,
      pipeMode | PIPE_REJECT_REMOTE_CLIENTS, 1, buffer, 0, 0,
      attributes.lpSecurityDescriptor != nullptr ? &attributes : nullptr));
}

static void publish_worker(FILE *log)
{
   std::vector<float> pixels;
   const std::wstring name = depth_pipe(GetCurrentProcessId());
   DWORD lastError = 0;
   while (WaitForSingleObject(stop.get(), 0) != WAIT_OBJECT_0) {
      Handle pipe(create_publisher_pipe(name.c_str(), PIPE_ACCESS_OUTBOUND,
         PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT, 65536));
      if (!pipe) {
         // A squatter or a transient error must not end publishing for the
         // session; back off and try again, logging only when the reason changes.
         const DWORD error = GetLastError();
         if (log && error != lastError)
            std::fprintf(log, "ERROR depth pipe creation failed Windows error=%lu\n", error);
         lastError = error;
         if (WaitForSingleObject(stop.get(), 1000) == WAIT_OBJECT_0) break;
         continue;
      }
      lastError = 0;
      if (!pipe_connect(pipe.get(), stop.get(), 1000)) continue;
      const HANDLE events[] = {stop.get(), updated.get()};
      while (WaitForMultipleObjects(2, events, FALSE, 1000) != WAIT_OBJECT_0) {
         DepthHeader header{};
         {
            std::lock_guard<SrwMutex> guard(mailbox);
            if (!available) continue;
            header = newest;
            pixels.swap(newestPixels);
            available = false;
         }
         DepthPacket packet = encode_depth(header);
         if (!pipe_transfer(pipe.get(), packet.data(), static_cast<DWORD>(packet.size()), true, stop.get(), 1000)) break;
         const DWORD bytes = depth_payload_bytes(header);
         if (bytes != 0 && !pipe_transfer(pipe.get(), pixels.data(), bytes, true, stop.get(), 1000)) break;
      }
      DisconnectNamedPipe(pipe.get());
   }
}

static unsigned int __stdcall worker_entry(void *)
{
   try {
      ProcessLog log(module_directory(reinterpret_cast<LPCWSTR>(&worker_entry)), L"capture-depth");
      if (log.file()) std::fputs("START depth publisher worker\n", log.file());
      try { publish_worker(log.file()); }
      catch (const std::exception &error) { if (log.file()) std::fprintf(log.file(), "ERROR depth publisher exception: %s\n", error.what()); }
      catch (...) { if (log.file()) std::fputs("ERROR depth publisher unknown exception\n", log.file()); }
      if (log.file()) std::fprintf(log.file(), "STOP depth publisher requested=%u\n",
         WaitForSingleObject(stop.get(), 0) == WAIT_OBJECT_0 ? 1U : 0U);
   } catch (...) { OutputDebugStringW(L"PrismShade depth publisher diagnostics failed\n"); }
   return 0;
}

bool publisher_start()
{
   // With a bridge set, the page store is the whole publisher and no worker is
   // needed.  Without one, the pipe worker only exists in a development build:
   // it would otherwise put a thread, a named pipe and a log file inside the
   // game for no gain.
   if (bridgeBase != 0) return false;
#if defined(PRISMSHADE_ALLOW_PIPE_PUBLISHER)
   stop.reset(CreateEventW(nullptr, TRUE, FALSE, nullptr));
   updated.reset(CreateEventW(nullptr, FALSE, FALSE, nullptr));
   if (!stop || !updated) return false;
   worker.reset(reinterpret_cast<HANDLE>(_beginthreadex(nullptr, 0, worker_entry, nullptr, 0, nullptr)));
   return static_cast<bool>(worker);
#else
   return false;
#endif
}

void publisher_stop()
{
   if (stop) SetEvent(stop.get());
   if (worker) WaitForSingleObject(worker.get(), INFINITE);
   worker.reset();
   std::lock_guard<SrwMutex> guard(mailbox);
   available = false;
   newestPixels.clear();
   stop.reset();
   updated.reset();
}

void publish_depth(const DepthHeader &header, std::vector<float> &pixels)
{
   if (bridgeBase != 0) { bridge_write(header, pixels); return; }
   std::unique_lock<SrwMutex> guard(mailbox, std::try_to_lock);
   if (!guard || !updated) return;
   const std::size_t expected = depth_payload_bytes(header) / sizeof(float);
   if (pixels.size() != expected) return;
   if (header.frame < newest.frame) return;
   newest = header;
   if (expected == 0) newestPixels.clear();
   else newestPixels.swap(pixels);
   available = true;
   SetEvent(updated.get());
}

}

namespace prismshade::windows {

void publisher_diag_value(unsigned index, unsigned long long value)
{
   if (!bridge_usable() || index >= 4) return;
   auto *slot = reinterpret_cast<volatile unsigned long long *>(
      static_cast<std::uintptr_t>(bridgeBase) + ::psbridge::kFactoryCounters + index * 8);
   *slot = value;
}

}
