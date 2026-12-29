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
   waiting_scene = 5,      // Roblox is showing UI/loading/2D, no depth yet
   host_unavailable = 6,   // no shared depth surface arrived from the host
   shared_rejected = 7,    // overlay could not open the shared depth texture
   unsupported_format = 8, // depth format / MSAA resolve unsupported
   stale = 9,              // depth source stopped or stopped refreshing
   target_missing = 10,    // Roblox window not found or minimized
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

// Detailed overlay-side status used by the live menu so "No depth" tells the
// person which failure it is instead of one generic message. Pure function,
// covered by the menu-model tests.
inline OverlayDepthStatus overlay_depth_detail(bool preview, bool target_ready,
   bool fresh_candidate, bool validated, bool shared_live, bool shared_rejected,
   bool unsupported_format, bool stopped, bool waiting_scene, bool host_grace_elapsed)
{
   if (preview) return OverlayDepthStatus::preview;
   if (!target_ready) return OverlayDepthStatus::target_missing;
   if (shared_live) {
      if (fresh_candidate) return OverlayDepthStatus::validated;
      return OverlayDepthStatus::stale;
   }
   if (shared_rejected) return OverlayDepthStatus::shared_rejected;
   if (unsupported_format) return OverlayDepthStatus::unsupported_format;
   if (stopped) return OverlayDepthStatus::stale;
   if (waiting_scene) return OverlayDepthStatus::waiting_scene;
   if (fresh_candidate && validated) return OverlayDepthStatus::validated;
   if (fresh_candidate) return OverlayDepthStatus::candidate;
   if (host_grace_elapsed) return OverlayDepthStatus::host_unavailable;
   return OverlayDepthStatus::waiting_scene;
}

}
