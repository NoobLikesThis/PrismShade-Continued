#pragma once

#include <cstdint>

namespace prismshade::windows {

// Values are the OverlayDepth query's wire contract. Zero also covers older
// hosts which do not handle the query. Append new states without renumbering.
enum class OverlayDepthStatus : std::uint32_t {
   unknown = 0,
   none = 1,
   candidate = 2,
   preview = 3,
   validated = 4,
};

// A fresh diagnostic candidate is never promoted to validated scene depth on
// freshness alone: `validated` is only true once a GPU-sampled grid of the depth
// the effects read passed the scene-depth check.  Window capture streams
// reconstructed depth from the external host, so this path decides how much is
// known, not whether depth exists.
inline OverlayDepthStatus overlay_depth_status(bool window_capture, bool preview,
   bool fresh_candidate, bool validated)
{
   (void)window_capture;
   if (preview) return OverlayDepthStatus::preview;
   if (validated) return OverlayDepthStatus::validated;
   if (!fresh_candidate) return OverlayDepthStatus::none;
   return OverlayDepthStatus::candidate;
}

}
