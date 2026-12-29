#include "MSWindowsFrame.h"

#include <cstdio>
#include <cstdlib>
#include <limits>

using namespace prismshade::windows;

static void require(bool condition, const char *message)
{
   if (!condition) {
      std::fprintf(stderr, "Windows contract failed: %s\n", message);
      std::exit(1);
   }
}

static Frame frame()
{
   Frame value{};
   value.flags = ColorValid | DepthValid | ViewportValid | ReversedZKnown | ReversedZ | KeyedMutex;
   value.session = 7;
   value.index = 10;
   value.generation = 1;
   value.adapter = 42;
   value.colorHandle = 100;
   value.depthHandle = 200;
   value.colorWidth = 1920;
   value.colorHeight = 1080;
   value.depthWidth = 960;
   value.depthHeight = 540;
   value.colorFormat = TextureFormat::Rgba8;
   value.depthFormat = TextureFormat::R32Float;
   value.depthSamples = 1;
   value.viewportWidth = 1920;
   value.viewportHeight = 1080;
   value.acquireKey = 1;
   value.releaseKey = 0;
   return value;
}

int main()
{
   const Frame good = frame();
   Packet packet = encode(good);
   Frame decoded{};
   require(decode(packet.data(), packet.size(), decoded) == Error::None, "valid frame decoded");
   require(encode(decoded) == packet, "all metadata survived round trip");
   require(packet[0] == 'P' && packet[1] == 'S' && packet[2] == 'W' && packet[3] == 'F',
      "wire magic is stable");
   require(packet[16] == 7 && packet[17] == 0, "wire is little endian");

   const Frame sentinel = decoded;
   packet[4] = 2;
   require(decode(packet.data(), packet.size(), decoded) == Error::Version, "future version rejected");
   require(encode(decoded) == encode(sentinel), "bad packet leaves destination unchanged");
   packet = encode(good);
   packet[0] = 0;
   require(decode(packet.data(), packet.size(), decoded) == Error::Magic, "foreign packet rejected");
   packet = encode(good);
   packet[124] = 1;
   require(decode(packet.data(), packet.size(), decoded) == Error::Reserved, "reserved bits rejected");
   require(decode(nullptr, PacketSize, decoded) == Error::Size, "null input rejected");
   require(decode(packet.data(), PacketSize - 1, decoded) == Error::Size, "partial packet rejected");
   require(decode(packet.data(), PacketSize + 1, decoded) == Error::Size, "oversized packet rejected");

   Frame bad = good;
   bad.flags |= 0x80000000U;
   require(validate(bad) == Error::Flags, "unknown flags rejected");
   bad = good;
   bad.flags &= ~ReversedZKnown;
   require(validate(bad) == Error::Depth, "unknown depth direction rejected");
   bad = good;
   bad.depthSamples = 4;
   require(validate(bad) == Error::Depth, "unresolved MSAA depth rejected");
   bad.flags |= DepthResolved;
   require(validate(bad) == Error::None, "explicit resolved MSAA depth accepted");
   bad = good;
   bad.depthHandle = 0;
   require(validate(bad) == Error::Depth, "missing depth handle rejected");
   bad = good;
   bad.depthFormat = TextureFormat::Rgba8;
   require(validate(bad) == Error::Depth, "color texture cannot masquerade as depth");
   bad = good;
   bad.colorWidth = 16385;
   require(validate(bad) == Error::Color, "unbounded texture rejected");
   bad = good;
   bad.viewportX = std::numeric_limits<std::uint32_t>::max();
   require(validate(bad) == Error::Viewport, "overflowing viewport rejected");
   bad = good;
   bad.viewportWidth++;
   require(validate(bad) == Error::Viewport, "viewport outside color rejected");
   bad = good;
   bad.flags &= ~KeyedMutex;
   require(validate(bad) == Error::Synchronization, "unsynchronized resources rejected");
   bad = good;
   bad.releaseKey = bad.acquireKey;
   require(validate(bad) == Error::Synchronization, "ambiguous ownership keys rejected");

   Frame unavailable{};
   unavailable.session = good.session;
   unavailable.index = good.index + 1;
   unavailable.generation = good.generation + 1;
   require(validate(unavailable) == Error::None, "explicit unavailable frame accepted");

   Receiver receiver;
   require(receiver.accept(good, 1000) == Error::None, "first frame accepted");
   require(receiver.fresh(1100, 200), "current resource lease usable");
   require(!receiver.fresh(1201, 200), "stale frame unusable");
   require(!receiver.fresh(999, 200), "clock reversal unusable");
   require(receiver.accept(good, 1100) == Error::Stale, "duplicate rejected");
   require(!receiver.fresh(1100, 200), "bad packet invalidates lease");
   Frame next = good;
   next.index++;
   next.colorWidth /= 2;
   next.viewportWidth /= 2;
   require(receiver.accept(next, 1100) == Error::Generation, "resize requires resource generation");
   next.generation++;
   require(receiver.accept(next, 1100) == Error::None, "new generation accepted after resize");
   Frame old = good;
   old.index = next.index + 1;
   require(receiver.accept(old, 1200) == Error::Generation, "old generation rejected");
   require(receiver.accept(unavailable, 1300) == Error::Stale, "old frame still rejected");
   unavailable.index = next.index + 1;
   unavailable.generation = next.generation + 1;
   require(receiver.accept(unavailable, 1300) == Error::None, "depth loss published");
   require(!receiver.fresh(1300, 200), "no resource remains usable after depth loss");
   receiver.reset();
   next.session++;
   next.index = 0;
   next.generation = 1;
   require(receiver.accept(next, 1400) == Error::None, "reconnect starts a new session");
   old = next;
   old.session++;
   old.index++;
   require(receiver.accept(old, 1500) == Error::Session, "session change requires reconnect");

   receiver.reset();
   require(receiver.accept_packet(encode(good).data(), PacketSize, 2000) == Error::None,
      "complete wire packet accepted");
   packet = encode(good);
   packet[4] = 2;
   require(receiver.accept_packet(packet.data(), packet.size(), 2001) == Error::Version,
      "bad wire packet rejected by receiver");
   require(!receiver.fresh(2001, 200), "malformed wire packet invalidates current lease");

   Frame colorOnly = good;
   colorOnly.flags = ColorValid | ViewportValid | KeyedMutex;
   colorOnly.depthHandle = 0;
   colorOnly.depthWidth = colorOnly.depthHeight = colorOnly.depthSamples = 0;
   colorOnly.depthFormat = TextureFormat::Unknown;
   require(validate(colorOnly) == Error::None, "color remains available without depth");
   Frame forwardDepth = good;
   forwardDepth.flags &= ~ReversedZ;
   require(validate(forwardDepth) == Error::None, "known forward depth accepted");

   Frame wide = good;
   wide.session = 0xfedcba9876543210ULL;
   wide.index = 0x123456789abcdef0ULL;
   packet = encode(wide);
   require(decode(packet.data(), packet.size(), decoded) == Error::None
      && decoded.session == wide.session && decoded.index == wide.index,
      "64-bit identifiers preserve their high bits");

   std::puts("Windows frame contract verified: round trip, malformed input, depth, ownership, resize, stale frames, reconnect");
   return 0;
}
