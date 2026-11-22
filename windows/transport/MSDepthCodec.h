#pragma once

#include <cstddef>
#include <cstdint>

// The depth codec recordings use. Ported from the macOS capture
// (engine/capture/MSCaptureFormat.cpp) because it is the reason a take is 60 MB
// instead of 4 GB:
//
//   1. drop the lowest five bits of the float's mantissa - the header there
//      explains why five: normals recovered from neighbouring pixels need about
//      0.05% resolution and the remaining 2^-18 is 0.0004%;
//   2. predict each pixel with the median edge detector, so residuals are near
//      zero on smooth surfaces and only large on real edges;
//   3. zigzag the residuals and split them into byte planes, low byte first, so
//      the high planes are almost constant;
//   4. pack each plane with the OS compressor, or store it when packing makes it
//      bigger.
//
// Only recordings use this. The live depth path keeps the client's surface
// untouched: quantising there would round the depth the effects sample.
namespace prismshade::windows::depthcodec {

constexpr std::uint32_t kDroppedBits = 5;
constexpr std::uint32_t kPlanes = 4;

// The depth as a recording keeps it. Encoding and decoding a value returns this.
float quantise(float depth);

// The most bytes encode can write for a depth of this size.
std::size_t bound(std::uint32_t width, std::uint32_t height);

// Writes the depth as predicted, zigzagged residuals in byte planes, each plane
// packed or stored. Returns the byte count, or 0 when the size is empty or the
// buffer is below the bound.
std::size_t encode(const float *depth, std::uint32_t width, std::uint32_t height, std::uint8_t *out,
   std::size_t capacity);

// Returns true and the quantised depth, or false for a stream encode did not
// write for this size.
bool decode(const std::uint8_t *encoded, std::size_t size, std::uint32_t width, std::uint32_t height,
   float *out);

} // namespace prismshade::windows::depthcodec
