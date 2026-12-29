#include "MSOverlayFeed.h"

#include "../bridge/MSBridgeLayout.h"
#include "../transport/MSBridgeRing.h"

#include <cstring>
#include <exception>

namespace prismshade::windows {

bool OverlayFeed::start(FILE *log)
{
   log_ = log;
   stopped_.reset(CreateEventW(nullptr, TRUE, FALSE, nullptr));
   if (!stopped_) return false;
   bridgeWakeEvent_.reset(CreateEventW(nullptr, FALSE, FALSE, nullptr));
   if (!bridgeWakeEvent_) return false;
   bridgeWakeHandle_.store(bridgeWakeEvent_.get(), std::memory_order_release);
   bridgeColorEvent_.reset(CreateEventW(nullptr, TRUE, FALSE, nullptr));
   if (!bridgeColorEvent_) return false;
   sceneRequestEvent_.reset(CreateEventW(nullptr, FALSE, FALSE, nullptr));
   if (!sceneRequestEvent_) return false;
   wchar_t doneName[64]{};
   _snwprintf_s(doneName, _countof(doneName), _TRUNCATE, L"Local\\PrismShadeSceneDone-%lu",
      static_cast<unsigned long>(process_));
   sceneDoneEvent_.reset(CreateEventW(nullptr, FALSE, FALSE, doneName));
   if (!sceneDoneEvent_) return false;
   try {
      colorWorker_ = std::thread([this] {
         try { receive_color(); }
         catch (const std::exception &error) { if (log_) std::fprintf(log_, "ERROR color worker exception: %s\n", error.what()); failure_ = ERROR_UNHANDLED_EXCEPTION; }
         catch (...) { if (log_) std::fputs("ERROR color worker unknown exception\n", log_); failure_ = ERROR_UNHANDLED_EXCEPTION; }
      });
      depthWorker_ = std::thread([this] {
         try { receive_depth(); }
         catch (const std::exception &error) { if (log_) std::fprintf(log_, "ERROR depth worker exception: %s\n", error.what()); failure_ = ERROR_UNHANDLED_EXCEPTION; }
         catch (...) { if (log_) std::fputs("ERROR depth worker unknown exception\n", log_); failure_ = ERROR_UNHANDLED_EXCEPTION; }
      });
      bridgeWorker_ = std::thread([this] {
         try { receive_bridge(); }
         catch (const std::exception &error) { if (log_) std::fprintf(log_, "ERROR bridge worker exception: %s\n", error.what()); }
         catch (...) { if (log_) std::fputs("ERROR bridge worker unknown exception\n", log_); }
      });
   } catch (...) {
      failure_ = ERROR_UNHANDLED_EXCEPTION;
      stop();
      return false;
   }
   return true;
}

void OverlayFeed::stop()
{
   bridgeWakeHandle_.store(nullptr, std::memory_order_release);
   if (stopped_) SetEvent(stopped_.get());
   if (colorWorker_.joinable()) colorWorker_.join();
   if (depthWorker_.joinable()) depthWorker_.join();
   if (bridgeWorker_.joinable()) bridgeWorker_.join();
   close_pass_ring();
   stopped_.reset();
   bridgeWakeEvent_.reset();
   bridgeColorEvent_.reset();
   sceneRequestEvent_.reset();
   sceneDoneEvent_.reset();
   {
      std::lock_guard<std::mutex> guard(cameraLock_);
      cameraProcess_.reset();
   }
   {
      std::lock_guard<std::mutex> guard(cameraCacheLock_);
      cachedCamera_ = CachedCamera{};
   }
}

void OverlayFeed::receive_color()
{
   while (WaitForSingleObject(stopped_.get(), 0) != WAIT_OBJECT_0) {
      Handle pipe(CreateFileW(color_pipe(process_).c_str(), GENERIC_READ, 0, nullptr,
         OPEN_EXISTING, FILE_FLAG_OVERLAPPED, nullptr));
      if (!pipe) {
         colorError_ = GetLastError();
         WaitForSingleObject(stopped_.get(), bridgeColorActive_.load(std::memory_order_relaxed) ? 2000 : 100);
         continue;
      }
      colorError_ = ERROR_SUCCESS;
      Receiver receiver;
      while (WaitForSingleObject(stopped_.get(), 0) != WAIT_OBJECT_0) {
         ColorPacket packet{};
         if (!pipe_transfer(pipe.get(), packet.data(), static_cast<DWORD>(packet.size()), false, stopped_.get(), 1500)) { colorError_ = GetLastError(); break; }
         ColorFrame frame{};
         const ULONGLONG now = GetTickCount64();
         if (!decode_color(packet, frame) || receiver.accept(frame.frame, now) != Error::None) { colorError_ = ERROR_INVALID_DATA; break; }
         if (!color_fresh(frame, now, 1000)) continue;
         std::lock_guard<std::mutex> guard(colorLock_);
         color_ = frame;
         colorConnected_ = true;
      }
      std::lock_guard<std::mutex> guard(colorLock_);
      colorConnected_ = false;
   }
}

void OverlayFeed::receive_depth()
{
   std::vector<float> pixels;
   const std::wstring name = depth_pipe(process_);
   unsigned openFailures = 0;
   while (WaitForSingleObject(stopped_.get(), 0) != WAIT_OBJECT_0) {
      Handle pipe(CreateFileW(name.c_str(), GENERIC_READ, 0, nullptr,
         OPEN_EXISTING, FILE_FLAG_OVERLAPPED, nullptr));
      if (!pipe) {
         depthError_ = GetLastError();
         // The server holds the name for a 500 ms connect window and then the
         // instance goes away, so every open in that gap returns ERROR_PIPE_BUSY.
         // Sleeping on it without WaitNamedPipe walks past window after window;
         // the call parks until an instance is listening, then the open lands.
         if (depthError_ == ERROR_PIPE_BUSY) {
            if (!WaitNamedPipeW(name.c_str(), 500)
                && WaitForSingleObject(stopped_.get(), 10) == WAIT_OBJECT_0)
               break;
            continue;
         }
         if (openFailures++ < 3 && log_)
            std::fprintf(log_, "depth pipe open failed error=%lu\n",
               static_cast<unsigned long>(depthError_.load()));
         WaitForSingleObject(stopped_.get(), bridgeColorActive_.load(std::memory_order_relaxed) ? 2000 : 100);
         continue;
      }
      openFailures = 0;
      depthError_ = ERROR_SUCCESS;
      std::uint64_t lastFrame = 0;
      while (WaitForSingleObject(stopped_.get(), 0) != WAIT_OBJECT_0) {
         DepthPacket packet{};
         if (!pipe_transfer(pipe.get(), packet.data(), static_cast<DWORD>(packet.size()), false, stopped_.get(), 1500)) { depthError_ = GetLastError(); break; }
         DepthHeader header{};
         const bool decoded = decode_depth(packet, header);
         if (!decoded || header.process != process_) {
            depthError_ = ERROR_INVALID_DATA;
            if (openFailures++ < 3 && log_)
               std::fprintf(log_, "depth header rejected decode=%u process=%u want=%u\n", decoded ? 1U : 0U, header.process, process_);
            break;
         }
         const DWORD bytes = depth_payload_bytes(header);
         pixels.resize(bytes / sizeof(float));
         if (bytes && !pipe_transfer(pipe.get(), pixels.data(), bytes, false, stopped_.get(), 1500)) { depthError_ = GetLastError(); break; }
         const ULONGLONG now = GetTickCount64();
         // A byte take is a snapshot of a surface that changes slowly: the
         // producer publishes once per window, so a one second gate threw away
         // every frame it ever sent.  Depth bytes stay valid for half a minute;
         // the frame counter still guards against replays.
         const ULONGLONG staleMs = header.reason == DepthReason::DepthBytes ? 30000ULL : 1000ULL;
         if (header.frame <= lastFrame || now < header.capturedMilliseconds || now - header.capturedMilliseconds > staleMs) continue;
         lastFrame = header.frame;
         std::lock_guard<std::mutex> guard(depthLock_);
         depth_ = header;
         pixels_.swap(pixels);
         depthAvailable_ = true;
         pipeDepthMilliseconds_.store(now);
      }
      std::lock_guard<std::mutex> guard(depthLock_);
      depth_.reason = DepthReason::Stopped;
      depth_.capturedMilliseconds = GetTickCount64();
      pixels_.clear();
      depthAvailable_ = true;
   }
}

// Bridge fallback.  The host route publishes depth into the bridge page named
// by %TEMP%\prismshade-bridge-<pid>.txt (a 32x18 thumbnail at 0xC00 with its
// header at 0xB88) and writes nothing to the pipe, so without this the overlay
// comes up with no depth at all.  It only publishes when the pipe is not
// producing, and only when the thumbnail's sample counter has moved.
// Drains the client's pass-order ring into a file while the flag exists. The ring
// itself is written by the stub, which cannot open files; this side has a CRT and
// already holds a read handle on the client.
void OverlayFeed::close_pass_ring()
{
   if (passRingFile_ != nullptr) {
      std::fclose(passRingFile_);
      passRingFile_ = nullptr;
   }
   passRingLast_ = 0;
   passRingLastCheck_ = 0;
   passRingNotedEmpty_ = false;
   passRingEmptyReported_ = false;
}

void OverlayFeed::drain_pass_ring(HANDLE process, std::uintptr_t base)
{
   namespace ring = prismshade::windows::bridge;
   if (passRingEntries_.size() != ring::kPassRingCapacity) {
      passRingEntries_.resize(ring::kPassRingCapacity);
   }

   const DWORD now = GetTickCount();
   // Check the flag file once a second even while no file is open: with
   // `file == nullptr` short-circuiting the age test this ran GetTempPathW and
   // GetFileAttributesW on every ring drain (125 times a second).
   if (passRingLastCheck_ == 0 || now - passRingLastCheck_ > 1000) {
      passRingLastCheck_ = now;
      wchar_t folder[MAX_PATH]{};
      if (GetTempPathW(MAX_PATH, folder) == 0) return;
      wchar_t flag[MAX_PATH]{};
      _snwprintf_s(flag, MAX_PATH, _TRUNCATE, L"%lsprismshade-pass-order.flag", folder);
      const bool wanted = GetFileAttributesW(flag) != INVALID_FILE_ATTRIBUTES;
      if (wanted && passRingFile_ == nullptr) {
         wchar_t path[MAX_PATH]{};
         _snwprintf_s(path, MAX_PATH, _TRUNCATE, L"%lsprismshade-pass-order-%lu.log", folder,
            static_cast<unsigned long>(process_));
         FILE *opened = nullptr;
         if (_wfopen_s(&opened, path, L"w") == 0 && opened != nullptr) {
            passRingFile_ = opened;
            passRingLast_ = 0;
            passRingNotedEmpty_ = false;
            passRingEmptyReported_ = false;
            std::fprintf(passRingFile_, "# pass order for pid %lu: sequence kind targets depth\n",
               static_cast<unsigned long>(process_));
            std::fflush(passRingFile_);
         }
      } else if (!wanted && passRingFile_ != nullptr) {
         std::fclose(passRingFile_);
         passRingFile_ = nullptr;
      }
   }
   if (passRingFile_ == nullptr) return;

   ring::PassRingHeader header{};
   if (!ReadProcessMemory(process, reinterpret_cast<LPCVOID>(base + ring::kPassRingOffset), &header,
          sizeof(header), nullptr)) {
      return;
   }
   // The detour counters at 0x5A0 prove the stub's code runs at all; the ring
   // proves the new recorder inside it runs. One without the other says which
   // half is wrong, so both go in the file.
   std::uint64_t counters[8]{};
   ReadProcessMemory(process, reinterpret_cast<LPCVOID>(base + 0x5A0), counters, sizeof(counters), nullptr);
   if (!passRingNotedEmpty_) {
      passRingNotedEmpty_ = true;
      std::fprintf(passRingFile_, "# counters om33=%llu om34=%llu clear=%llu views=%llu tries=%llu ok=%llu shader=%llu\n",
         static_cast<unsigned long long>(counters[0]), static_cast<unsigned long long>(counters[1]),
         static_cast<unsigned long long>(counters[2]), static_cast<unsigned long long>(counters[3]),
         static_cast<unsigned long long>(counters[4]), static_cast<unsigned long long>(counters[5]),
         static_cast<unsigned long long>(counters[6]));
      std::fflush(passRingFile_);
   }
   if (header.write == passRingLast_) {
      // A stub that is not recording leaves no trace at all, and "no entries"
      // and "no file" look the same after the fact. Say which one it is.
      if (header.write == 0 && !passRingEmptyReported_) {
         passRingEmptyReported_ = true;
         std::fputs("# ring empty: the stub in this client is not recording\n", passRingFile_);
         std::fflush(passRingFile_);
      }
      return;
   }

   std::uint32_t from = passRingLast_;
   if (header.write - from > ring::kPassRingCapacity) {
      // The ring wrapped while this side was away; take what is still there.
      from = header.write - ring::kPassRingCapacity;
   }
   const std::size_t bytes = static_cast<std::size_t>(ring::kPassRingCapacity) * sizeof(ring::PassRingEntry);
   if (!ReadProcessMemory(process,
          reinterpret_cast<LPCVOID>(base + ring::kPassRingOffset + sizeof(ring::PassRingHeader)),
          passRingEntries_.data(), bytes, nullptr)) {
      return;
   }
   for (std::uint32_t sequence = from; sequence != header.write; ++sequence) {
      const ring::PassRingEntry &entry = passRingEntries_[sequence % ring::kPassRingCapacity];
      if (entry.sequence != sequence) continue;   // overwritten before it was read
      std::fprintf(passRingFile_, "%u %u %u %u\n", entry.sequence, entry.kind, entry.targets, entry.depth);
   }
   std::fflush(passRingFile_);
   passRingLast_ = header.write;
}

void OverlayFeed::receive_bridge()
{
   const std::uintptr_t kThumb = 0xC00;
   const std::uintptr_t kHeader = 0xB88;
   const std::size_t kWidth = 32;
   const std::size_t kHeight = 18;
   // Under-UI polls pace the stub's 3 ms scene round trip: both the request
   // read and the done write ride this loop, so 2 ms could not meet the wait.
   // 0.5 ms is the compromise - responsive enough to hit the budget, half the
   // ReadProcessMemory volume of the old 0.25 ms spin.
   constexpr double kUnderUiPollMilliseconds = 0.5;
   constexpr double kBurstPollMilliseconds = 0.25;
   std::uint64_t lastSamples = 0;
   std::uint64_t lastGpuFrame = 0;
   std::uint64_t lastColourFrame = 0;
   // Looks per second the client published, and looks this reader actually saw.
   // The difference is the reader; colour-rate minus seen is the reader losing
   // frames, seen minus the overlay's capture is the renderer losing them.
   std::uint64_t seenColourFrames = 0;
   std::uint64_t previousSeenColour = 0;
   std::uint64_t lastColourStage = ~static_cast<std::uint64_t>(0);
   std::uint64_t colourLogged = 0;
   std::uint64_t gpuLoggedHandle = 0;
   std::uint32_t gpuLoggedWidth = 0;
   std::uint32_t gpuLoggedHeight = 0;
   ULONGLONG gpuLoggedAt = 0;
   ULONGLONG syncLoggedAt = 0;
   std::uint64_t previousDepthFrames = 0;
   std::uint64_t previousColourFrames = 0;
   std::uint64_t lastColourSource = 0;
   unsigned drainPass = 0;
   std::uint64_t sequence = 0;
   // A high-resolution waitable timer wakes in well under a millisecond instead
   // of rounding the 1 ms/4 ms polling waits up to the 15.6 ms system tick.
   Handle bridgeTimer(CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS));
   if (!bridgeTimer) bridgeTimer.reset(CreateWaitableTimerExW(nullptr, nullptr, 0, TIMER_ALL_ACCESS));
   // One process handle for the life of the feed: opening one every 16 ms was
   // the bridge thread's own 30 a second ceiling, and it starved colour.
   HANDLE cachedProcess = nullptr;
   std::uintptr_t cachedBase = 0;
   ULONGLONG baseReadAt = 0;
   std::uint64_t gpu[4]{};
   bool gpuReadable = false;
   ULONGLONG lastGpuPollAt = 0;
   bool gpuPolled = false;
   std::vector<float> pixels(kWidth * kHeight, 0.0f);
   // The host-side under-UI switch lives in the client's bridge page.  The read
   // handle stays read-only; a read/write handle is opened lazily for the switch,
   // heartbeat and ack words and a refusal is retried on a slow beat, logged once.
   HANDLE writeProcess = nullptr;
   bool wroteUnderUi = false;
   std::uintptr_t writtenUnderUiBase = 0;
   std::uint64_t writtenUnderUiValue = 0;
   bool wroteCameraWanted = false;
   std::uint64_t writtenCameraWantedValue = ~static_cast<std::uint64_t>(0);
   bool underUiWriteLogged = false;
   ULONGLONG underUiRetryAt = 0;
   ULONGLONG lastHeartbeat = 0;
   // First tick a poll read no ack while the scene is supposed to be graded.
   // The stub keeps the ack sticky across late frames; only a sustained gap is
   // a broken round trip and stands the overlay's chain back up.
   ULONGLONG ackMissSince = 0;
   constexpr ULONGLONG kAckGraceMilliseconds = 500;
   float writtenParams[5] = {0.0f, 0.0f, 0.0f, 0.0f, 0.0f};
   bool wroteParams = false;
   std::uintptr_t cachedSize = 0;
   std::uintptr_t sceneReadBase = 0;
   std::uint64_t lastSceneRequestFrame = 0;
   std::uintptr_t sceneWriteBase = 0;
   const std::uint64_t kSceneWriteUnknown = ~static_cast<std::uint64_t>(0);
   std::uint64_t writtenSceneDone = kSceneWriteUnknown;
   std::uint64_t writtenSceneReady = kSceneWriteUnknown;
   const auto wait_ms = [&](double milliseconds) {
      // Never sleep if the render thread already published a new sceneDone frame!
      if (sceneDone_.load(std::memory_order_acquire) != writtenSceneDone
          && writeProcess != nullptr && cachedBase != 0) {
         return;
      }
      if (bridgeTimer) {
         LARGE_INTEGER due{};
         due.QuadPart = -static_cast<LONGLONG>(milliseconds * 10000.0);
         if (SetWaitableTimer(bridgeTimer.get(), &due, 0, nullptr, nullptr, FALSE)) {
            HANDLE handles[3] = {stopped_.get(), bridgeWakeEvent_.get(), bridgeTimer.get()};
            WaitForMultipleObjects(3, handles, FALSE, static_cast<DWORD>(milliseconds) + 50);
            return;
         }
      }
      DWORD fallback = static_cast<DWORD>(milliseconds);
      if (fallback == 0) fallback = 1;
      HANDLE handles[2] = {stopped_.get(), bridgeWakeEvent_.get()};
      WaitForMultipleObjects(2, handles, FALSE, fallback);
   };
   const auto forget_bridge_writer = [&]() {
      if (writeProcess != nullptr) {
         // Tell the stub to stop before the handle goes: the switch alone
         // would keep it grading and stalling the client until the heartbeat
         // went stale.
         if (wroteUnderUi && writtenUnderUiValue != 0 && writtenUnderUiBase != 0) {
            SIZE_T wrote = 0;
            const std::uint64_t zero = 0;
            WriteProcessMemory(writeProcess,
               reinterpret_cast<LPVOID>(writtenUnderUiBase + ::psbridge::kUnderUi),
               &zero, sizeof(zero), &wrote);
            WriteProcessMemory(writeProcess,
               reinterpret_cast<LPVOID>(writtenUnderUiBase + ::psbridge::kUnderUiHeartbeat),
               &zero, sizeof(zero), &wrote);
         }
         CloseHandle(writeProcess);
         writeProcess = nullptr;
      }
      wroteUnderUi = false;
      writtenUnderUiBase = 0;
      writtenUnderUiValue = ~0ULL;
      wroteCameraWanted = false;
      writtenCameraWantedValue = ~0ULL;
      wroteParams = false;
      lastHeartbeat = 0;
      underUiAck_.store(0, std::memory_order_relaxed);
      ackMissSince = 0;
      sceneWriteBase = 0;
      writtenSceneDone = kSceneWriteUnknown;
      writtenSceneReady = kSceneWriteUnknown;
   };
   // Single-page coalesced snapshot spanning kGpuHandle (0x16D0) through the
   // end of kUnderUiScene (0x1FE8): 2,328 bytes inside one 4 KB virtual page.
   // Collapses 4..17 per-poll ReadProcessMemory syscalls down to 1 (idle) or 2
   // (on frame change, tear-checking colour, depth handle, GPU block & viewport).
   constexpr std::uintptr_t kSnapStart = ::psbridge::kGpuHandle;
   constexpr std::uintptr_t kSnapEnd = ::psbridge::kUnderUiScene + 8 * sizeof(std::uint64_t);
   constexpr std::size_t kSnapBytes = static_cast<std::size_t>(kSnapEnd - kSnapStart);
   static_assert(kSnapStart < kSnapEnd && kSnapBytes <= 4096, "bridge snapshot must fit in one page");
   constexpr std::uintptr_t kCamStart = ::psbridge::kCamera;
   constexpr std::uintptr_t kCamEnd = ::psbridge::kCameraSequence + sizeof(std::uint64_t);
   constexpr std::size_t kCamBytes = static_cast<std::size_t>(kCamEnd - kCamStart);
   static_assert(kCamStart >= kSnapStart && kCamEnd <= kSnapEnd, "camera block must sit inside bridge snapshot");
   std::uint8_t snapA[kSnapBytes]{};
   std::uint8_t snapB[kSnapBytes]{};
   auto snap_copy = [](const std::uint8_t *buf, std::uintptr_t absOffset, void *dst, std::size_t bytes) {
      std::memcpy(dst, buf + (absOffset - kSnapStart), bytes);
   };
   const auto cache_camera_from_pair = [&](const std::uint8_t *camBufA, const std::uint8_t *camBufB) {
      if (std::memcmp(camBufA, camBufB, kCamBytes) != 0) return;
      std::uint64_t seq = 0;
      std::memcpy(&seq, camBufB + (::psbridge::kCameraSequence - kCamStart), sizeof(seq));
      if ((seq & 1ULL) != 0) return;
      std::uint64_t valid = 0;
      std::uint64_t tick = 0;
      std::memcpy(&valid, camBufB + (::psbridge::kCameraValid - kCamStart), sizeof(valid));
      std::memcpy(&tick, camBufB + (::psbridge::kCameraTick - kCamStart), sizeof(tick));
      CachedCamera next{};
      next.sequence = seq;
      next.tick = tick;
      next.capturedMs = GetTickCount64();
      if (valid == 1) {
         std::memcpy(next.values, camBufB, sizeof(next.values));
         next.valid = true;
      }
      std::lock_guard<std::mutex> guard(cameraCacheLock_);
      cachedCamera_ = next;
   };
   const auto service_under_ui = [&](std::uintptr_t base, std::uintptr_t size,
      const std::uint8_t *snapshot) {
      if (size < ::psbridge::kUnderUiScene + 8 * sizeof(std::uint64_t)) return;
      if (cachedProcess != nullptr) {
         if (sceneReadBase != base) {
            sceneReadBase = base;
            lastSceneRequestFrame = 0;
            underUiAck_.store(0, std::memory_order_relaxed);
            ackMissSince = 0;
         }
         std::uint64_t scene[8]{};
         bool haveScene = false;
         if (snapshot != nullptr) {
            snap_copy(snapshot, ::psbridge::kUnderUiScene, scene, sizeof(scene));
            haveScene = true;
         } else {
            SIZE_T sceneRead = 0;
            haveScene = ReadProcessMemory(cachedProcess,
                   reinterpret_cast<LPCVOID>(base + ::psbridge::kUnderUiScene),
                   scene, sizeof(scene), &sceneRead)
                && sceneRead == sizeof(scene);
         }
         if (haveScene && scene[0] != lastSceneRequestFrame) {
            if (scene[0] < lastSceneRequestFrame) {
               // The stub restarted its request counter: whatever the old ack
               // stood for has been torn down.
               underUiAck_.store(0, std::memory_order_relaxed);
               ackMissSince = 0;
            }
            lastSceneRequestFrame = scene[0];
            // Refresh tear-checked camera cache BEFORE waking the Under-UI render thread
            // so OverlayFeed::camera() serves the exact current frame with 0 render-thread syscalls.
            if (snapshot != nullptr && cameraWanted_.load(std::memory_order_relaxed) != 0) {
               std::uint8_t camA[kCamBytes]{};
               std::uint8_t camB[kCamBytes]{};
               std::memcpy(camA, snapshot + (kCamStart - kSnapStart), kCamBytes);
               for (int attempt = 0; attempt < 4; ++attempt) {
                  SIZE_T camGot = 0;
                  if (!ReadProcessMemory(cachedProcess, reinterpret_cast<LPCVOID>(base + kCamStart),
                         camB, kCamBytes, &camGot) || camGot != kCamBytes) {
                     break;
                  }
                  if (std::memcmp(camA, camB, kCamBytes) == 0) {
                     cache_camera_from_pair(camA, camB);
                     break;
                  }
                  std::memcpy(camA, camB, kCamBytes);
               }
            }
            SceneRequest request{};
            request.frame = scene[0];
            request.colourHandle = scene[2];
            request.depthHandle = scene[3];
            request.width = static_cast<std::uint32_t>(scene[4]);
            request.height = static_cast<std::uint32_t>(scene[5]);
            request.format = static_cast<std::uint32_t>(scene[6]);
            std::uint64_t viewport[4]{};
            bool haveViewport = false;
            if (snapshot != nullptr) {
               snap_copy(snapshot, ::psbridge::kSceneViewport, viewport, sizeof(viewport));
               haveViewport = true;
            } else {
               SIZE_T viewportRead = 0;
               haveViewport = ReadProcessMemory(cachedProcess,
                      reinterpret_cast<LPCVOID>(base + ::psbridge::kSceneViewport),
                      viewport, sizeof(viewport), &viewportRead)
                   && viewportRead == sizeof(viewport);
            }
            if (haveViewport) {
               for (int i = 0; i < 4; ++i) {
                  request.rect[i] = static_cast<int>(viewport[i]);
               }
            }
            {
               std::lock_guard<std::mutex> guard(sceneRequestLock_);
               sceneRequest_ = request;
            }
            if (sceneRequestEvent_) SetEvent(sceneRequestEvent_.get());
         }
      }
      const std::uint64_t wanted = underUi_.load(std::memory_order_relaxed) != 0 ? 1ULL : 0ULL;
      const ULONGLONG now = GetTickCount64();
      if (writeProcess != nullptr && writtenUnderUiBase != 0 && writtenUnderUiBase != base) {
         forget_bridge_writer();
      }
      if (writeProcess == nullptr) {
         if (now < underUiRetryAt) return;
         writeProcess = OpenProcess(PROCESS_VM_READ | PROCESS_VM_WRITE | PROCESS_VM_OPERATION,
            FALSE, process_);
         if (writeProcess == nullptr) {
            underUiRetryAt = now + 2000;
            if (!underUiWriteLogged && log_) {
               underUiWriteLogged = true;
               std::fprintf(log_, "UNDERUI bridge write unavailable error=%lu\n", GetLastError());
               std::fflush(log_);
            }
            return;
         }
      }
      if (sceneWriteBase != base) {
         sceneWriteBase = base;
         writtenSceneDone = kSceneWriteUnknown;
         writtenSceneReady = kSceneWriteUnknown;
         ackMissSince = 0;
         underUiAck_.store(0, std::memory_order_relaxed);
      }
      const std::uint64_t sceneDone = sceneDone_.load(std::memory_order_relaxed);
      if (sceneDone != writtenSceneDone) {
         SIZE_T wrote = 0;
         if (!WriteProcessMemory(writeProcess,
                reinterpret_cast<LPVOID>(base + ::psbridge::kUnderUiScene + sizeof(std::uint64_t)),
                &sceneDone, sizeof(sceneDone), &wrote) || wrote != sizeof(sceneDone)) {
            underUiRetryAt = now + 2000;
            forget_bridge_writer();
            return;
         }
         writtenSceneDone = sceneDone;
         if (sceneDoneEvent_) SetEvent(sceneDoneEvent_.get());
      }
      const std::uint64_t sceneReady = sceneReady_.load(std::memory_order_relaxed);
      if (sceneReady != writtenSceneReady) {
         SIZE_T wrote = 0;
         if (!WriteProcessMemory(writeProcess,
                reinterpret_cast<LPVOID>(base + ::psbridge::kUnderUiScene + 7 * sizeof(std::uint64_t)),
                &sceneReady, sizeof(sceneReady), &wrote) || wrote != sizeof(sceneReady)) {
            underUiRetryAt = now + 2000;
            forget_bridge_writer();
            return;
         }
         writtenSceneReady = sceneReady;
      }
      // The heartbeat goes in before the switch: the stub gives switch=1 with
      // a zero beat one grace period only, so the beat must never trail it.
      if (wanted != 0 && (lastHeartbeat == 0 || now - lastHeartbeat >= 100)) {
         const std::uint64_t beat = static_cast<std::uint64_t>(now);
         SIZE_T wrote = 0;
         if (!WriteProcessMemory(writeProcess,
                reinterpret_cast<LPVOID>(base + ::psbridge::kUnderUiHeartbeat),
                &beat, sizeof(beat), &wrote) || wrote != sizeof(beat)) {
            underUiRetryAt = now + 2000;
            forget_bridge_writer();
            return;
         }
         lastHeartbeat = now;
      }
      if (!wroteUnderUi || writtenUnderUiValue != wanted) {
         SIZE_T wrote = 0;
         const std::uint64_t value = wanted;
         if (WriteProcessMemory(writeProcess, reinterpret_cast<LPVOID>(base + ::psbridge::kUnderUi),
                &value, sizeof(value), &wrote) && wrote == sizeof(value)) {
            wroteUnderUi = true;
            writtenUnderUiBase = base;
            writtenUnderUiValue = wanted;
            if (wanted == 0) {
               underUiAck_.store(0, std::memory_order_relaxed);
               ackMissSince = 0;
            }
            if (log_) {
               std::fprintf(log_, "UNDERUI bridge under_ui=%llu\n",
                  static_cast<unsigned long long>(value));
               std::fflush(log_);
            }
         } else {
            const DWORD error = GetLastError();
            underUiRetryAt = now + 2000;
            forget_bridge_writer();
            if (!underUiWriteLogged && log_) {
               underUiWriteLogged = true;
               std::fprintf(log_, "UNDERUI bridge write failed error=%lu\n", error);
               std::fflush(log_);
            }
            return;
         }
      }
      // The camera request rides the same bridge writer: the stub only keeps the
      // measured camera publishing while a consumer asks for it.
      if (size >= ::psbridge::kCameraWanted + sizeof(std::uint64_t)) {
         const std::uint64_t cameraWanted = cameraWanted_.load(std::memory_order_relaxed) != 0 ? 1ULL : 0ULL;
         if (!wroteCameraWanted || writtenCameraWantedValue != cameraWanted) {
            SIZE_T wrote = 0;
            if (WriteProcessMemory(writeProcess,
                   reinterpret_cast<LPVOID>(base + ::psbridge::kCameraWanted),
                   &cameraWanted, sizeof(cameraWanted), &wrote) && wrote == sizeof(cameraWanted)) {
               wroteCameraWanted = true;
               writtenCameraWantedValue = cameraWanted;
            } else {
               underUiRetryAt = now + 2000;
               forget_bridge_writer();
               return;
            }
         }
      }
      if (wanted != 0) {
         const float params[5] = {
            underUiParams_[0].load(std::memory_order_relaxed),
            underUiParams_[1].load(std::memory_order_relaxed),
            underUiParams_[2].load(std::memory_order_relaxed),
            underUiParams_[3].load(std::memory_order_relaxed),
            underUiParams_[4].load(std::memory_order_relaxed),
         };
         bool paramsChanged = !wroteParams;
         for (int i = 0; i < 5; ++i) {
            paramsChanged = paramsChanged || params[i] != writtenParams[i];
         }
         if (paramsChanged) {
            SIZE_T wrote = 0;
            if (!WriteProcessMemory(writeProcess,
                   reinterpret_cast<LPVOID>(base + ::psbridge::kUnderUiParams),
                   params, sizeof(params), &wrote) || wrote != sizeof(params)) {
               underUiRetryAt = now + 2000;
               forget_bridge_writer();
               return;
            }
            for (int i = 0; i < 5; ++i) writtenParams[i] = params[i];
            wroteParams = true;
         }
         // The ack is only trusted while this side reports the scene ready and
         // its heartbeat is current: a zero beat left by a dead overlay is not a
         // live engagement, and a released scene has no ack to stand on.
         if (sceneReady_.load(std::memory_order_relaxed) != 0 && lastHeartbeat != 0
             && now - lastHeartbeat <= 500) {
            std::uint64_t ack = 0;
            bool ackRead = false;
            if (snapshot != nullptr) {
               snap_copy(snapshot, ::psbridge::kUnderUiAck, &ack, sizeof(ack));
               ackRead = true;
            } else {
               SIZE_T got = 0;
               ackRead = ReadProcessMemory(writeProcess,
                      reinterpret_cast<LPCVOID>(base + ::psbridge::kUnderUiAck),
                      &ack, sizeof(ack), &got) && got == sizeof(ack);
            }
            if (ackRead && ack != 0) {
               ackMissSince = 0;
               underUiAck_.store(1, std::memory_order_relaxed);
            } else if (ackMissSince == 0) {
               ackMissSince = now;
            } else if (now - ackMissSince >= kAckGraceMilliseconds) {
               // Sustained failure without an ack is a broken round trip, not a
               // late frame: stand down so the overlay stops suppressing its chain
               // over a grade that is no longer arriving.
               underUiAck_.store(0, std::memory_order_relaxed);
            }
         } else {
            ackMissSince = 0;
            underUiAck_.store(0, std::memory_order_relaxed);
         }
      } else {
         ackMissSince = 0;
         underUiAck_.store(0, std::memory_order_relaxed);
      }
   };
   while (WaitForSingleObject(stopped_.get(), 0) != WAIT_OBJECT_0) {
      // A new or torn colour read arms the shorter retry cadence for the next
      // iteration, so a fast producer's next frame is not missed by the idle wait.
      bool colourPollUrgent = false;
      const ULONGLONG baseNow = GetTickCount64();
      if (cachedBase == 0 || baseNow - baseReadAt > 5000) {
         wchar_t folder[MAX_PATH]{};
         if (GetTempPathW(MAX_PATH, folder) != 0) {
            wchar_t path[MAX_PATH]{};
            _snwprintf_s(path, MAX_PATH, _TRUNCATE, L"%lsprismshade-bridge-%lu.txt", folder,
               static_cast<unsigned long>(process_));
            HANDLE file = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
               nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
            if (file != INVALID_HANDLE_VALUE) {
               char text[64]{};
               DWORD got = 0;
               ReadFile(file, text, sizeof(text) - 1, &got, nullptr);
               CloseHandle(file);
               if (got != 0) {
                  text[got] = '\0';
                  char *end = nullptr;
                  const unsigned long long parsedBase = _strtoui64(text, &end, 16);
                  if (parsedBase != 0 && end != nullptr) {
                     while (*end == ' ' || *end == '\t' || *end == '\r' || *end == '\n') ++end;
                     const unsigned long long parsedSize = *end != '\0'
                        ? _strtoui64(end, nullptr, 16) : 0ULL;
                     if (parsedSize != 0) {
                        cachedBase = static_cast<std::uintptr_t>(parsedBase);
                        cachedSize = static_cast<std::uintptr_t>(parsedSize);
                     }
                  }
                  baseReadAt = baseNow;
               }
            }
         }
      }
      // Fast-path flush of Under-UI sceneDone BEFORE taking snapA so the client
      // stub unblocks in <10 us instead of waiting for a full bridge read cycle.
      if (writeProcess != nullptr && cachedBase != 0 && sceneWriteBase == cachedBase) {
         const std::uint64_t pendingDone = sceneDone_.load(std::memory_order_acquire);
         if (pendingDone != writtenSceneDone) {
            SIZE_T wrote = 0;
            if (WriteProcessMemory(writeProcess,
                   reinterpret_cast<LPVOID>(cachedBase + ::psbridge::kUnderUiScene + sizeof(std::uint64_t)),
                   &pendingDone, sizeof(pendingDone), &wrote) && wrote == sizeof(pendingDone)) {
               writtenSceneDone = pendingDone;
               if (sceneDoneEvent_) SetEvent(sceneDoneEvent_.get());
            } else {
               underUiRetryAt = GetTickCount64() + 2000;
               forget_bridge_writer();
            }
         }
      }
      // Runs before the pipe check: the under-UI switch belongs to the stub's
      // bridge page whether or not the depth pipe is also producing.  The scene
      // request block sits beside the switch, so open the read handle first.
      const std::uint8_t *snapPtr = nullptr;
      if (cachedBase != 0) {
         if (cachedProcess == nullptr) cachedProcess = OpenProcess(PROCESS_VM_READ, FALSE, process_);
         bridgeBase_.store(cachedBase, std::memory_order_release);
         if (cachedProcess != nullptr && cachedSize >= kSnapEnd) {
            SIZE_T snapRead = 0;
            if (ReadProcessMemory(cachedProcess, reinterpret_cast<LPCVOID>(cachedBase + kSnapStart),
                   snapA, kSnapBytes, &snapRead) && snapRead == kSnapBytes) {
               snapPtr = snapA;
            }
         }
         service_under_ui(cachedBase, cachedSize, snapPtr);
      }
      {
         // Stand down only while the pipe itself is producing.  Checking the
         // depth state alone locked this loop out after its own first publish,
         // because a byte frame is kept rather than consumed and so stays
         // "available" forever - the thumbnail then froze on frame 1.
         const ULONGLONG pipeAt = pipeDepthMilliseconds_.load();
         if (pipeAt != 0 && GetTickCount64() - pipeAt < 2000) {
            wait_ms(underUi_.load(std::memory_order_relaxed) != 0 ? kUnderUiPollMilliseconds : 200);
            continue;
         }
      }
      if (cachedBase == 0) {
         wait_ms(500);
         continue;
      }
      const std::uintptr_t base = cachedBase;
      HANDLE process = cachedProcess;
      if (process == nullptr) {
         wait_ms(500);
         continue;
      }
      // Coalesced snapshot path: snapA already read kGpuHandle..kUnderUiScene in
      // 1 syscall. On idle polls (unchanged colour/gpu frame), zero extra RPMs
      // are needed! On frame change, read snapB once (up to 3 retries if torn)
      // and verify colour[0..4], gpu[0..3], pairedDepth, and viewport[0..3] are
      // identical across both snapshots — 2 RPMs total instead of 17.
      const ULONGLONG pollNow = GetTickCount64();
      std::uint64_t colour[8]{};
      bool colourStable = false;
      bool pairedStableFromSnap = false;
      std::uint64_t snapPairedDepth = 0;
      std::uint64_t snapViewport[4]{};
      bool extraUpdated = false;
      if (snapPtr != nullptr) {
         snap_copy(snapA, ::psbridge::kColourHandle, colour, sizeof(colour));
         std::uint64_t gpuA[4]{};
         snap_copy(snapA, ::psbridge::kGpuHandle, gpuA, sizeof(gpuA));
         extraUpdated = true;
         const bool frameMoved = (colour[3] != lastColourFrame)
            || (!gpuPolled || gpuA[3] != lastGpuFrame || pollNow - lastGpuPollAt >= 8);
         if (!frameMoved) {
            // Unchanged idle poll: single snapshot already verified no new frame.
            colourStable = true;
         } else {
            // Confirm tear-free stability with a second coalesced snapshot.
            std::uint8_t *prev = snapA;
            std::uint8_t *curr = snapB;
            for (int attempt = 0; attempt < 4; ++attempt) {
               SIZE_T got = 0;
               if (!ReadProcessMemory(process, reinterpret_cast<LPCVOID>(base + kSnapStart),
                      curr, kSnapBytes, &got) || got != kSnapBytes) {
                  break;
               }
               std::uint64_t col1[5]{}, col2[5]{};
               std::uint64_t g1[4]{}, g2[4]{};
               snap_copy(prev, ::psbridge::kColourHandle, col1, sizeof(col1));
               snap_copy(curr, ::psbridge::kColourHandle, col2, sizeof(col2));
               snap_copy(prev, ::psbridge::kGpuHandle, g1, sizeof(g1));
               snap_copy(curr, ::psbridge::kGpuHandle, g2, sizeof(g2));
               if (std::memcmp(col1, col2, sizeof(col1)) == 0
                   && std::memcmp(g1, g2, sizeof(g1)) == 0) {
                  // Reuse the already-captured tear-free snapshot pair to refresh the
                  // camera cache at zero extra syscall cost.
                  if (cameraWanted_.load(std::memory_order_relaxed) != 0) {
                     cache_camera_from_pair(prev + (kCamStart - kSnapStart), curr + (kCamStart - kSnapStart));
                  }
                  snap_copy(curr, ::psbridge::kColourHandle, colour, sizeof(colour));
                  std::memcpy(gpu, g2, sizeof(gpu));
                  gpuReadable = true;
                  lastGpuPollAt = pollNow;
                  gpuPolled = true;
                  colourStable = true;
                  if (colour[3] != lastColourFrame) {
                     std::uint64_t pd1 = 0, pd2 = 0;
                     std::uint64_t vp1[4]{}, vp2[4]{};
                     snap_copy(prev, ::psbridge::kColourDepthHandle, &pd1, sizeof(pd1));
                     snap_copy(curr, ::psbridge::kColourDepthHandle, &pd2, sizeof(pd2));
                     snap_copy(prev, ::psbridge::kSceneViewport, vp1, sizeof(vp1));
                     snap_copy(curr, ::psbridge::kSceneViewport, vp2, sizeof(vp2));
                     if (pd1 == pd2 && std::memcmp(vp1, vp2, sizeof(vp1)) == 0
                         && g2[3] == colour[3] && g2[0] == pd2) {
                        snapPairedDepth = pd2;
                        std::memcpy(snapViewport, vp2, sizeof(snapViewport));
                        pairedStableFromSnap = true;
                        break;
                     }
                     colourStable = false;
                  } else {
                     break;
                  }
               }
               std::swap(prev, curr);
            }
         }
         if (!colourStable) colourPollUrgent = true;
      } else {
         std::uint64_t colourAgain[5]{};
         SIZE_T colourRead = 0;
         colourStable =
            ReadProcessMemory(process, reinterpret_cast<LPCVOID>(base + ::psbridge::kColourHandle),
               colour, sizeof(colourAgain), &colourRead) && colourRead == sizeof(colourAgain)
            && ReadProcessMemory(process, reinterpret_cast<LPCVOID>(base + ::psbridge::kColourHandle),
               colourAgain, sizeof(colourAgain), &colourRead) && colourRead == sizeof(colourAgain)
            && std::memcmp(colour, colourAgain, sizeof(colourAgain)) == 0;
         if (!colourStable) colourPollUrgent = true;
         if (colourStable) {
            static ULONGLONG lastExtraPoll = 0;
            if (pollNow - lastExtraPoll >= 8) {
               lastExtraPoll = pollNow;
               std::uint64_t extra[3]{};
               SIZE_T extraRead = 0;
               if (ReadProcessMemory(process,
                      reinterpret_cast<LPCVOID>(base + ::psbridge::kColourSeen),
                      extra, sizeof(extra), &extraRead) && extraRead == sizeof(extra)) {
                  colour[5] = extra[0];
                  colour[6] = extra[1];
                  colour[7] = extra[2];
                  extraUpdated = true;
               }
            }
            if (!gpuPolled || colour[3] != lastColourFrame || pollNow - lastGpuPollAt >= 8) {
               std::uint64_t gpuAgain[4]{};
               SIZE_T gpuRead = 0;
               gpuReadable = ReadProcessMemory(process,
                     reinterpret_cast<LPCVOID>(base + ::psbridge::kGpuHandle), gpu, sizeof(gpu), &gpuRead)
                  && gpuRead == sizeof(gpu)
                  && ReadProcessMemory(process,
                     reinterpret_cast<LPCVOID>(base + ::psbridge::kGpuHandle), gpuAgain, sizeof(gpuAgain), &gpuRead)
                  && gpuRead == sizeof(gpuAgain)
                  && std::memcmp(gpu, gpuAgain, sizeof(gpu)) == 0;
               lastGpuPollAt = pollNow;
               gpuPolled = true;
            }
         }
      }
      if (colourStable) {
         if (extraUpdated && colour[6] != lastColourStage && log_) {
            lastColourStage = colour[6];
            const std::uint64_t seen = colour[5];
            std::fprintf(log_,
               "COLOUR stage=%llu seen=%ux%u format=%llu samples=%llu handle=0x%llx frame=%llu\n",
               static_cast<unsigned long long>(colour[6]),
               static_cast<unsigned>((seen >> 48) & 0xFFFF),
               static_cast<unsigned>((seen >> 32) & 0xFFFF),
               static_cast<unsigned long long>((seen >> 16) & 0xFFFF),
               static_cast<unsigned long long>(seen & 0xFFFF),
               static_cast<unsigned long long>(colour[0]),
               static_cast<unsigned long long>(colour[3]));
            std::fflush(log_);
         }
         if (colour[3] != lastColourFrame) {
            ColorFrame fresh{};
            std::uint64_t pairedDepth = snapPairedDepth;
            std::uint64_t viewport[4]{};
            bool pairedStable = pairedStableFromSnap;
            if (pairedStableFromSnap) {
               std::memcpy(viewport, snapViewport, sizeof(viewport));
            } else if (snapPtr == nullptr) {
               std::uint64_t pairedDepthAgain = 0;
               SIZE_T pairedRead = 0;
               pairedStable = ReadProcessMemory(process,
                     reinterpret_cast<LPCVOID>(base + ::psbridge::kColourDepthHandle),
                     &pairedDepth, sizeof(pairedDepth), &pairedRead) && pairedRead == sizeof(pairedDepth)
                  && ReadProcessMemory(process,
                     reinterpret_cast<LPCVOID>(base + ::psbridge::kColourDepthHandle),
                     &pairedDepthAgain, sizeof(pairedDepthAgain), &pairedRead)
                     && pairedRead == sizeof(pairedDepthAgain)
                  && pairedDepth == pairedDepthAgain;
               std::uint64_t pairGpu[4]{};
               std::uint64_t pairGpuAgain[4]{};
               SIZE_T pairGpuRead = 0;
               const bool pairGpuStable = pairedStable
                  && ReadProcessMemory(process, reinterpret_cast<LPCVOID>(base + ::psbridge::kGpuHandle),
                        pairGpu, sizeof(pairGpu), &pairGpuRead) && pairGpuRead == sizeof(pairGpu)
                  && ReadProcessMemory(process, reinterpret_cast<LPCVOID>(base + ::psbridge::kGpuHandle),
                        pairGpuAgain, sizeof(pairGpuAgain), &pairGpuRead)
                     && pairGpuRead == sizeof(pairGpuAgain)
                  && std::memcmp(pairGpu, pairGpuAgain, sizeof(pairGpu)) == 0;
               std::uint64_t colourFrameAgain = 0;
               SIZE_T colourFrameRead = 0;
               const bool colourStillStable = ReadProcessMemory(process,
                     reinterpret_cast<LPCVOID>(base + ::psbridge::kColourHandle + 3 * sizeof(std::uint64_t)),
                     &colourFrameAgain, sizeof(colourFrameAgain), &colourFrameRead)
                  && colourFrameRead == sizeof(colourFrameAgain) && colourFrameAgain == colour[3];
               pairedStable = pairGpuStable && colourStillStable && pairGpu[3] == colour[3]
                  && pairGpu[0] == pairedDepth;
               std::uint64_t viewportAgain[4]{};
               SIZE_T viewportRead = 0;
               bool viewportStable = false;
               for (int attempt = 0; attempt < 4 && !viewportStable; ++attempt) {
                  viewportStable =
                      ReadProcessMemory(process, reinterpret_cast<LPCVOID>(base + ::psbridge::kSceneViewport),
                         viewport, sizeof(viewport), &viewportRead) && viewportRead == sizeof(viewport)
                      && ReadProcessMemory(process, reinterpret_cast<LPCVOID>(base + ::psbridge::kSceneViewport),
                         viewportAgain, sizeof(viewportAgain), &viewportRead)
                         && viewportRead == sizeof(viewportAgain)
                      && std::memcmp(viewport, viewportAgain, sizeof(viewport)) == 0;
               }
               std::uint64_t pairedDepthAfter = 0;
               std::uint64_t pairGpuAfter[4]{};
               std::uint64_t colourFrameAfterViewport = 0;
               SIZE_T afterRead = 0;
               const bool pairStableAfterViewport =
                  ReadProcessMemory(process, reinterpret_cast<LPCVOID>(base + ::psbridge::kColourDepthHandle),
                     &pairedDepthAfter, sizeof(pairedDepthAfter), &afterRead)
                  && afterRead == sizeof(pairedDepthAfter)
                  && pairedDepthAfter == pairedDepth
                  && ReadProcessMemory(process, reinterpret_cast<LPCVOID>(base + ::psbridge::kGpuHandle),
                     pairGpuAfter, sizeof(pairGpuAfter), &afterRead)
                  && afterRead == sizeof(pairGpuAfter)
                  && pairGpuAfter[0] == pairedDepth
                  && pairGpuAfter[3] == colour[3]
                  && ReadProcessMemory(process,
                     reinterpret_cast<LPCVOID>(base + ::psbridge::kColourHandle + 3 * sizeof(std::uint64_t)),
                     &colourFrameAfterViewport, sizeof(colourFrameAfterViewport), &afterRead)
                  && afterRead == sizeof(colourFrameAfterViewport)
                  && colourFrameAfterViewport == colour[3];
               pairedStable = pairedStable && viewportStable && pairStableAfterViewport;
            }
            if (pairedStable && bridge_color_frame(colour, process_, GetTickCount64(), fresh)) {
               ++seenColourFrames;
               fresh.pairedDepthHandle = pairedDepth;
               for (int i = 0; i < 4; ++i) fresh.sceneRect[i] = viewport[i];
               lastColourFrame = colour[3];
               sceneLeft_.store(viewport[0]);
               sceneTop_.store(viewport[1]);
               sceneRight_.store(viewport[2]);
               sceneBottom_.store(viewport[3]);
               colourPollUrgent = true;
               bridgeColorActive_.store(true, std::memory_order_relaxed);
               {
                  std::lock_guard<std::mutex> guard(bridgeColorLock_);
                  bridgeColor_ = fresh;
                  bridgeColorLive_ = true;
                  // A frame names its ring slots by handle. Once the producer
                  // publishes again into either slot, the queued frame points at
                  // newer pixels; evict it so a queued frame is never mispaired.
                  // The queue holds one entry per ring slot, so the only frames
                  // evicted are ones whose slots are no longer live.
                  std::size_t kept = 0;
                  for (std::size_t i = 0; i < bridgeQueueCount_; ++i) {
                     const ColorFrame &queued = bridgeQueued_[(bridgeQueueHead_ + i) % kBridgeColorQueue];
                     if (!color_fresh(queued, fresh.capturedMilliseconds, 1000)) continue;
                     if (queued.frame.colorHandle == fresh.frame.colorHandle) continue;
                     if (fresh.pairedDepthHandle != 0
                         && queued.pairedDepthHandle == fresh.pairedDepthHandle) continue;
                     if (queued.frame.colorWidth != fresh.frame.colorWidth
                         || queued.frame.colorHeight != fresh.frame.colorHeight
                         || queued.frame.colorFormat != fresh.frame.colorFormat) continue;
                     bridgeQueued_[(bridgeQueueHead_ + kept) % kBridgeColorQueue] = queued;
                     ++kept;
                  }
                  if (kept == kBridgeColorQueue) {
                     bridgeQueueHead_ = (bridgeQueueHead_ + 1) % kBridgeColorQueue;
                     --kept;
                  }
                  bridgeQueued_[(bridgeQueueHead_ + kept) % kBridgeColorQueue] = fresh;
                  ++kept;
                  bridgeQueueCount_ = kept;
                  bridgeColorPending_.store(bridgeQueueCount_);
                  SetEvent(bridgeColorEvent_.get());
               }
               if (log_ && colourLogged == 0) {
                  colourLogged = colour[0];
                  std::fprintf(log_, "COLOUR bridge handle=0x%llx %ux%u format=%llu\n",
                     static_cast<unsigned long long>(colour[0]),
                     static_cast<unsigned>(colour[1]), static_cast<unsigned>(colour[2]),
                     static_cast<unsigned long long>(colour[4]));
                  std::fflush(log_);
               }
            }
         }
         // Once a second: the two delivery counters and their slopes.  Equal
         // slopes are the requirement - every depth frame carries a colour copy.
         const ULONGLONG syncNow = GetTickCount64();
         if (log_ && syncLoggedAt != 0 && syncNow - syncLoggedAt >= 1000) {
            // The colour copy's own outcome word: no other writer touches it, so
            // what the host logs is the last thing the copy actually did.  Read
            // here rather than every poll - the log uses it once a second.
            std::uint64_t colourResultWord = 0;
            SIZE_T colourResultRead = 0;
            if (ReadProcessMemory(process,
                   reinterpret_cast<LPCVOID>(base + ::psbridge::kColourDepthFrame),
                   &colourResultWord, sizeof(colourResultWord), &colourResultRead)
                && colourResultRead == sizeof(colourResultWord)) {
               colourResult_.store(colourResultWord);
            }
            std::uint64_t sync[2]{};
            SIZE_T syncRead = 0;
            if (ReadProcessMemory(process, reinterpret_cast<LPCVOID>(base + ::psbridge::kColourSync),
                   sync, sizeof(sync), &syncRead)
                && syncRead == sizeof(sync)) {
               const double seconds = (syncNow - syncLoggedAt) / 1000.0;
               const std::uint64_t depthDelta = sync[0] >= previousDepthFrames ? (sync[0] - previousDepthFrames) : 0;
               const std::uint64_t colourDelta = sync[1] >= previousColourFrames ? (sync[1] - previousColourFrames) : 0;
               previousDepthFrames = sync[0];

               // The measurement that ends the guessing: the frame id the colour
               // record carries and the one the depth record carries, every second.
               // Equal means the overlay is reading one client frame; a constant
               // difference names which surface is late and by how much.
               if (log_) {
                  std::fprintf(log_,
                     "ALIGN colour-frame=%llu depth-frame=%llu delta=%lld\n",
                     static_cast<unsigned long long>(colour[3]),
                     static_cast<unsigned long long>(gpu[3]),
                     static_cast<long long>(colour[3]) - static_cast<long long>(gpu[3]));
                  std::fflush(log_);
               }
               previousColourFrames = sync[1];
               syncLoggedAt = syncNow;
               // Real pairing measure: live depth binds minus the depth bind the
               // last colour copy was tagged with.  One displayed frame is ~3
               // binds here, so a couple of binds is the same frame; a growing
               // number is colour running behind depth.
               const long long lagBinds = static_cast<long long>(sync[0])
                  - static_cast<long long>(colour[7]);
               const std::uint64_t seenDelta = seenColourFrames - previousSeenColour;
               previousSeenColour = seenColourFrames;
               const std::uint64_t viewport[4] = {sceneLeft_.load(), sceneTop_.load(),
                  sceneRight_.load(), sceneBottom_.load()};
               // Which producer the colour block belongs to, so a soft composite
               // session is visible in the log rather than inferred from looks.
               std::uint64_t colourSource = 0;
               SIZE_T sourceRead = 0;
               if (ReadProcessMemory(process, reinterpret_cast<LPCVOID>(base + ::psbridge::kColourSource),
                      &colourSource, sizeof(colourSource), &sourceRead) && sourceRead == sizeof(colourSource)) {
                  if (colourSource != lastColourSource && log_) {
                     lastColourSource = colourSource;
                     std::fprintf(log_, "COLOUR SOURCE %s\n",
                        colourSource == 2 ? "present" : colourSource == 1 ? "composite" : "none");
                     std::fflush(log_);
                  }
               }
               std::uint64_t pairDebug[2]{};
               SIZE_T pairDebugRead = 0;
               ReadProcessMemory(process, reinterpret_cast<LPCVOID>(base + ::psbridge::kPairDebug),
                  pairDebug, sizeof(pairDebug), &pairDebugRead);
               std::fprintf(log_,
                  "SYNC depth=%llu colour=%llu depth-rate=%.0f/s colour-rate=%.0f/s seen=%.0f/s lag-binds=%lld vp=%llux%llu+%llu+%llu src=%s pair=%s changes=%llu\n",
                  static_cast<unsigned long long>(sync[0]),
                  static_cast<unsigned long long>(sync[1]),
                  depthDelta / seconds, colourDelta / seconds, seenDelta / seconds, lagBinds,
                  static_cast<unsigned long long>(viewport[2] - viewport[0]),
                  static_cast<unsigned long long>(viewport[3] - viewport[1]),
                  static_cast<unsigned long long>(viewport[0]),
                  static_cast<unsigned long long>(viewport[1]),
                  colourSource == 2 ? "present" : colourSource == 1 ? "composite" : "none",
                  pairDebug[0] == 2 ? "delayed" : pairDebug[0] == 1 ? "presented" : "previous",
                  static_cast<unsigned long long>(pairDebug[1]));
               std::fflush(log_);
               {
                  std::uint64_t dsv[48]{};
                  std::uint64_t dsvCount = 0;
                  SIZE_T dsvRead = 0;
                  if (ReadProcessMemory(process, reinterpret_cast<LPCVOID>(base + ::psbridge::kDsvTable),
                         dsv, sizeof(dsv), &dsvRead) && dsvRead == sizeof(dsv)
                      && ReadProcessMemory(process, reinterpret_cast<LPCVOID>(base + ::psbridge::kDsvTableCount),
                         &dsvCount, sizeof(dsvCount), &dsvRead) && dsvRead == sizeof(dsvCount)) {
                     std::fprintf(log_, "DSV count=%llu", static_cast<unsigned long long>(dsvCount));
                     for (unsigned i = 0; i < 8; ++i) {
                        if (dsv[i * 6] == 0) continue;
                        std::fprintf(log_, " [%u %llux%llu fmt=%llu score=%llu]",
                           i, static_cast<unsigned long long>(dsv[i * 6 + 1]),
                           static_cast<unsigned long long>(dsv[i * 6 + 2]),
                           static_cast<unsigned long long>(dsv[i * 6 + 3]),
                           static_cast<unsigned long long>(dsv[i * 6 + 5]));
                     }
                     std::fprintf(log_, "\n");
                     std::fflush(log_);
                  }
               }
            }
         } else if (syncLoggedAt == 0) {
            std::uint64_t sync[2]{};
            SIZE_T syncRead = 0;
            if (ReadProcessMemory(process, reinterpret_cast<LPCVOID>(base + ::psbridge::kColourSync),
                   sync, sizeof(sync), &syncRead) && syncRead == sizeof(sync)) {
               previousDepthFrames = sync[0];
               previousColourFrames = sync[1];
               syncLoggedAt = syncNow;
            }
         }
      }
      // Full-resolution path first: the stub copies the client's depth into a
      // MISC_SHARED texture every frame and publishes the legacy shared handle.
      // The renderer opens it once and samples it straight off the GPU, so the
      // 32x18 grid below is only a fallback for a host that never got a surface.
      // Only drain the legacy pass ring when shared GPU depth is NOT live.
      const bool gpuLive = gpuReadable && gpu[0] != 0 && gpu[1] != 0 && gpu[2] != 0;
      if (!gpuLive && (++drainPass & 7u) == 0) drain_pass_ring(process, base);
      const bool underUiPoll = underUi_.load(std::memory_order_relaxed) != 0;
      static thread_local unsigned idlePolls = 0;
      const bool anyActivity = colourPollUrgent || (gpuLive && gpu[3] != lastGpuFrame) || underUiPoll;
      if (anyActivity) {
         idlePolls = 0;
      } else if (idlePolls < 200u) {
         ++idlePolls;
      }
      // Keep 1 ms steady polling during active gameplay, and back off to 4–8 ms
      // when idle/paused to cut cross-process ReadProcessMemory syscalls ~8x.
      const double steadyWait = idlePolls >= 100u ? 8.0 : (idlePolls >= 20u ? 4.0 : 1.0);
      const double pollWait = underUiPoll ? kUnderUiPollMilliseconds
         : (colourPollUrgent ? kBurstPollMilliseconds : steadyWait);
      const double fallbackWait = underUiPoll ? kUnderUiPollMilliseconds
         : (colourPollUrgent ? kBurstPollMilliseconds : std::max(4.0, steadyWait));
      if (gpuLive) {
         if (gpu[3] != lastGpuFrame) {
            lastGpuFrame = gpu[3];
            DepthHeader frame{};
            frame.reason = DepthReason::SharedDepth;
            frame.process = process_;
            frame.width = static_cast<std::uint32_t>(gpu[1]);
            frame.height = static_cast<std::uint32_t>(gpu[2]);
            frame.samples = 1;
            frame.frame = ++sequence;
            frame.capturedMilliseconds = GetTickCount64();
            frame.drawVertices = gpu[0];
            {
               std::lock_guard<std::mutex> guard(depthLock_);
               depth_ = frame;
               pixels_.clear();
               depthAvailable_ = true;
               bridgeFresh_ = true;
            }
            if (log_) {
               const ULONGLONG logNow = GetTickCount64();
               const bool sizeChanged = frame.width != gpuLoggedWidth || frame.height != gpuLoggedHeight;
               const bool tupleChanged = gpu[0] != gpuLoggedHandle || sizeChanged;
               if (gpuLoggedAt == 0 || sizeChanged
                  || (tupleChanged && logNow - gpuLoggedAt >= 1000)) {
                  gpuLoggedHandle = gpu[0];
                  gpuLoggedWidth = frame.width;
                  gpuLoggedHeight = frame.height;
                  gpuLoggedAt = logNow;
                  std::fprintf(log_, "BRIDGE gpu handle=0x%llx %ux%u\n",
                     static_cast<unsigned long long>(gpu[0]), frame.width, frame.height);
                  std::fflush(log_);
               }
            }
         }
         // Steady 1 ms, with a 0.25 ms retry right after a new or torn frame: a
         // 240 fps client is sampled well inside its 4.17 ms window and a fast
         // producer's next publish is caught before the idle wait would skip it.
         // Shared GPU depth is live, so skip the 32x18 thumbnail fallback reads.
         wait_ms(pollWait);
         continue;
      }
      std::uint64_t header[5]{};
      SIZE_T readBytes = 0;
      bool ok = ReadProcessMemory(process, reinterpret_cast<LPCVOID>(base + kHeader),
         header, sizeof(header), &readBytes) && readBytes == sizeof(header);
      if (ok) {
         ok = ReadProcessMemory(process, reinterpret_cast<LPCVOID>(base + kThumb),
            pixels.data(), pixels.size() * sizeof(float), &readBytes)
            && readBytes == pixels.size() * sizeof(float);
      }
      if (!ok || header[0] == 0 || header[4] == 0 || header[4] == lastSamples) {
         // Four milliseconds, not 250: this wait also paces the colour read at
         // the top of the pass, and 250 ms capped the overlay at four looks a
         // second no matter what the client delivered.  Under-UI scene requests
         // share this loop, so keep the bridge responsive while it is on.
         wait_ms(fallbackWait);
         continue;
      }
      lastSamples = header[4];
      DepthHeader frame{};
      frame.reason = DepthReason::DepthBytes;
      frame.process = process_;
      frame.width = static_cast<std::uint32_t>(kWidth);
      frame.height = static_cast<std::uint32_t>(kHeight);
      frame.samples = 1;
      frame.frame = ++sequence;
      frame.capturedMilliseconds = GetTickCount64();
      {
         std::lock_guard<std::mutex> guard(depthLock_);
         depth_ = frame;
         pixels_.swap(pixels);
         depthAvailable_ = true;
         bridgeFresh_ = true;
      }
      if (log_ && sequence == 1) {
         std::fprintf(log_, "BRIDGE depth %ux%u base=0x%llx\n", frame.width, frame.height,
            static_cast<unsigned long long>(base));
         std::fflush(log_);
      }
      wait_ms(fallbackWait);
   }
   if (writeProcess != nullptr) {
      if (wroteUnderUi && writtenUnderUiValue != 0) {
         // Clean shutdown: stop grading in the client even if the next bind
         // would otherwise wait for the heartbeat to go stale.
         SIZE_T wrote = 0;
         const std::uint64_t zero = 0;
         WriteProcessMemory(writeProcess,
            reinterpret_cast<LPVOID>(writtenUnderUiBase + ::psbridge::kUnderUi),
            &zero, sizeof(zero), &wrote);
         WriteProcessMemory(writeProcess,
            reinterpret_cast<LPVOID>(writtenUnderUiBase + ::psbridge::kUnderUiHeartbeat),
            &zero, sizeof(zero), &wrote);
      }
      const std::uintptr_t clearBase = sceneWriteBase != 0 ? sceneWriteBase : cachedBase;
      if (clearBase != 0
          && cachedSize >= ::psbridge::kUnderUiScene + 8 * sizeof(std::uint64_t)) {
         SIZE_T wrote = 0;
         const std::uint64_t zero = 0;
         WriteProcessMemory(writeProcess,
            reinterpret_cast<LPVOID>(clearBase + ::psbridge::kUnderUiScene + sizeof(std::uint64_t)),
            &zero, sizeof(zero), &wrote);
         WriteProcessMemory(writeProcess,
            reinterpret_cast<LPVOID>(clearBase + ::psbridge::kUnderUiScene + 7 * sizeof(std::uint64_t)),
            &zero, sizeof(zero), &wrote);
      }
      CloseHandle(writeProcess);
   }
   if (cachedProcess != nullptr) CloseHandle(cachedProcess);
}

bool OverlayFeed::scene_request(SceneRequest &out) const
{
   std::lock_guard<std::mutex> guard(sceneRequestLock_);
   out = sceneRequest_;
   return out.frame != 0;
}

bool OverlayFeed::camera(float world_to_view[12], float *projection_x, float *projection_y,
   float *near_plane, float *vertical_fov_radians, float *aspect) const
{
   const std::uintptr_t base = bridgeBase_.load(std::memory_order_acquire);
   if (base == 0 || world_to_view == nullptr) return false;
   const std::uint64_t now = GetTickCount64();
   {
      // Fast path: serve tear-checked camera cached by receive_bridge()'s
      // coalesced page snapshot (0 render-thread ReadProcessMemory syscalls!).
      std::lock_guard<std::mutex> cacheGuard(cameraCacheLock_);
      if (cachedCamera_.valid && now >= cachedCamera_.capturedMs
          && now - cachedCamera_.capturedMs <= 50
          && cachedCamera_.tick != 0 && now >= cachedCamera_.tick
          && now - cachedCamera_.tick <= 500) {
         for (int index = 0; index < 12; ++index) world_to_view[index] = cachedCamera_.values[index];
         if (projection_x != nullptr) *projection_x = cachedCamera_.values[12];
         if (projection_y != nullptr) *projection_y = cachedCamera_.values[13];
         if (near_plane != nullptr) *near_plane = cachedCamera_.values[14];
         if (vertical_fov_radians != nullptr) *vertical_fov_radians = cachedCamera_.values[15];
         if (aspect != nullptr) *aspect = cachedCamera_.values[16];
         return true;
      }
   }
   std::lock_guard<std::mutex> guard(cameraLock_);
   // Fallback when bridge worker has not observed a moving frame in >50 ms:
   // 2 contiguous 96-byte reads verifying even sequence + payload stability.
   if (!cameraProcess_) {
      cameraProcess_.reset(OpenProcess(PROCESS_VM_READ, FALSE, process_));
      if (!cameraProcess_) return false;
   }
   HANDLE process = cameraProcess_.get();
   constexpr std::uintptr_t kCamStart = ::psbridge::kCamera;
   constexpr std::uintptr_t kCamEnd = ::psbridge::kCameraSequence + sizeof(std::uint64_t);
   constexpr std::size_t kCamBytes = static_cast<std::size_t>(kCamEnd - kCamStart);
   std::uint8_t camA[kCamBytes]{};
   std::uint8_t camB[kCamBytes]{};
   SIZE_T gotA = 0, gotB = 0;
   if (!ReadProcessMemory(process, reinterpret_cast<LPCVOID>(base + kCamStart), camA, kCamBytes, &gotA)
       || gotA != kCamBytes) {
      return false;
   }
   std::uint64_t sequenceBefore = 0;
   std::memcpy(&sequenceBefore, camA + (::psbridge::kCameraSequence - kCamStart), sizeof(sequenceBefore));
   if ((sequenceBefore & 1ULL) != 0) return false;
   if (!ReadProcessMemory(process, reinterpret_cast<LPCVOID>(base + kCamStart), camB, kCamBytes, &gotB)
       || gotB != kCamBytes
       || std::memcmp(camA, camB, kCamBytes) != 0) {
      return false;
   }
   float values[17]{};
   std::uint64_t valid = 0;
   std::uint64_t tick = 0;
   std::memcpy(values, camB, sizeof(values));
   std::memcpy(&valid, camB + (::psbridge::kCameraValid - kCamStart), sizeof(valid));
   std::memcpy(&tick, camB + (::psbridge::kCameraTick - kCamStart), sizeof(tick));
   if (valid != 1) return false;
   const std::uint64_t checkNow = GetTickCount64();
   if (tick == 0 || checkNow < tick || checkNow - tick > 500) return false;
   {
      std::lock_guard<std::mutex> cacheGuard(cameraCacheLock_);
      std::memcpy(cachedCamera_.values, values, sizeof(values));
      cachedCamera_.tick = tick;
      cachedCamera_.sequence = sequenceBefore;
      cachedCamera_.capturedMs = checkNow;
      cachedCamera_.valid = true;
   }
   for (int index = 0; index < 12; ++index) world_to_view[index] = values[index];
   if (projection_x != nullptr) *projection_x = values[12];
   if (projection_y != nullptr) *projection_y = values[13];
   if (near_plane != nullptr) *near_plane = values[14];
   if (vertical_fov_radians != nullptr) *vertical_fov_radians = values[15];
   if (aspect != nullptr) *aspect = values[16];
   return true;
}

bool OverlayFeed::color(ColorFrame &frame)
{
   std::lock_guard<std::mutex> guard(colorLock_);
   if (!colorConnected_ || !color_fresh(color_, GetTickCount64(), 1000)) return false;
   frame = color_;
   return true;
}

bool OverlayFeed::bridge_color(ColorFrame &frame)
{
   std::lock_guard<std::mutex> guard(bridgeColorLock_);
   if (!bridgeColorLive_ || !color_fresh(bridgeColor_, GetTickCount64(), 1000)) return false;
   frame = bridgeColor_;
   return true;
}

bool OverlayFeed::take_bridge_color(ColorFrame &frame)
{
   std::lock_guard<std::mutex> guard(bridgeColorLock_);
   const ULONGLONG now = GetTickCount64();
   while (bridgeQueueCount_ != 0) {
      const ColorFrame candidate = bridgeQueued_[bridgeQueueHead_];
      bridgeQueueHead_ = (bridgeQueueHead_ + 1) % kBridgeColorQueue;
      --bridgeQueueCount_;
      if (!color_fresh(candidate, now, 1000)) continue;
      bridgeColorPending_.store(bridgeQueueCount_);
      if (bridgeQueueCount_ == 0 && bridgeColorEvent_) ResetEvent(bridgeColorEvent_.get());
      frame = candidate;
      return true;
   }
   bridgeQueueHead_ = 0;
   bridgeColorPending_.store(0);
   if (bridgeColorEvent_) ResetEvent(bridgeColorEvent_.get());
   return false;
}

bool OverlayFeed::take_latest_bridge_color(ColorFrame &frame)
{
   std::lock_guard<std::mutex> guard(bridgeColorLock_);
   const ULONGLONG now = GetTickCount64();
   bool found = false;
   ColorFrame latest{};
   for (std::size_t i = bridgeQueueCount_; i > 0; --i) {
      const ColorFrame &candidate = bridgeQueued_[(bridgeQueueHead_ + i - 1) % kBridgeColorQueue];
      if (color_fresh(candidate, now, 1000)) {
         latest = candidate;
         found = true;
         break;
      }
   }
   bridgeQueueHead_ = 0;
   bridgeQueueCount_ = 0;
   bridgeColorPending_.store(0);
   if (bridgeColorEvent_) ResetEvent(bridgeColorEvent_.get());
   if (!found) return false;
   frame = latest;
   return true;
}

bool OverlayFeed::depth(DepthHeader &header, std::vector<float> &pixels)
{
   std::lock_guard<std::mutex> guard(depthLock_);
   if (!depthAvailable_) return false;
   header = depth_;
   // Depth bytes are kept: the overlay samples them every frame and the
   // producer cannot resend once its window closes.
   if (header.reason == DepthReason::DepthBytes && !pixels_.empty()) {
      pixels = pixels_;
      return true;
   }
   pixels.swap(pixels_);
   depthAvailable_ = false;
   return true;
}

}
