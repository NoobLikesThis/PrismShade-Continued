#include "MSDepthPacket.h"

#include <algorithm>
#include <cmath>

namespace prismshade::windows {

static void put(DepthPacket &packet, std::size_t offset, std::uint64_t value, std::size_t count)
{
   for (std::size_t i = 0; i < count; ++i) packet[offset + i] = static_cast<std::uint8_t>(value >> (8 * i));
}

static std::uint64_t get(const DepthPacket &packet, std::size_t offset, std::size_t count)
{
   std::uint64_t value = 0;
   for (std::size_t i = 0; i < count; ++i) value |= static_cast<std::uint64_t>(packet[offset + i]) << (8 * i);
   return value;
}

DepthPacket encode_depth(const DepthHeader &header)
{
   DepthPacket packet{};
   const std::uint32_t words[] = {0x50445350U, 1, static_cast<std::uint32_t>(DepthHeaderSize),
      static_cast<std::uint32_t>(header.reason), header.process, header.width, header.height, header.samples};
   for (std::size_t i = 0; i < 8; ++i) put(packet, i * 4, words[i], 4);
   put(packet, 32, header.frame, 8);
   put(packet, 40, header.capturedMilliseconds, 8);
   put(packet, 48, header.drawVertices, 8);
   put(packet, 56, header.colorHandle, 8);
   put(packet, 64, header.colorAdapter, 8);
   put(packet, 72, header.colorFrame, 8);
   put(packet, 80, header.colorWidth, 4);
   put(packet, 84, header.colorHeight, 4);
   put(packet, 88, header.colorFormat, 4);
   put(packet, 92, 0, 4);
   return packet;
}

std::uint32_t depth_payload_bytes(const DepthHeader &header)
{
   const bool dimensions = header.width > 0 && header.height > 0
      && header.width <= 4096 && header.height <= 4096;
   const bool readable = (header.reason == DepthReason::Candidate
      || header.reason == DepthReason::DepthBytes) && header.samples == 1 && dimensions;
   return readable ? header.width * header.height * 4U : 0;
}

bool decode_depth(const DepthPacket &packet, DepthHeader &header)
{
   const bool identity = get(packet, 0, 4) == 0x50445350U && get(packet, 4, 4) == 1
      && get(packet, 8, 4) == DepthHeaderSize && get(packet, 92, 4) == 0;
   if (!identity) return false;
   DepthHeader candidate{};
   candidate.reason = static_cast<DepthReason>(get(packet, 12, 4));
   candidate.process = static_cast<std::uint32_t>(get(packet, 16, 4));
   candidate.width = static_cast<std::uint32_t>(get(packet, 20, 4));
   candidate.height = static_cast<std::uint32_t>(get(packet, 24, 4));
   candidate.samples = static_cast<std::uint32_t>(get(packet, 28, 4));
   candidate.frame = get(packet, 32, 8);
   candidate.capturedMilliseconds = get(packet, 40, 8);
   candidate.drawVertices = get(packet, 48, 8);
   candidate.colorHandle = get(packet, 56, 8);
   candidate.colorAdapter = get(packet, 64, 8);
   candidate.colorFrame = get(packet, 72, 8);
   candidate.colorWidth = static_cast<std::uint32_t>(get(packet, 80, 4));
   candidate.colorHeight = static_cast<std::uint32_t>(get(packet, 84, 4));
   candidate.colorFormat = static_cast<std::uint32_t>(get(packet, 88, 4));
   const bool knownReason = candidate.reason <= DepthReason::Stopped
      || candidate.reason == DepthReason::SharedDepth
      || candidate.reason == DepthReason::DepthBytes;
   const bool readable = candidate.reason != DepthReason::Candidate || depth_payload_bytes(candidate) != 0;
   const bool dimensions = candidate.width <= 4096 && candidate.height <= 4096;
   if (!knownReason || !readable || !dimensions || candidate.process == 0) return false;
   header = candidate;
   return true;
}

const char *depth_reason(DepthReason reason)
{
   switch (reason) {
      case DepthReason::Candidate: return "Candidate depth (scene ownership unverified)";
      case DepthReason::NoCandidate: return "No depth candidate in observed draws";
      case DepthReason::Multisample: return "MSAA depth requires a validated resolve";
      case DepthReason::UnsupportedFormat: return "Depth format or dimensions unsupported";
      case DepthReason::ReadbackPending: return "GPU readback pending";
      case DepthReason::ReadbackFailed: return "Depth readback failed";
      case DepthReason::Stopped: return "Capture stopped";
      case DepthReason::SharedDepth: return "Scene depth available";
      case DepthReason::DepthBytes: return "Depth bytes read back on the client";
   }
   return "Unknown depth status";
}

bool scene_dimensions_match(std::uint32_t depthWidth, std::uint32_t depthHeight,
   std::uint32_t colorWidth, std::uint32_t colorHeight)
{
   const bool bounded = depthWidth > 0 && depthHeight > 0 && colorWidth > 0 && colorHeight > 0
      && depthWidth <= 16384 && depthHeight <= 16384 && colorWidth <= 16384 && colorHeight <= 16384;
   if (!bounded) return false;
   const bool scale = depthWidth >= colorWidth / 4 && depthHeight >= colorHeight / 4
      && depthWidth <= colorWidth * 2 && depthHeight <= colorHeight * 2;
   const std::uint64_t first = static_cast<std::uint64_t>(depthWidth) * colorHeight;
   const std::uint64_t second = static_cast<std::uint64_t>(depthHeight) * colorWidth;
   const std::uint64_t delta = first > second ? first - second : second - first;
   return scale && delta * 100 <= std::max(first, second) * 2;
}

std::uint8_t depth_to_gray(float depth, bool invert)
{
   if (!std::isfinite(depth)) return 0;
   const float raw = std::clamp(depth, 0.0F, 1.0F);
   const float displayed = invert ? 1.0F - raw : raw;
   return static_cast<std::uint8_t>(displayed * 255.0F + 0.5F);
}

}
