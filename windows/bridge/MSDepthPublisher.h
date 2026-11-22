#pragma once

#include "../transport/MSDepthPacket.h"

#include <vector>

namespace prismshade::windows {

bool publisher_start();

// True when the injector committed a bridge page for this process.  Publishers
// only start in that mode; without it they would add a thread, a pipe and a
// log file to somebody else's process for no gain.
bool publisher_bridge_active();
void publisher_stop();
void publish_depth(const DepthHeader &header, std::vector<float> &pixels);

// Points the publisher at the page the injector committed in the target.  With
// a bridge set, frames are stored there and the pipe worker is never needed:
// no thread is created inside the client.  Zero clears it.
void publisher_set_bridge(unsigned long long base, unsigned long long size);

// Bumps a counter in the bridge page with a plain store.  Called at the top of
// the Present detour, before anything that can throw or block.
void publisher_mark_detour();

// Factory-path counters, stored as four u64 at bridge+0x780 so the loader can
// read them after mapping: tables delivered, tables hooked, chains adopted,
// adopt attempts.  No-op without a bridge.
void publisher_diag_value(unsigned index, unsigned long long value);

// Records the shared depth surface in the bridge page: one NT handle plus the
// shape it was created with.  The injector relays it to the overlay, which
// opens the texture on its own device and reads real depth off the GPU.
void publisher_shared_depth(std::uint64_t handle, std::uint32_t width,
   std::uint32_t height, std::uint32_t format, std::uint64_t frame);
void publisher_shared_color(std::uint64_t handle, std::uint32_t width,
   std::uint32_t height, std::uint32_t format, std::uint64_t adapter, std::uint64_t frame);

// Records why the colour lane refused a frame.  Written from the client's Present
// thread instead of a log line, because the mapped image has no CRT.
void publisher_color_status(std::uint32_t reason, std::uint32_t dxgiFormat,
   std::uint32_t samples, std::uint32_t width, std::uint32_t height);

}
