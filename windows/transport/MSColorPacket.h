#pragma once

#include "MSWindowsFrame.h"

#include <algorithm>

namespace prismshade::windows {

struct ColorFrame {
   Frame frame{};
   std::uint64_t capturedMilliseconds = 0;
   // Bridge client colour only: the depth ring handle published beside the
   // colour slot, same slot index = same client frame.
   std::uint64_t pairedDepthHandle = 0;
   // Scene viewport that belongs to this colour frame (left, top, right,
   // bottom in depth-target pixels); zero means full target.
   std::uint64_t sceneRect[4] = {0, 0, 0, 0};
};

using ColorPacket = std::array<std::uint8_t, PacketSize + 8>;

inline ColorPacket encode_color(const ColorFrame &color)
{
   ColorPacket packet{};
   const Packet metadata = encode(color.frame);
   std::copy(metadata.begin(), metadata.end(), packet.begin());
   for (std::size_t i = 0; i < 8; ++i)
      packet[PacketSize + i] = static_cast<std::uint8_t>(color.capturedMilliseconds >> (i * 8));
   return packet;
}

inline bool decode_color(const ColorPacket &packet, ColorFrame &color)
{
   ColorFrame candidate{};
   if (decode(packet.data(), PacketSize, candidate.frame) != Error::None) return false;
   const bool colorOnly = (candidate.frame.flags & ColorValid) != 0
      && (candidate.frame.flags & DepthValid) == 0;
   if (!colorOnly) return false;
   for (std::size_t i = 0; i < 8; ++i)
      candidate.capturedMilliseconds |= static_cast<std::uint64_t>(packet[PacketSize + i]) << (i * 8);
   color = candidate;
   return true;
}

inline bool color_fresh(const ColorFrame &color, std::uint64_t now, std::uint64_t maximumAge)
{
   return now >= color.capturedMilliseconds && now - color.capturedMilliseconds <= maximumAge;
}

}
