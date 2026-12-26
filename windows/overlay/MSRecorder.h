#pragma once

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>
#include <vector>

// A take: colour video plus the depth sidecar, in a folder of its own.
//
// The split is the macOS recorder's, and it is the reason a take is useful twice:
// the video is what the person watches, the sidecar is what a tool re-processes
// without needing the game again.
namespace prismshade::windows {

class Recorder {
public:
   Recorder();
   ~Recorder();
   Recorder(const Recorder &) = delete;
   Recorder &operator=(const Recorder &) = delete;

   // Creates the folder and opens both writers. `colourWidth`/`colourHeight` are
   // what the video is encoded at; the depth sidecar is written at half of them.
   // `fps` is the timeline the video is written on: 30 by default, up to 120 for a
   // person who wants it and has the disk for it.
   bool start(const std::filesystem::path &folder, std::uint32_t colourWidth, std::uint32_t colourHeight,
      std::uint32_t fps, std::string &problem);
   void stop();

   bool active() const { return active_; }
   // Colour is BGRA rows, top down; depth is the same frame's depth, full size.
   void submit(const std::uint8_t *bgra, std::uint32_t width, std::uint32_t height, const float *depth,
      std::uint32_t depthWidth, std::uint32_t depthHeight);

   // The same, at a presentation time the caller owns, in 100-nanosecond units. The live path reads the wall
   // clock; the offline renderer runs faster than real time and has to hand the
   // encoder a frame clock instead, or the samples overlap and the codec drops them.
   void submit_at(const std::uint8_t *bgra, std::uint32_t width, std::uint32_t height, const float *depth,
      std::uint32_t depthWidth, std::uint32_t depthHeight, std::int64_t pts);

   std::uint64_t frames() const { return frames_; }
   std::uint64_t bytes() const { return bytes_.load(std::memory_order_relaxed); }
   const std::filesystem::path &folder() const { return folder_; }
   const std::string &videoState() const { return videoState_; }
   std::uint32_t fps() const { return fps_; }

private:
   struct Video;
   struct Worker;

   void write_frame_sync(const std::uint8_t *bgra, std::uint32_t width, std::uint32_t height,
      const float *depth, std::uint32_t depthWidth, std::uint32_t depthHeight,
      std::uint32_t index, std::int64_t elapsed);
   void enqueue_frame(const std::uint8_t *bgra, std::uint32_t width, std::uint32_t height,
      const float *depth, std::uint32_t depthWidth, std::uint32_t depthHeight,
      bool useAutoCfr, std::int64_t explicitPts, bool dropIfFull);

   bool active_ = false;
   std::filesystem::path folder_;
   std::FILE *depth_ = nullptr;
   std::unique_ptr<Video> video_;
   std::unique_ptr<Worker> worker_;
   std::string videoState_ = "not started";
   std::uint32_t fps_ = 30;
   std::uint32_t depthWidth_ = 0;
   std::uint32_t depthHeight_ = 0;
   std::uint64_t frames_ = 0;
   std::atomic<std::uint64_t> bytes_{0};
   std::vector<std::uint8_t> encoded_;
   std::vector<std::uint8_t> videoFrame_;
   std::vector<float> reduced_;
   std::int64_t startedMicroseconds_ = 0;
   std::int64_t firstFrameMicroseconds_ = 0;
   std::int64_t lastPtsTick_ = -1;
};

} // namespace prismshade::windows
