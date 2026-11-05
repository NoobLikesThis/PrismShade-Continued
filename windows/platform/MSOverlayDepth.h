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

// A fresh diagnostic candidate is never promoted to validated scene depth.
inline OverlayDepthStatus overlay_depth_status(bool window_capture, bool preview, bool fresh_candidate)
{
   if (preview) return OverlayDepthStatus::preview;
   if (window_capture || !fresh_candidate) return OverlayDepthStatus::none;
   return OverlayDepthStatus::candidate;
}

}
