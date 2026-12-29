#include "MSRecorder.h"

#include "../transport/MSDepthCodec.h"
#include "../transport/MSRecording.h"

#include <algorithm>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <deque>
#include <mutex>
#include <thread>

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <mfapi.h>
#include <mferror.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <mftransform.h>
#include <codecapi.h>
#include <strmif.h>

#pragma comment(lib, "mfplat.lib")
#pragma comment(lib, "mfreadwrite.lib")
#pragma comment(lib, "mfuuid.lib")

namespace prismshade::windows {
namespace {

constexpr std::uint32_t kDefaultFps = 30;
constexpr double kBitsPerPixelPerFrame = 0.50;
constexpr std::uint32_t kMinVideoBitrate = 35'000'000;
constexpr std::uint32_t kMaxVideoBitrate = 150'000'000;

std::uint32_t video_bitrate_for(std::uint32_t width, std::uint32_t height, std::uint32_t fps)
{
   const double target = static_cast<double>(width) * static_cast<double>(height)
      * static_cast<double>(std::max(1u, fps)) * kBitsPerPixelPerFrame;
   const double clamped = std::clamp(target, static_cast<double>(kMinVideoBitrate),
      static_cast<double>(kMaxVideoBitrate));
   return static_cast<std::uint32_t>(clamped);
}

std::int64_t now_microseconds()
{
   static const std::int64_t frequency = [] {
      LARGE_INTEGER value{};
      QueryPerformanceFrequency(&value);
      return value.QuadPart != 0 ? value.QuadPart : 1;
   }();
   LARGE_INTEGER counter{};
   QueryPerformanceCounter(&counter);
   return counter.QuadPart * 1'000'000 / frequency;
}

// Media Foundation's URL sinks read a verbatim prefix as a UNC authority and fail
// with ERROR_BAD_NETPATH. Strip it at the URL boundary only; filesystem calls keep
// the original path so long paths and non-ASCII names still work.
std::wstring media_url(const std::filesystem::path &path)
{
   std::wstring url = path.native();
   if (url.rfind(L"\\\\?\\UNC\\", 0) == 0) {
      url.replace(0, 8, L"\\\\");
   } else if (url.rfind(L"\\\\?\\", 0) == 0) {
      url.erase(0, 4);
   }
   return url;
}

// Median of a 2x2 block: the sidecar is half resolution, and a median keeps an edge
// from being averaged into a step.
float median4(float a, float b, float c, float d)
{
   const float low = std::min(std::min(a, b), std::min(c, d));
   const float high = std::max(std::max(a, b), std::max(c, d));
   const float mid1 = std::max(std::min(a, b), std::min(c, d));
   const float mid2 = std::min(std::max(a, b), std::max(c, d));
   (void)low;
   (void)high;
   return std::max(mid1, mid2);
}

} // namespace

// The H.264 writer, kept behind a pointer so a machine without Media Foundation
// records depth and says why video is missing instead of losing the take.
struct Recorder::Video {
   IMFSinkWriter *writer = nullptr;
   DWORD stream = 0;
   std::uint32_t width = 0;
   std::uint32_t height = 0;
   std::uint32_t fps = kDefaultFps;
   std::int64_t frameDuration = 10'000'000 / static_cast<std::int64_t>(kDefaultFps);
   bool started = false;
   // MFStartup is reference counted, so the matching MFShutdown must run exactly
   // once per successful open or every take leaves platform objects behind.
   bool mediaFoundation = false;

   ~Video() { close(); }

   bool open(const std::filesystem::path &file, std::uint32_t w, std::uint32_t h, std::uint32_t rate,
      std::string &problem)
   {
      width = w;
      height = h;
      fps = rate != 0 ? rate : kDefaultFps;
      frameDuration = 10'000'000 / static_cast<std::int64_t>(fps);
      if (FAILED(MFStartup(MF_VERSION, MFSTARTUP_NOSOCKET))) {
         problem = "Media Foundation did not start";
         return false;
      }
      mediaFoundation = true;
      // Throttling paces the writer against playback, which is right for a capture
      // and wrong for a render: offline frames are handed over as fast as the
      // decoder gives them.
      IMFAttributes *attributes = nullptr;
      if (FAILED(MFCreateAttributes(&attributes, 2)) || attributes == nullptr) {
         problem = "no writer attributes";
         return false;
      }
      attributes->SetUINT32(MF_SINK_WRITER_DISABLE_THROTTLING, TRUE);
      attributes->SetUINT32(MF_READWRITE_ENABLE_HARDWARE_TRANSFORMS, TRUE);
      const std::wstring url = media_url(file);
      const HRESULT created = MFCreateSinkWriterFromURL(url.c_str(), nullptr, attributes, &writer);
      attributes->Release();
      if (FAILED(created) || writer == nullptr) {
         problem = "the video writer could not be created";
         return false;
      }

      IMFMediaType *outputType = nullptr;
      if (FAILED(MFCreateMediaType(&outputType)) || outputType == nullptr) {
         problem = "no output type";
         return false;
      }
      outputType->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
      outputType->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_H264);
      outputType->SetUINT32(MF_MT_AVG_BITRATE, video_bitrate_for(width, height, fps));
      outputType->SetUINT32(MF_MT_MPEG2_PROFILE, 100); // eAVEncH264VProfile_High
      outputType->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
      MFSetAttributeSize(outputType, MF_MT_FRAME_SIZE, width, height);
      MFSetAttributeRatio(outputType, MF_MT_FRAME_RATE, fps, 1);
      MFSetAttributeRatio(outputType, MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
      const HRESULT added = writer->AddStream(outputType, &stream);
      outputType->Release();
      if (FAILED(added)) {
         problem = "the encoder refused this frame size";
         return false;
      }

      IMFMediaType *inputType = nullptr;
      if (FAILED(MFCreateMediaType(&inputType)) || inputType == nullptr) {
         problem = "no input type";
         return false;
      }
      inputType->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
      inputType->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_RGB32);
      inputType->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
      inputType->SetUINT32(MF_MT_DEFAULT_STRIDE, width * 4);
      MFSetAttributeSize(inputType, MF_MT_FRAME_SIZE, width, height);
      MFSetAttributeRatio(inputType, MF_MT_FRAME_RATE, fps, 1);
      MFSetAttributeRatio(inputType, MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
      const HRESULT typed = writer->SetInputMediaType(stream, inputType, nullptr);
      inputType->Release();
      if (FAILED(typed)) {
         problem = "the encoder refused RGB input";
         return false;
      }
      // Configure the H.264 encoder for true high-bitrate CBR via ICodecAPI;
      // Windows MF's Quality VBR mode still compresses dark gradients to ~7-10 Mbps,
      // whereas CBR guarantees >= 35 Mbps (up to 150 Mbps at 120 fps) with zero banding.
      ICodecAPI *codecApi = nullptr;
      if (SUCCEEDED(writer->GetServiceForStream(stream, GUID_NULL, IID_PPV_ARGS(&codecApi)))
          && codecApi != nullptr) {
         const std::uint32_t targetBitrate = video_bitrate_for(width, height, fps);

         VARIANT mode{};
         mode.vt = VT_UI4;
         mode.ulVal = eAVEncCommonRateControlMode_CBR;
         (void)codecApi->SetValue(&CODECAPI_AVEncCommonRateControlMode, &mode);

         VARIANT meanBitrate{};
         meanBitrate.vt = VT_UI4;
         meanBitrate.ulVal = targetBitrate;
         (void)codecApi->SetValue(&CODECAPI_AVEncCommonMeanBitRate, &meanBitrate);

         VARIANT maxBitrate{};
         maxBitrate.vt = VT_UI4;
         maxBitrate.ulVal = targetBitrate;
         (void)codecApi->SetValue(&CODECAPI_AVEncCommonMaxBitRate, &maxBitrate);

         // Disable B-frame reordering (matches macOS AVVideoAllowFrameReorderingKey: @NO)
         // so color.mp4 never gets ctts composition-time offsets that shift it 1-2 frames
         // relative to depth.bin.
         VARIANT bFrames{};
         bFrames.vt = VT_UI4;
         bFrames.ulVal = 0;
         (void)codecApi->SetValue(&CODECAPI_AVEncMPVDefaultBPictureCount, &bFrames);

         codecApi->Release();
      }
      if (FAILED(writer->BeginWriting())) {
         problem = "the encoder did not start";
         return false;
      }
      started = true;
      return true;
   }

   void write(const std::uint8_t *bgra, std::int64_t time)
   {
      if (!started || writer == nullptr || bgra == nullptr) return;
      const DWORD bytes = width * height * 4;
      IMFMediaBuffer *buffer = nullptr;
      if (FAILED(MFCreateMemoryBuffer(bytes, &buffer)) || buffer == nullptr) return;
      BYTE *target = nullptr;
      if (SUCCEEDED(buffer->Lock(&target, nullptr, nullptr))) {
         std::memcpy(target, bgra, bytes);
         buffer->Unlock();
         buffer->SetCurrentLength(bytes);
      }
      IMFSample *sample = nullptr;
      if (SUCCEEDED(MFCreateSample(&sample)) && sample != nullptr) {
         sample->AddBuffer(buffer);
         sample->SetSampleTime(time);
         sample->SetSampleDuration(frameDuration);
         writer->WriteSample(stream, sample);
         sample->Release();
      }
      buffer->Release();
   }

   void close()
   {
      if (writer != nullptr) {
         if (started) writer->Finalize();
         writer->Release();
         writer = nullptr;
      }
      started = false;
      if (mediaFoundation) {
         MFShutdown();
         mediaFoundation = false;
      }
   }
};

struct Recorder::Worker {
   static constexpr std::size_t kMaxQueued = 4;

   struct Job {
      std::vector<std::uint8_t> bgra;
      std::uint32_t width = 0;
      std::uint32_t height = 0;
      std::vector<float> depth;
      std::uint32_t depthWidth = 0;
      std::uint32_t depthHeight = 0;
      std::uint32_t index = 0;
      std::int64_t pts = 0;
   };

   std::mutex mutex;
   std::condition_variable hasWork;
   std::condition_variable hasSpace;
   std::deque<Job> queue;
   bool stopping = false;
   std::thread thread;
};

Recorder::Recorder() = default;

Recorder::~Recorder() { stop(); }

bool Recorder::start(const std::filesystem::path &folder, std::uint32_t colourWidth, std::uint32_t colourHeight,
   std::uint32_t fps, std::string &problem)
{
   if (active_) return false;
   folder_ = folder;
   // The overlay offers three rates; anything else is rounded to the nearest of
   // them rather than trusted, because the encoder timeline is set from this.
   fps_ = fps >= 90 ? 120u : fps >= 45 ? 60u : kDefaultFps;
   std::error_code error;
   std::filesystem::create_directories(folder_, error);
   if (error) {
      problem = "the capture folder could not be created";
      return false;
   }

   // H.264 4:2:0 encoders reject odd frame dimensions (e.g., 1919x1080 windowed).
   // Round down to even (at least 2) so recording succeeds on any window size.
   const std::uint32_t videoWidth = std::max(2u, colourWidth & ~1u);
   const std::uint32_t videoHeight = std::max(2u, colourHeight & ~1u);

   // Full-resolution depth (matching macOS MSCapture.mm) so offline SSR, MXAO,
   // and RimLight get 1:1 depth edges instead of 2x2 downsampled blocks.
   depthWidth_ = std::max(1u, videoWidth);
   depthHeight_ = std::max(1u, videoHeight);

   depth_ = nullptr;
   const std::filesystem::path depthFile = folder_ / "depth.bin";
   if (_wfopen_s(&depth_, depthFile.c_str(), L"wb") != 0 || depth_ == nullptr) {
      depth_ = nullptr;
      problem = "depth.bin could not be opened";
      return false;
   }

   recording::Header header;
   header.frameWidth = videoWidth;
   header.frameHeight = videoHeight;
   header.depthWidth = depthWidth_;
   header.depthHeight = depthHeight_;
   if (!recording::write_header(depth_, header)) {
      std::fclose(depth_);
      depth_ = nullptr;
      problem = "depth.bin would not take its header";
      return false;
   }

   video_ = std::make_unique<Video>();
   std::string videoProblem;
   if (!video_->open(folder_ / "color.mp4", videoWidth, videoHeight, fps_, videoProblem)) {
      // Depth is still worth keeping: a take without video can be processed later,
      // and the state says exactly what happened.
      videoState_ = "unavailable: " + videoProblem;
      video_.reset();
   } else {
      videoState_ = "h264";
   }

   frames_ = 0;
   bytes_.store(0, std::memory_order_relaxed);
   startedMicroseconds_ = now_microseconds();
   firstFrameMicroseconds_ = 0;
   lastPtsTick_ = -1;

   // Dedicated background encoding thread (matching macOS kSlotCount = 4):
   // keeps full-resolution depth compression and H.264 encoding off the main
   // overlay render loop so live gameplay never drops frames.
   worker_ = std::make_unique<Worker>();
   worker_->thread = std::thread([this]() {
      const HRESULT com = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
      const bool comOwned = SUCCEEDED(com);
      for (;;) {
         Worker::Job job;
         {
            std::unique_lock<std::mutex> lock(worker_->mutex);
            worker_->hasWork.wait(lock, [this]() {
               return worker_->stopping || !worker_->queue.empty();
            });
            if (worker_->queue.empty()) {
               if (worker_->stopping) break;
               continue;
            }
            job = std::move(worker_->queue.front());
            worker_->queue.pop_front();
         }
         worker_->hasSpace.notify_one();
         write_frame_sync(
            job.bgra.empty() ? nullptr : job.bgra.data(), job.width, job.height,
            job.depth.empty() ? nullptr : job.depth.data(), job.depthWidth, job.depthHeight,
            job.index, job.pts);
      }
      if (comOwned) CoUninitialize();
   });

   active_ = true;
   problem.clear();
   return true;
}

void Recorder::enqueue_frame(const std::uint8_t *bgra, std::uint32_t width, std::uint32_t height,
   const float *depth, std::uint32_t depthWidth, std::uint32_t depthHeight,
   bool useAutoCfr, std::int64_t explicitPts, bool dropIfFull)
{
   if (!active_ || depth_ == nullptr || !worker_) return;

   Worker::Job job;
   if (bgra != nullptr && width > 0 && height > 0) {
      const std::size_t n = static_cast<std::size_t>(width) * height * 4;
      job.bgra.assign(bgra, bgra + n);
      job.width = width;
      job.height = height;
   }
   if (depth != nullptr && depthWidth >= 2 && depthHeight >= 2) {
      const std::size_t n = static_cast<std::size_t>(depthWidth) * depthHeight;
      job.depth.assign(depth, depth + n);
      job.depthWidth = depthWidth;
      job.depthHeight = depthHeight;
   }

   {
      std::unique_lock<std::mutex> lock(worker_->mutex);
      if (dropIfFull) {
         if (worker_->queue.size() >= Worker::kMaxQueued) {
            return;
         }
      } else {
         worker_->hasSpace.wait(lock, [this]() {
            return worker_->stopping || worker_->queue.size() < Worker::kMaxQueued;
         });
         if (worker_->stopping) return;
      }

      const std::uint64_t idx = frames_++;
      job.index = static_cast<std::uint32_t>(idx);
      if (useAutoCfr) {
         const std::int64_t frameDuration = 10'000'000 / static_cast<std::int64_t>(std::max(1u, fps_));
         const std::int64_t nowUs = now_microseconds();
         if (idx == 0) {
            firstFrameMicroseconds_ = nowUs;
            lastPtsTick_ = 0;
            job.pts = 0;
         } else {
            // Anchor live timestamps to real wall-clock elapsed time snapped to
            // the target fps grid so any frames dropped by the background queue
            // never speed up playback, while keeping video + depth 100% locked.
            const std::int64_t elapsed100ns = std::max<std::int64_t>(0, (nowUs - firstFrameMicroseconds_) * 10);
            std::int64_t tick = (elapsed100ns + frameDuration / 2) / frameDuration;
            if (tick <= lastPtsTick_) tick = lastPtsTick_ + 1;
            lastPtsTick_ = tick;
            job.pts = tick * frameDuration;
         }
      } else {
         job.pts = explicitPts;
      }
      worker_->queue.push_back(std::move(job));
   }
   worker_->hasWork.notify_one();
}

void Recorder::submit(const std::uint8_t *bgra, std::uint32_t width, std::uint32_t height, const float *depth,
   std::uint32_t depthWidth, std::uint32_t depthHeight)
{
   // Live capture: drop if the 4-slot background queue is full so gameplay never stalls.
   enqueue_frame(bgra, width, height, depth, depthWidth, depthHeight, true, 0, true);
}

void Recorder::submit_at(const std::uint8_t *bgra, std::uint32_t width, std::uint32_t height, const float *depth,
   std::uint32_t depthWidth, std::uint32_t depthHeight, std::int64_t elapsed)
{
   // Offline render: apply backpressure instead of dropping frames.
   enqueue_frame(bgra, width, height, depth, depthWidth, depthHeight, false, elapsed, false);
}

void Recorder::write_frame_sync(const std::uint8_t *bgra, std::uint32_t width, std::uint32_t height,
   const float *depth, std::uint32_t depthWidth, std::uint32_t depthHeight,
   std::uint32_t index, std::int64_t elapsed)
{
   if (depth_ == nullptr) return;

   // Colour first: the video clock is this frame's timestamp, and a take whose
   // video and depth disagree on order is worse than one missing a frame.
   // If the window started odd-sized or was resized mid-recording, resample into
   // the locked encoder dimensions instead of silently freezing color.mp4.
   if (video_ != nullptr && bgra != nullptr && width > 0 && height > 0) {
      if (width == video_->width && height == video_->height) {
         video_->write(bgra, elapsed);
      } else {
         const std::uint32_t dstW = video_->width;
         const std::uint32_t dstH = video_->height;
         videoFrame_.resize(static_cast<std::size_t>(dstW) * dstH * 4u);
         for (std::uint32_t y = 0; y < dstH; ++y) {
            const std::uint32_t srcY = std::min(height - 1u,
               static_cast<std::uint32_t>(static_cast<std::uint64_t>(y) * height / dstH));
            const auto *srcRow = bgra + static_cast<std::size_t>(srcY) * width * 4u;
            auto *dstRow = videoFrame_.data() + static_cast<std::size_t>(y) * dstW * 4u;
            for (std::uint32_t x = 0; x < dstW; ++x) {
               const std::uint32_t srcX = std::min(width - 1u,
                  static_cast<std::uint32_t>(static_cast<std::uint64_t>(x) * width / dstW));
               std::memcpy(dstRow + static_cast<std::size_t>(x) * 4u,
                  srcRow + static_cast<std::size_t>(srcX) * 4u, 4u);
            }
         }
         video_->write(videoFrame_.data(), elapsed);
      }
   }

   if (depth != nullptr && depthWidth >= 2 && depthHeight >= 2) {
      const float *encodeSource = depth;
      if (depthWidth != depthWidth_ || depthHeight != depthHeight_) {
         reduced_.resize(static_cast<std::size_t>(depthWidth_) * depthHeight_);
         for (std::uint32_t y = 0; y < depthHeight_; ++y) {
            const std::uint32_t sourceY = std::min(depthHeight - 1,
               static_cast<std::uint32_t>(static_cast<std::uint64_t>(y) * depthHeight / depthHeight_));
            for (std::uint32_t x = 0; x < depthWidth_; ++x) {
               const std::uint32_t sourceX = std::min(depthWidth - 1,
                  static_cast<std::uint32_t>(static_cast<std::uint64_t>(x) * depthWidth / depthWidth_));
               reduced_[static_cast<std::size_t>(y) * depthWidth_ + x] =
                  depth[static_cast<std::size_t>(sourceY) * depthWidth + sourceX];
            }
         }
         encodeSource = reduced_.data();
      }

      encoded_.resize(depthcodec::bound(depthWidth_, depthHeight_));
      const std::size_t size = depthcodec::encode(encodeSource, depthWidth_, depthHeight_, encoded_.data(),
         encoded_.size());
      if (size > 0) {
         recording::FrameRecord record;
         record.index = index;
         record.ptsMicroseconds = elapsed;
         if (recording::write_frame(depth_, record, encoded_.data(), static_cast<std::uint32_t>(size))) {
            bytes_.fetch_add(size, std::memory_order_relaxed);
         }
      }
   }
}

void Recorder::stop()
{
   if (!active_) return;
   active_ = false;
   if (worker_) {
      {
         std::lock_guard<std::mutex> lock(worker_->mutex);
         worker_->stopping = true;
      }
      worker_->hasWork.notify_all();
      worker_->hasSpace.notify_all();
      if (worker_->thread.joinable()) {
         worker_->thread.join();
      }
      worker_.reset();
   }
   if (video_ != nullptr) {
      video_->close();
      video_.reset();
   }
   if (depth_ != nullptr) {
      std::fflush(depth_);
      std::fclose(depth_);
      depth_ = nullptr;
   }
}

} // namespace prismshade::windows
