#include "MSWindowsFrame.h"

namespace prismshade::windows {

static constexpr std::uint32_t Magic = 0x46575350U;
static constexpr std::uint32_t Version = 1;
static constexpr std::uint32_t KnownFlags = ColorValid | DepthValid | ViewportValid
   | ReversedZKnown | ReversedZ | DepthResolved | KeyedMutex;

static void write(Packet &packet, std::size_t offset, std::uint64_t value, std::size_t count)
{
   for (std::size_t i = 0; i < count; ++i) {
      packet[offset + i] = static_cast<std::uint8_t>(value >> (i * 8));
   }
}

static std::uint64_t read(const std::uint8_t *bytes, std::size_t offset, std::size_t count)
{
   std::uint64_t value = 0;
   for (std::size_t i = 0; i < count; ++i) {
      value |= static_cast<std::uint64_t>(bytes[offset + i]) << (i * 8);
   }
   return value;
}

Packet encode(const Frame &frame)
{
   Packet packet{};
   const std::uint32_t header[] = {Magic, Version, static_cast<std::uint32_t>(PacketSize), frame.flags};
   const std::uint64_t resources[] = {frame.session, frame.index, frame.generation,
      frame.adapter, frame.colorHandle, frame.depthHandle};
   const std::uint32_t dimensions[] = {frame.colorWidth, frame.colorHeight,
      frame.depthWidth, frame.depthHeight, static_cast<std::uint32_t>(frame.colorFormat),
      static_cast<std::uint32_t>(frame.depthFormat), frame.depthSamples, frame.viewportX,
      frame.viewportY, frame.viewportWidth, frame.viewportHeight};

   for (std::size_t i = 0; i < 4; ++i) write(packet, i * 4, header[i], 4);
   for (std::size_t i = 0; i < 6; ++i) write(packet, 16 + i * 8, resources[i], 8);
   for (std::size_t i = 0; i < 11; ++i) write(packet, 64 + i * 4, dimensions[i], 4);
   write(packet, 108, frame.acquireKey, 8);
   write(packet, 116, frame.releaseKey, 8);
   return packet;
}

Error decode(const std::uint8_t *bytes, std::size_t size, Frame &frame)
{
   const bool complete = bytes != nullptr && size == PacketSize;
   if (!complete) return Error::Size;
   if (read(bytes, 0, 4) != Magic) return Error::Magic;
   if (read(bytes, 4, 4) != Version) return Error::Version;
   if (read(bytes, 8, 4) != PacketSize) return Error::Size;
   if (read(bytes, 124, 4) != 0) return Error::Reserved;

   Frame candidate{};
   candidate.flags = static_cast<std::uint32_t>(read(bytes, 12, 4));
   std::uint64_t *resources[] = {&candidate.session, &candidate.index, &candidate.generation,
      &candidate.adapter, &candidate.colorHandle, &candidate.depthHandle};
   std::uint32_t *dimensions[] = {&candidate.colorWidth, &candidate.colorHeight,
      &candidate.depthWidth, &candidate.depthHeight};
   std::uint32_t *viewport[] = {&candidate.viewportX, &candidate.viewportY,
      &candidate.viewportWidth, &candidate.viewportHeight};
   for (std::size_t i = 0; i < 6; ++i) *resources[i] = read(bytes, 16 + i * 8, 8);
   for (std::size_t i = 0; i < 4; ++i) *dimensions[i] = static_cast<std::uint32_t>(read(bytes, 64 + i * 4, 4));
   candidate.colorFormat = static_cast<TextureFormat>(read(bytes, 80, 4));
   candidate.depthFormat = static_cast<TextureFormat>(read(bytes, 84, 4));
   candidate.depthSamples = static_cast<std::uint32_t>(read(bytes, 88, 4));
   for (std::size_t i = 0; i < 4; ++i) *viewport[i] = static_cast<std::uint32_t>(read(bytes, 92 + i * 4, 4));
   candidate.acquireKey = read(bytes, 108, 8);
   candidate.releaseKey = read(bytes, 116, 8);

   const Error error = validate(candidate);
   if (error == Error::None) frame = candidate;
   return error;
}

static bool dimensions_valid(std::uint32_t width, std::uint32_t height)
{
   return width > 0 && height > 0 && width <= 16384 && height <= 16384;
}

Error validate(const Frame &frame)
{
   if ((frame.flags & ~KnownFlags) != 0) return Error::Flags;
   if (frame.session == 0 || frame.generation == 0) return Error::Identity;

   const bool color = (frame.flags & ColorValid) != 0;
   const bool depth = (frame.flags & DepthValid) != 0;
   const bool viewport = (frame.flags & ViewportValid) != 0;
   const bool colorFormat = frame.colorFormat >= TextureFormat::Rgba8
      && frame.colorFormat <= TextureFormat::Rgba16Float;
   const bool colorMetadata = frame.colorHandle != 0
      && dimensions_valid(frame.colorWidth, frame.colorHeight) && colorFormat;
   const bool emptyColor = frame.colorHandle == 0 && frame.colorWidth == 0
      && frame.colorHeight == 0 && frame.colorFormat == TextureFormat::Unknown;
   if (color ? !colorMetadata : !emptyColor) return Error::Color;

   const bool samples = frame.depthSamples == 1 || frame.depthSamples == 2
      || frame.depthSamples == 4 || frame.depthSamples == 8;
   const bool directionKnown = (frame.flags & ReversedZKnown) != 0;
   const bool resolved = (frame.flags & DepthResolved) != 0;
   const bool depthMetadata = color && frame.depthHandle != 0
      && frame.depthHandle != frame.colorHandle
      && dimensions_valid(frame.depthWidth, frame.depthHeight)
      && frame.depthFormat == TextureFormat::R32Float && samples && directionKnown
      && (frame.depthSamples == 1 || resolved);
   const bool emptyDepth = frame.depthHandle == 0 && frame.depthWidth == 0
      && frame.depthHeight == 0 && frame.depthFormat == TextureFormat::Unknown
      && frame.depthSamples == 0
      && (frame.flags & (ReversedZKnown | ReversedZ | DepthResolved)) == 0;
   if (depth ? !depthMetadata : !emptyDepth) return Error::Depth;

   const bool viewportFits = frame.viewportX <= frame.colorWidth
      && frame.viewportY <= frame.colorHeight
      && frame.viewportWidth <= frame.colorWidth - frame.viewportX
      && frame.viewportHeight <= frame.colorHeight - frame.viewportY;
   const bool viewportMetadata = color && viewport && frame.viewportWidth > 0
      && frame.viewportHeight > 0 && viewportFits;
   const bool emptyViewport = !viewport && frame.viewportX == 0 && frame.viewportY == 0
      && frame.viewportWidth == 0 && frame.viewportHeight == 0;
   if (color ? !viewportMetadata : !emptyViewport) return Error::Viewport;

   const bool ownership = (frame.flags & KeyedMutex) != 0;
   const bool synchronized = ownership
      && (frame.acquireKey != frame.releaseKey || frame.acquireKey == 0);
   const bool emptySynchronization = !ownership && frame.acquireKey == 0 && frame.releaseKey == 0;
   if (color ? !synchronized : !emptySynchronization) return Error::Synchronization;
   return Error::None;
}

const char *error_message(Error error)
{
   switch (error) {
      case Error::None: return "frame metadata accepted";
      case Error::Size: return "incomplete or incorrectly sized frame packet";
      case Error::Magic: return "foreign frame packet";
      case Error::Version: return "unsupported frame protocol version";
      case Error::Reserved: return "nonzero reserved frame data";
      case Error::Flags: return "unsupported frame flags";
      case Error::Identity: return "missing session or resource generation";
      case Error::Color: return "invalid color resource metadata";
      case Error::Depth: return "invalid depth resource or unknown depth direction";
      case Error::Viewport: return "invalid color viewport";
      case Error::Synchronization: return "missing resource ownership synchronization";
      case Error::Stale: return "duplicate or out-of-order frame";
      case Error::Generation: return "resource change without a new generation";
      case Error::Session: return "session change requires reconnect";
   }
   return "unknown frame rejection";
}

static bool same_resources(Frame first, Frame second)
{
   first.index = second.index = 0;
   first.session = second.session = 0;
   first.generation = second.generation = 0;
   return encode(first) == encode(second);
}

Error Receiver::accept_packet(const std::uint8_t *bytes, std::size_t size, std::uint64_t receivedMilliseconds)
{
   usable_ = false;
   Frame candidate{};
   const Error error = decode(bytes, size, candidate);
   return error == Error::None ? accept(candidate, receivedMilliseconds) : error;
}

Error Receiver::accept(const Frame &frame, std::uint64_t receivedMilliseconds)
{
   usable_ = false;
   const Error error = validate(frame);
   if (error != Error::None) return error;

   if (received_) {
      if (frame.session != latest_.session) return Error::Session;
      if (frame.index <= latest_.index) return Error::Stale;
      if (frame.generation < latest_.generation) return Error::Generation;
      const bool changedWithoutGeneration = frame.generation == latest_.generation
         && !same_resources(frame, latest_);
      if (changedWithoutGeneration) return Error::Generation;
   }

   latest_ = frame;
   receivedMilliseconds_ = receivedMilliseconds;
   received_ = true;
   usable_ = (frame.flags & ColorValid) != 0;
   return Error::None;
}

bool Receiver::fresh(std::uint64_t nowMilliseconds, std::uint64_t maximumAgeMilliseconds) const
{
   const bool clockValid = nowMilliseconds >= receivedMilliseconds_;
   return usable_ && clockValid && nowMilliseconds - receivedMilliseconds_ <= maximumAgeMilliseconds;
}

void Receiver::reset()
{
   latest_ = {};
   receivedMilliseconds_ = 0;
   received_ = false;
   usable_ = false;
}

}
