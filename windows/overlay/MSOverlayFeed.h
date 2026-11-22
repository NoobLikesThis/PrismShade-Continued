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
   // The frame the client published from its own OM call, when there is one. The
   // handle is a global shared handle, valid across processes.
   bool bridge_color(std::uint64_t &handle, UINT &width, UINT &height, std::uint32_t &format, std::uint64_t &frame);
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
   DWORD process_;
   Handle stopped_;
   std::thread colorWorker_;
   std::thread depthWorker_;
   std::thread bridgeWorker_;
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
   std::atomic<bool> bridgeFresh_{false};
   std::atomic<ULONGLONG> pipeDepthMilliseconds_{0};
   // Colour published by the client's own OM call, guarded by colorLock_.
   std::uint64_t bridgeColorHandle_ = 0;
   std::uint32_t bridgeColorWidth_ = 0;
   std::uint32_t bridgeColorHeight_ = 0;
   std::uint32_t bridgeColorFormat_ = 0;
   std::uint64_t bridgeColorFrame_ = 0;
   FILE *log_ = nullptr;
};

}
