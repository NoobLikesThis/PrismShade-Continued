#pragma once

#include <array>
#include <cstddef>
#include <cstdint>

namespace prismshade::windows {

constexpr std::size_t PacketSize = 128;
using Packet = std::array<std::uint8_t, PacketSize>;

enum Flag : std::uint32_t {
   ColorValid = 1U << 0,
   DepthValid = 1U << 1,
   ViewportValid = 1U << 2,
   ReversedZKnown = 1U << 3,
   ReversedZ = 1U << 4,
   DepthResolved = 1U << 5,
   KeyedMutex = 1U << 6,
};

enum class TextureFormat : std::uint32_t {
   Unknown = 0,
   Rgba8 = 1,
   Bgra8 = 2,
   Rgb10a2 = 3,
   Rgba16Float = 4,
   R32Float = 5,
};

struct Frame {
   std::uint32_t flags = 0;
   std::uint64_t session = 0;
   std::uint64_t index = 0;
   std::uint64_t generation = 0;
   std::uint64_t adapter = 0;
   std::uint64_t colorHandle = 0;
   std::uint64_t depthHandle = 0;
   std::uint32_t colorWidth = 0;
   std::uint32_t colorHeight = 0;
   std::uint32_t depthWidth = 0;
   std::uint32_t depthHeight = 0;
   TextureFormat colorFormat = TextureFormat::Unknown;
   TextureFormat depthFormat = TextureFormat::Unknown;
   std::uint32_t depthSamples = 0;
   std::uint32_t viewportX = 0;
   std::uint32_t viewportY = 0;
   std::uint32_t viewportWidth = 0;
   std::uint32_t viewportHeight = 0;
   std::uint64_t acquireKey = 0;
   std::uint64_t releaseKey = 0;
};

enum class Error {
   None, Size, Magic, Version, Reserved, Flags, Identity, Color, Depth,
   Viewport, Synchronization, Stale, Generation, Session,
};

// Encodes metadata only. Validate before publishing; decoding validates before assignment.
Packet encode(const Frame &frame);
Error decode(const std::uint8_t *bytes, std::size_t size, Frame &frame);
Error validate(const Frame &frame);
const char *error_message(Error error);

class Receiver {
public:
   Error accept_packet(const std::uint8_t *bytes, std::size_t size, std::uint64_t receivedMilliseconds);
   Error accept(const Frame &frame, std::uint64_t receivedMilliseconds);
   bool fresh(std::uint64_t nowMilliseconds, std::uint64_t maximumAgeMilliseconds) const;
   void reset();
   const Frame &frame() const { return latest_; }

private:
   Frame latest_{};
   std::uint64_t receivedMilliseconds_ = 0;
   bool received_ = false;
   bool usable_ = false;
};

}
