#pragma once

// Serves the depth pipe the overlay already consumes, from a process that never
// enters the target.
//
// The overlay opens \\.\pipe\PrismShadeDepth-<target pid> as a client and only
// validates the header's process field, so the server can be anyone holding the
// target's pid.  That is what lets injection be dropped entirely: this class is
// the injector replacement for depth, and window capture remains the colour
// side (ADR 0038).

// windows.h defines min/max as macros, which breaks std::min/std::max in the
// implementation; nothing here wants the macro forms.
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include "../transport/MSDepthPacket.h"

#include <atomic>
#include <cstdint>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace prismshade::windows {

class ExternalDepthServer {
public:
   ExternalDepthServer() = default;
   ~ExternalDepthServer();

   ExternalDepthServer(const ExternalDepthServer &) = delete;
   ExternalDepthServer &operator=(const ExternalDepthServer &) = delete;

   // `targetProcess` is the game's pid, not this process's: it selects the pipe
   // name the overlay is looking for.
   bool start(std::uint32_t targetProcess, std::wstring *stage = nullptr);
   void stop();

   // Queues the newest frame; the worker sends whichever frame is newest when
   // the reader is ready, so a slow consumer never builds a backlog.
   bool submit(const DepthHeader &header, std::vector<float> &pixels);

   bool connected() const { return connected_.load(); }
   unsigned long long sent() const { return sent_.load(); }

private:
   void run();

   std::thread worker_;
   HANDLE stop_ = nullptr;
   HANDLE updated_ = nullptr;
   std::mutex lock_;
   DepthHeader newest_{};
   std::vector<float> newestPixels_;
   bool pending_ = false;
   std::uint32_t target_ = 0;
   std::atomic<bool> connected_{false};
   std::atomic<unsigned long long> sent_{0};
};

// `external <pid> [frames]` streams synthesised depth for a live client;
// `external --self-test` runs the server against a local reader.
int external_command(int count, wchar_t **arguments);

}
