#include "MSOverlayFeed.h"

#include <exception>

namespace prismshade::windows {

bool OverlayFeed::start(FILE *log)
{
   log_ = log;
   stopped_.reset(CreateEventW(nullptr, TRUE, FALSE, nullptr));
   if (!stopped_) return false;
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
   } catch (...) {
      failure_ = ERROR_UNHANDLED_EXCEPTION;
      stop();
      return false;
   }
   return true;
}

void OverlayFeed::stop()
{
   if (stopped_) SetEvent(stopped_.get());
   if (colorWorker_.joinable()) colorWorker_.join();
   if (depthWorker_.joinable()) depthWorker_.join();
   stopped_.reset();
}

void OverlayFeed::receive_color()
{
   while (WaitForSingleObject(stopped_.get(), 0) != WAIT_OBJECT_0) {
      Handle pipe(CreateFileW(color_pipe(process_).c_str(), GENERIC_READ, 0, nullptr,
         OPEN_EXISTING, FILE_FLAG_OVERLAPPED, nullptr));
      if (!pipe) { colorError_ = GetLastError(); WaitForSingleObject(stopped_.get(), 100); continue; }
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
         WaitForSingleObject(stopped_.get(), 100);
         continue;
      }
      openFailures = 0;
      depthError_ = ERROR_SUCCESS;
      std::uint64_t lastFrame = 0;
      while (WaitForSingleObject(stopped_.get(), 0) != WAIT_OBJECT_0) {
         DepthPacket packet{};
         if (!pipe_transfer(pipe.get(), packet.data(), static_cast<DWORD>(packet.size()), false, stopped_.get(), 1500)) { depthError_ = GetLastError(); break; }
         DepthHeader header{};
         if (!decode_depth(packet, header) || header.process != process_) {
            depthError_ = ERROR_INVALID_DATA;
            if (openFailures++ < 3 && log_)
               std::fprintf(log_, "depth header rejected decode=%u process=%u want=%u\n", decode_depth(packet, header) ? 1U : 0U, header.process, process_);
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
      }
      std::lock_guard<std::mutex> guard(depthLock_);
      depth_.reason = DepthReason::Stopped;
      depth_.capturedMilliseconds = GetTickCount64();
      pixels_.clear();
      depthAvailable_ = true;
   }
}

bool OverlayFeed::color(ColorFrame &frame)
{
   std::lock_guard<std::mutex> guard(colorLock_);
   if (!colorConnected_ || !color_fresh(color_, GetTickCount64(), 1000)) return false;
   frame = color_;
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
