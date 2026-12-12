#pragma once

// Publishes the game's own depth surface as a shared GPU texture.
//
// The depth-stencil the client renders into lives inside its device and cannot
// be reached from another process by any documented API.  What can cross a
// process boundary is a shared texture: this copies the bound depth surface
// into one, hands out its handle once, and from then on the copy costs a
// GPU-to-GPU blit per frame instead of an 8 MB CPU readback.
//
// The consumer (our overlay) opens the handle on its own device and validates
// what it got with a shader readback before any effect samples it.

#include "../platform/MSWin32.h"

#include <d3d11.h>
#include <cstdint>

namespace prismshade::windows {

// Copies `depth` into the shared surface, creating it the first time and again
// when the game resizes or changes format.  The shared surface is at least
// targetWidth x targetHeight - the drawable - with the scene at the top-left:
// a consumer samples depth with the colour frame's UVs, so a scene-sized
// surface would be stretched over the whole frame and everything would shift.
// Returns true when a handle was published this frame.  Safe to call every
// frame from the Present detour: on a failure it returns false and the
// previous record stays untouched.
bool shared_depth_publish(ID3D11Device *device, ID3D11DeviceContext *context,
   ID3D11Texture2D *depth, std::uint64_t frame,
   std::uint32_t targetWidth = 0, std::uint32_t targetHeight = 0);

// Drops the shared surface and the published record (device going away).
void shared_depth_release();

// The surface named by the last successful publish, for a caller that has to
// publish a diagnostic record when it has no candidate of its own.  False until
// the first publish.
bool shared_depth_last(std::uint64_t &handleOut, std::uint32_t &width,
   std::uint32_t &height, std::uint32_t &format);

}
