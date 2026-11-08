#pragma once

#include "../transport/MSDepthPacket.h"

#include <vector>

namespace prismshade::windows {

bool publisher_start();
void publisher_stop();
void publish_depth(const DepthHeader &header, std::vector<float> &pixels);

// Points the publisher at the page the injector committed in the target.  With
// a bridge set, frames are stored there and the pipe worker is never needed:
// no thread is created inside the client.  Zero clears it.
void publisher_set_bridge(unsigned long long base, unsigned long long size);

// Bumps a counter in the bridge page with a plain store.  Called at the top of
// the Present detour, before anything that can throw or block.
void publisher_mark_detour();

// Records the shared depth surface in the bridge page: one NT handle plus the
// shape it was created with.  The injector relays it to the overlay, which
// opens the texture on its own device and reads real depth off the GPU.
void publisher_shared_depth(std::uint64_t handle, std::uint32_t width,
   std::uint32_t height, std::uint32_t format, std::uint64_t frame);

}
