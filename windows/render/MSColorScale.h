#pragma once

#include <cstdint>

// Resampling for the offline renderer.
//
// A take is re-rendered at the size a person asks for, which means the same two
// jobs the overlay's scaler does on the GPU, done once per frame on the CPU:
//
//   - growing: bilinear taps, then the unsharp the shader runs, so a render looks
//     like what the overlay presented rather than a plain stretch;
//   - shrinking: an area average over the source pixels each target pixel covers.
//     One bilinear tap on a shrinking image is how a supersample turns into
//     aliasing, and the renderer exists to be better than that.
namespace prismshade::windows::colorscale {

// BGRA rows, top down, both packed at width * 4.
void resize(const std::uint8_t *source, std::uint32_t sourceWidth, std::uint32_t sourceHeight,
   std::uint8_t *target, std::uint32_t targetWidth, std::uint32_t targetHeight);

} // namespace prismshade::windows::colorscale
