#pragma once

#include <array>
#include <cstddef>
#include <cstdint>

namespace prismshade::windows {

enum class DepthReason : std::uint32_t {
   Candidate = 0, NoCandidate = 1, Multisample = 2, UnsupportedFormat = 3,
   ReadbackPending = 4, ReadbackFailed = 5, Stopped = 6,
};

struct DepthHeader {
   DepthReason reason = DepthReason::NoCandidate;
   std::uint32_t process = 0;
   std::uint32_t width = 0;
   std::uint32_t height = 0;
   std::uint32_t samples = 0;
   std::uint64_t frame = 0;
   std::uint64_t capturedMilliseconds = 0;
   std::uint64_t drawVertices = 0;
};

constexpr std::size_t DepthHeaderSize = 64;
using DepthPacket = std::array<std::uint8_t, DepthHeaderSize>;
DepthPacket encode_depth(const DepthHeader &header);
bool decode_depth(const DepthPacket &packet, DepthHeader &header);
std::uint32_t depth_payload_bytes(const DepthHeader &header);
const char *depth_reason(DepthReason reason);
bool scene_dimensions_match(std::uint32_t depthWidth, std::uint32_t depthHeight,
   std::uint32_t colorWidth, std::uint32_t colorHeight);
std::uint8_t depth_to_gray(float depth, bool invert);

}
