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
// Window capture streams synthesised depth from the external host, so the path
// no longer decides whether depth exists; freshness does.
inline OverlayDepthStatus overlay_depth_status(bool window_capture, bool preview, bool fresh_candidate)
{
   (void)window_capture;
   if (preview) return OverlayDepthStatus::preview;
   if (!fresh_candidate) return OverlayDepthStatus::none;
   return OverlayDepthStatus::candidate;
}

}
