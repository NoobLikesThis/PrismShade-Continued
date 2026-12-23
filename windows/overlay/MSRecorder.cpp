#include "MSRecorder.h"

#include "../transport/MSDepthCodec.h"
#include "../transport/MSRecording.h"

#include <algorithm>
#include <cstdio>
#include <cstring>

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

#pragma comment(lib, "mfplat.lib")
#pragma comment(lib, "mfreadwrite.lib")
#pragma comment(lib, "mfuuid.lib")

namespace prismshade::windows {
namespace {

constexpr std::uint32_t kDefaultFps = 30;
constexpr std::uint32_t kVideoBitrate = 12'000'000;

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
      if (FAILED(MFCreateAttributes(&attributes, 1)) || attributes == nullptr) {
         problem = "no writer attributes";
         return false;
      }
      attributes->SetUINT32(MF_SINK_WRITER_DISABLE_THROTTLING, TRUE);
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
      outputType->SetUINT32(MF_MT_AVG_BITRATE, kVideoBitrate);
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

   depthWidth_ = std::max(1u, colourWidth / 2);
   depthHeight_ = std::max(1u, colourHeight / 2);

   depth_ = nullptr;
   const std::filesystem::path depthFile = folder_ / "depth.bin";
   if (_wfopen_s(&depth_, depthFile.c_str(), L"wb") != 0 || depth_ == nullptr) {
      depth_ = nullptr;
      problem = "depth.bin could not be opened";
      return false;
   }

   recording::Header header;
   header.frameWidth = colourWidth;
   header.frameHeight = colourHeight;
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
   if (!video_->open(folder_ / "color.mp4", colourWidth, colourHeight, fps_, videoProblem)) {
      // Depth is still worth keeping: a take without video can be processed later,
      // and the state says exactly what happened.
      videoState_ = "unavailable: " + videoProblem;
      video_.reset();
   } else {
      videoState_ = "h264";
   }

   frames_ = 0;
   bytes_ = 0;
   startedMicroseconds_ = now_microseconds();
   active_ = true;
   problem.clear();
   return true;
}

void Recorder::submit(const std::uint8_t *bgra, std::uint32_t width, std::uint32_t height, const float *depth,
   std::uint32_t depthWidth, std::uint32_t depthHeight)
{
   // Media Foundation counts in 100-nanosecond units; the clock here reads
   // microseconds, so the difference is scaled once, here.
   const std::int64_t elapsed = (now_microseconds() - startedMicroseconds_) * 10;
   submit_at(bgra, width, height, depth, depthWidth, depthHeight, elapsed);
}

void Recorder::submit_at(const std::uint8_t *bgra, std::uint32_t width, std::uint32_t height, const float *depth,
   std::uint32_t depthWidth, std::uint32_t depthHeight, std::int64_t elapsed)
{
   if (!active_ || depth_ == nullptr) return;

   // Colour first: the video clock is this frame's timestamp, and a take whose
   // video and depth disagree on order is worse than one missing a frame.
   if (video_ != nullptr && bgra != nullptr && width == video_->width && height == video_->height) {
      video_->write(bgra, elapsed);
   }

   if (depth != nullptr && depthWidth >= 2 && depthHeight >= 2) {
      reduced_.resize(static_cast<std::size_t>(depthWidth_) * depthHeight_);
      for (std::uint32_t y = 0; y < depthHeight_; ++y) {
         const std::uint32_t sourceY = std::min(depthHeight - 1, y * 2);
         const std::uint32_t sourceY2 = std::min(depthHeight - 1, y * 2 + 1);
         for (std::uint32_t x = 0; x < depthWidth_; ++x) {
            const std::uint32_t sourceX = std::min(depthWidth - 1, x * 2);
            const std::uint32_t sourceX2 = std::min(depthWidth - 1, x * 2 + 1);
            const std::size_t at = static_cast<std::size_t>(y) * depthWidth_ + x;
            reduced_[at] = median4(depth[static_cast<std::size_t>(sourceY) * depthWidth + sourceX],
               depth[static_cast<std::size_t>(sourceY) * depthWidth + sourceX2],
               depth[static_cast<std::size_t>(sourceY2) * depthWidth + sourceX],
               depth[static_cast<std::size_t>(sourceY2) * depthWidth + sourceX2]);
         }
      }

      encoded_.resize(depthcodec::bound(depthWidth_, depthHeight_));
      const std::size_t size = depthcodec::encode(reduced_.data(), depthWidth_, depthHeight_, encoded_.data(),
         encoded_.size());
      if (size > 0) {
         recording::FrameRecord record;
         record.index = static_cast<std::uint32_t>(frames_);
         record.ptsMicroseconds = elapsed;
         if (recording::write_frame(depth_, record, encoded_.data(), static_cast<std::uint32_t>(size))) {
            bytes_ += size;
         }
      }
   }

   ++frames_;
}

void Recorder::stop()
{
   if (!active_) return;
   active_ = false;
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
