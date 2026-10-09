#pragma once

#include "../transport/MSWindowsPipe.h"
#include "../transport/MSColorPacket.h"
#include "../transport/MSDepthPacket.h"

#include <mutex>
#include <thread>
#include <vector>
#include <atomic>

namespace prismshade::windows {

class OverlayFeed {
public:
   explicit OverlayFeed(DWORD process) : process_(process) {}
   ~OverlayFeed() { stop(); }
   bool start(FILE *log = nullptr);
   void stop();
   bool color(ColorFrame &frame);
   bool depth(DepthHeader &header, std::vector<float> &pixels);
   DWORD failure() const { return failure_.load(); }
   DWORD color_error() const { return colorError_.load(); }
   DWORD depth_error() const { return depthError_.load(); }

private:
   void receive_color();
   void receive_depth();
   DWORD process_;
   Handle stopped_;
   std::thread colorWorker_;
   std::thread depthWorker_;
   std::mutex colorLock_;
   std::mutex depthLock_;
   ColorFrame color_{};
   DepthHeader depth_{};
   std::vector<float> pixels_;
   bool colorConnected_ = false;
   bool depthAvailable_ = false;
   std::atomic<DWORD> failure_{0};
   std::atomic<DWORD> colorError_{ERROR_PIPE_NOT_CONNECTED};
   std::atomic<DWORD> depthError_{ERROR_PIPE_NOT_CONNECTED};
   FILE *log_ = nullptr;
};

}
