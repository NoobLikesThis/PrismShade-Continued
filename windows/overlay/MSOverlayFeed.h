#pragma once

#include "../transport/MSWindowsPipe.h"
#include "../transport/MSColorPacket.h"
#include "../transport/MSDepthPacket.h"
#include "../bridge/MSBridgeLayout.h"
#include "../transport/MSBridgeRing.h"

#include <dxgi.h>

#include <array>
#include <mutex>
#include <string>
#include <thread>
#include <vector>
#include <atomic>

namespace prismshade::windows {

// The client publishes five words beside the depth handoff: handle, width,
// height, frame, format.  Turning them into a frame is the one piece of the
// colour path with no GPU in it, so it lives here and is tested directly.
inline bool bridge_color_frame(const std::uint64_t words[5], std::uint32_t process,
   std::uint64_t received, ColorFrame &frame)
{
   // The client publishes the surface's own DXGI format, and only the two
   // 8-bit ones the importer can open are accepted.
   const std::uint64_t dxgi = words[4];
   TextureFormat format = TextureFormat::Unknown;
   if (dxgi == DXGI_FORMAT_B8G8R8A8_UNORM) format = TextureFormat::Bgra8;
   else if (dxgi == DXGI_FORMAT_R8G8B8A8_UNORM) format = TextureFormat::Rgba8;
   // This client binds a 10-bit frame target; the enum already carried the slot.
   else if (dxgi == DXGI_FORMAT_R10G10B10A2_UNORM) format = TextureFormat::Rgb10a2;
   else return false;
   const std::uint32_t width = static_cast<std::uint32_t>(words[1]);
   const std::uint32_t height = static_cast<std::uint32_t>(words[2]);
   if (words[0] == 0 || words[3] == 0 || width == 0 || height == 0) return false;
   ColorFrame candidate{};
   candidate.frame.flags = ColorValid | ViewportValid | KeyedMutex;
   candidate.frame.session = process;
   candidate.frame.generation = 1;
   candidate.frame.index = words[3];
   candidate.frame.colorHandle = words[0];
   candidate.frame.colorWidth = width;
   candidate.frame.colorHeight = height;
   candidate.frame.viewportWidth = width;
   candidate.frame.viewportHeight = height;
   candidate.frame.colorFormat = format;
   // Both sides use key 0: a plain lock, not a handoff.  The producer returns
   // the key to itself, so it can publish every client frame instead of waiting
   // for the overlay to consume the previous one.
   candidate.frame.acquireKey = 0;
   candidate.frame.releaseKey = 0;
   candidate.capturedMilliseconds = received;
   if (validate(candidate.frame) != Error::None) return false;
   frame = candidate;
   return true;
}

class OverlayFeed {
public:
   struct UnderUiParams {
      float saturation = 1.08f;
      float contrast = 1.04f;
      float exposure = 0.0f;
      float sharpness = 0.30f;
      float vignette = 0.25f;
   };
   struct SceneRequest {
      std::uint64_t frame = 0;
      std::uint64_t colourHandle = 0;
      std::uint64_t depthHandle = 0;
      std::uint32_t width = 0;
      std::uint32_t height = 0;
      std::uint32_t format = 0;
      // Scene depth viewport rect in depth-target pixels, read beside the
      // request so a dynamic-resolution or smaller depth surface is resampled
      // with the same rect the over-UI raw pass uses.
      int rect[4] = {0, 0, 0, 0};
   };
   explicit OverlayFeed(DWORD process) : process_(process) {
      underUiParams_[0].store(1.08f, std::memory_order_relaxed);
      underUiParams_[1].store(1.04f, std::memory_order_relaxed);
      underUiParams_[2].store(0.0f, std::memory_order_relaxed);
      underUiParams_[3].store(0.30f, std::memory_order_relaxed);
      underUiParams_[4].store(0.25f, std::memory_order_relaxed);
   }
   ~OverlayFeed() { stop(); }
   bool start(FILE *log = nullptr);
   void stop();
   bool color(ColorFrame &frame);
   // The client's own colour, published into the bridge page.  Fresh or false;
   // a dead producer never counts as a frame.
   bool bridge_color(ColorFrame &frame);
   // Host-side under-UI switch: written into the client's bridge page at
   // psbridge::kUnderUi when it changes (0 = off, default; 1 = stub grades the
   // scene under its UI and the overlay shows the result without re-grading).
   void set_under_ui(bool enabled) {
      underUi_.store(enabled ? 1ULL : 0ULL, std::memory_order_release);
      wake_bridge();
   }
   bool under_ui() const { return underUi_.load(std::memory_order_relaxed) != 0; }
   // Requested and acknowledged by the client stub: only then may the overlay
   // stop running its own effect chain.
   bool under_ui_active() const {
      return underUi_.load(std::memory_order_relaxed) != 0
         && underUiAck_.load(std::memory_order_relaxed) != 0;
   }
   // Host-side camera request: written into the client's bridge page at
   // psbridge::kCameraWanted when it changes, so the stub publishes the measured
   // game camera while an FX camera consumer is active.
   void set_camera_wanted(bool wanted) {
      cameraWanted_.store(wanted ? 1ULL : 0ULL, std::memory_order_release);
      wake_bridge();
   }
   bool camera_wanted() const { return cameraWanted_.load(std::memory_order_relaxed) != 0; }
   // The client's measured camera. Sequence-checked (even and unchanged across
   // the read), valid-flagged, and no older than 500 ms; false otherwise.
   bool camera(float world_to_view[12], float *projection_x, float *projection_y,
      float *near_plane, float *vertical_fov_radians, float *aspect) const;
   void set_under_ui_params(const UnderUiParams &params) {
      underUiParams_[0].store(params.saturation, std::memory_order_relaxed);
      underUiParams_[1].store(params.contrast, std::memory_order_relaxed);
      underUiParams_[2].store(params.exposure, std::memory_order_relaxed);
      underUiParams_[3].store(params.sharpness, std::memory_order_relaxed);
      underUiParams_[4].store(params.vignette, std::memory_order_relaxed);
   }
   // Latest cross-process under-UI scene request read from the bridge page.
   bool scene_request(SceneRequest &out) const;
   // Completion words written back to the client's bridge page.
   // Wakes the bridge worker immediately so Under-UI handoff never waits for the 0.5 ms poll timer.
   void set_scene_done(std::uint64_t frame) {
      sceneDone_.store(frame, std::memory_order_release);
      wake_bridge();
   }
   void set_scene_ready(bool ready) {
      sceneReady_.store(ready ? 1ULL : 0ULL, std::memory_order_release);
      wake_bridge();
   }
   // Drops the acknowledged-scene latch.  The ack is only trusted while the
   // engine reports the scene ready, so releasing the shared scene textures
   // brings the overlay's own chain back until a new grade lands.
   void clear_scene_ack() { underUiAck_.store(0, std::memory_order_relaxed); }
   // Auto-reset event pulsed when a new scene request frame lands.
   HANDLE scene_request_event() const { return sceneRequestEvent_.get(); }
   // Pops the oldest unread published frame. A queued frame whose colour or
   // paired depth slot has been reused by a newer publish is evicted on arrival,
   // so every returned frame still names live colour and paired depth surfaces.
   bool take_bridge_color(ColorFrame &frame);
   // Pops the newest unread published frame and drops older superseded frames.
   // Prevents FIFO queue buildup (30+ ms lag, camera-vs-pixel desync, and ring
   // wraparound collisions) when Roblox runs faster than Frame Generation presents.
   bool take_latest_bridge_color(ColorFrame &frame);
   bool bridge_color_pending() const { return bridgeColorPending_.load() != 0; }
   // Manual-reset event: stays signaled while the queue has frames, so a
   // producer faster than the consumer wakes the render loop for every queued
   // frame instead of coalescing arrivals into one auto-reset pulse.
   HANDLE bridge_color_event() const { return bridgeColorEvent_.get(); }
   bool depth(DepthHeader &header, std::vector<float> &pixels);
   // The client's scene viewport, for Dynamic Resolution Scaling.  Full-size
   // means the scene covers the target and no remap is needed.
   bool scene_rect(int out[4]) const
   {
      out[0] = static_cast<int>(sceneLeft_.load());
      out[1] = static_cast<int>(sceneTop_.load());
      out[2] = static_cast<int>(sceneRight_.load());
      out[3] = static_cast<int>(sceneBottom_.load());
      return out[2] > out[0] && out[3] > out[1];
   }
   // Outcome code of the swapchain colour copy, from its own bridge word.
   std::uint64_t colour_result() const { return colourResult_.load(); }
   DWORD failure() const { return failure_.load(); }
   DWORD color_error() const { return colorError_.load(); }
   DWORD depth_error() const { return depthError_.load(); }

private:
   void receive_color();
   void receive_depth();
   // Fallback for a client whose depth is published in the bridge page rather
   // than over the pipe: reads the 2 Hz thumbnail and its header from the page
   // the injector names in %TEMP%, and publishes it as a depth frame.
   void receive_bridge();
   void drain_pass_ring(HANDLE process, std::uintptr_t base);
   void close_pass_ring();
   void wake_bridge() const {
      if (HANDLE h = bridgeWakeHandle_.load(std::memory_order_acquire)) {
         SetEvent(h);
      }
   }
   struct CachedCamera {
      float values[17]{};
      std::uint64_t tick = 0;
      std::uint64_t sequence = 0;
      ULONGLONG capturedMs = 0;
      bool valid = false;
   };
   DWORD process_;
   Handle stopped_;
   Handle bridgeWakeEvent_;
   std::atomic<HANDLE> bridgeWakeHandle_{nullptr};
   Handle bridgeColorEvent_;
   std::thread colorWorker_;
   std::thread depthWorker_;
   std::thread bridgeWorker_;
   FILE *passRingFile_ = nullptr;
   std::uint32_t passRingLast_ = 0;
   DWORD passRingLastCheck_ = 0;
   bool passRingNotedEmpty_ = false;
   bool passRingEmptyReported_ = false;
   std::vector<bridge::PassRingEntry> passRingEntries_;
   std::mutex colorLock_;
   std::mutex depthLock_;
   std::mutex bridgeColorLock_;
   ColorFrame color_{};
   ColorFrame bridgeColor_{};
   // One entry per colour/depth ring slot: a full queue is the whole live ring.
   static constexpr std::size_t kBridgeColorQueue = 8;
   std::array<ColorFrame, kBridgeColorQueue> bridgeQueued_{};
   std::size_t bridgeQueueHead_ = 0;
   std::size_t bridgeQueueCount_ = 0;
   std::atomic<std::size_t> bridgeColorPending_{0};
   DepthHeader depth_{};
   std::vector<float> pixels_;
   bool colorConnected_ = false;
   bool bridgeColorLive_ = false;
   bool depthAvailable_ = false;
   std::atomic<std::uint64_t> sceneLeft_{0};
   std::atomic<std::uint64_t> sceneTop_{0};
   std::atomic<std::uint64_t> sceneRight_{0};
   std::atomic<std::uint64_t> sceneBottom_{0};
   std::atomic<std::uint64_t> colourResult_{0};
   std::atomic<DWORD> failure_{0};
   std::atomic<DWORD> colorError_{ERROR_PIPE_NOT_CONNECTED};
   std::atomic<DWORD> depthError_{ERROR_PIPE_NOT_CONNECTED};
   std::atomic<bool> bridgeFresh_{false};
   std::atomic<bool> bridgeColorActive_{false};
   std::atomic<std::uint64_t> underUi_{0};
   std::atomic<std::uint64_t> underUiAck_{0};
   std::array<std::atomic<float>, 5> underUiParams_{};
   std::atomic<std::uint64_t> cameraWanted_{0};
   // Bridge page base published by the bridge worker, so camera() can read the
   // measured camera block without its own mapping walk.
   std::atomic<std::uintptr_t> bridgeBase_{0};
   mutable std::mutex cameraLock_;
   mutable Handle cameraProcess_;
   mutable std::mutex cameraCacheLock_;
   mutable CachedCamera cachedCamera_{};
   mutable std::mutex sceneRequestLock_;
   SceneRequest sceneRequest_{};
   Handle sceneRequestEvent_;
   Handle sceneDoneEvent_;
   std::atomic<std::uint64_t> sceneDone_{0};
   std::atomic<std::uint64_t> sceneReady_{0};
   std::atomic<ULONGLONG> pipeDepthMilliseconds_{0};
   FILE *log_ = nullptr;
};

}
