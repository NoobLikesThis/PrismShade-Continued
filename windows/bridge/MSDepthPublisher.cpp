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

void publisher_set_bridge(unsigned long long base, unsigned long long size)
{
   const bool usable = base != 0 && size > BridgePayloadOffset + DepthHeaderSize;
   bridgeBase = usable ? base : 0;
   bridgeKey = usable
      ? *reinterpret_cast<volatile std::uint64_t *>(static_cast<std::uintptr_t>(base) + BridgeKeyOffset)
      : 0;
   bridgeSize = usable ? size : 0;
}

void publisher_color_status(std::uint32_t reason, std::uint32_t dxgiFormat,
   std::uint32_t samples, std::uint32_t width, std::uint32_t height)
{
   // No key: this record names why the lane refused and carries no handle.
   if (bridgeBase == 0 || bridgeSize < BridgeColorStatusOffset + sizeof(BridgeColorStatus)) return;
   auto *record = reinterpret_cast<volatile BridgeColorStatus *>(
      static_cast<std::uintptr_t>(bridgeBase) + BridgeColorStatusOffset);
   record->sequence = record->sequence + 1;
   MemoryBarrier();
   record->reason = reason;
   record->dxgiFormat = dxgiFormat;
   record->samples = samples;
   record->width = width;
   record->height = height;
   record->reserved = 0;
   MemoryBarrier();
   record->sequence = record->sequence + 1;
}

void publisher_shared_depth(std::uint64_t handle, std::uint32_t width,
   std::uint32_t height, std::uint32_t format, std::uint64_t frame)
{
   if (bridgeBase == 0) return;
   auto *record = reinterpret_cast<volatile BridgeSharedDepth *>(
      static_cast<std::uintptr_t>(bridgeBase) + BridgeSharedOffset);
   record->sequence = record->sequence + 1;
   MemoryBarrier();
   record->handle = bridge_field(handle, bridgeKey, BridgeLaneSharedHandle);
   record->frame = bridge_field(frame, bridgeKey, BridgeLaneFrame);
   record->width = bridge_field32(width, bridgeKey, BridgeLaneSharedWidth);
   record->height = bridge_field32(height, bridgeKey, BridgeLaneSharedHeight);
   record->format = bridge_field32(format, bridgeKey, BridgeLaneSharedFormat);
   record->reserved = 0;
   MemoryBarrier();
   record->sequence = record->sequence + 1;
}

void publisher_shared_color(std::uint64_t handle, std::uint32_t width,
   std::uint32_t height, std::uint32_t format, std::uint64_t adapter, std::uint64_t frame)
{
   if (bridgeBase == 0 || bridgeSize < BridgeSharedColorOffset + sizeof(BridgeSharedColor)) return;
   auto *record = reinterpret_cast<volatile BridgeSharedColor *>(
      static_cast<std::uintptr_t>(bridgeBase) + BridgeSharedColorOffset);
   record->sequence = record->sequence + 1;
   MemoryBarrier();
   record->handle = bridge_field(handle, bridgeKey, BridgeLaneColorHandle);
   record->frame = bridge_field(frame, bridgeKey, BridgeLaneColorFrame);
   record->adapter = bridge_field(adapter, bridgeKey, BridgeLaneColorAdapter);
   record->width = bridge_field32(width, bridgeKey, BridgeLaneColorWidth);
   record->height = bridge_field32(height, bridgeKey, BridgeLaneColorHeight);
   record->format = bridge_field32(format, bridgeKey, BridgeLaneColorFormat);
   record->reserved = 0;
   MemoryBarrier();
   record->sequence = record->sequence + 1;
}

bool publisher_bridge_active()
{
   return bridgeBase != 0;
}

void publisher_mark_detour()
{
   if (bridgeBase == 0) return;
   auto *marker = reinterpret_cast<volatile unsigned long long *>(
      static_cast<std::uintptr_t>(bridgeBase) + BridgeMarkerOffset);
   *marker = *marker + 1;
}

// Plain stores onto the injector's page.  A frame that does not fit is
// recorded header-only rather than truncated: the reader can tell them apart
// by payloadBytes, and a short copy would hand it a corrupt depth image.
static void bridge_write(const DepthHeader &header, std::vector<float> &pixels)
{
   auto *frame = reinterpret_cast<volatile BridgeFrame *>(
      static_cast<std::uintptr_t>(bridgeBase));
   const std::size_t bytes = depth_payload_bytes(header);
   const bool fits = bytes != 0 && pixels.size() >= bytes / sizeof(float)
      && bytes <= bridgeSize - BridgePayloadOffset;
   frame->sequence = frame->sequence + 1;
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
   frame->reason = bridge_field32(
      static_cast<std::uint32_t>(fits ? header.reason : DepthReason::UnsupportedFormat), bridgeKey,
      BridgeLaneReason);
   frame->width = bridge_field32(header.width, bridgeKey, BridgeLaneWidth);
   frame->height = bridge_field32(header.height, bridgeKey, BridgeLaneHeight);
   frame->samples = bridge_field32(header.samples, bridgeKey, BridgeLaneSamples);
   frame->reserved = 0;
   if (fits) std::memcpy(reinterpret_cast<void *>(static_cast<std::uintptr_t>(bridgeBase)
      + BridgePayloadOffset), pixels.data(), bytes);
   MemoryBarrier();
   frame->sequence = frame->sequence + 1;
}

static void publish_worker(FILE *log)
{
   std::vector<float> pixels;
   const std::wstring name = depth_pipe(GetCurrentProcessId());
   while (WaitForSingleObject(stop.get(), 0) != WAIT_OBJECT_0) {
      Handle pipe(CreateNamedPipeW(name.c_str(), PIPE_ACCESS_OUTBOUND | FILE_FLAG_OVERLAPPED
         | FILE_FLAG_FIRST_PIPE_INSTANCE, PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT
         | PIPE_REJECT_REMOTE_CLIENTS, 1, 65536, 0, 0, nullptr));
      if (!pipe) { if (log) std::fprintf(log, "ERROR depth pipe creation failed Windows error=%lu\n", GetLastError()); return; }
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
   if (bridgeBase == 0 || index >= 4) return;
   auto *slot = reinterpret_cast<volatile unsigned long long *>(
      static_cast<std::uintptr_t>(bridgeBase) + ::psbridge::kFactoryCounters + index * 8);
   *slot = value;
}

}
