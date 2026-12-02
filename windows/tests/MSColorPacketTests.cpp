#include "../overlay/MSOverlayFeed.h"
#include "../transport/MSColorPacket.h"

#include <cstdlib>
#include <iostream>

using namespace prismshade::windows;

static void require(bool value, const char *message)
{
   if (!value) {
      std::cerr << message << "\n";
      std::exit(1);
   }
}

int main()
{
   ColorFrame frame{};
   frame.frame.flags = ColorValid | ViewportValid | KeyedMutex;
   frame.frame.session = 12;
   frame.frame.index = 34;
   frame.frame.generation = 2;
   frame.frame.adapter = 56;
   frame.frame.colorHandle = 78;
   frame.frame.colorWidth = frame.frame.viewportWidth = 640;
   frame.frame.colorHeight = frame.frame.viewportHeight = 360;
   frame.frame.colorFormat = TextureFormat::Bgra8;
   frame.frame.acquireKey = 1;
   frame.capturedMilliseconds = 1000;
   auto packet = encode_color(frame);
   ColorFrame decoded{};
   require(decode_color(packet, decoded), "Valid GPU color packet rejected");
   require(decoded.capturedMilliseconds == 1000 && decoded.frame.colorHandle == 78,
      "GPU color identity changed in transit");
   require(color_fresh(decoded, 1500, 1000), "Current GPU color rejected");
   require(!color_fresh(decoded, 2001, 1000), "Stale GPU color accepted");
   require(!color_fresh(decoded, 999, 1000), "Future GPU color accepted");
   packet[124] = 1;
   require(!decode_color(packet, decoded), "Reserved data accepted");
   frame.frame.flags = 0;
   require(!decode_color(encode_color(frame), decoded), "Missing GPU color accepted");
   // The client's bridge block: five words beside the depth handoff.
   const std::uint64_t words[5] = {0x1234, 1920, 1080, 9, DXGI_FORMAT_B8G8R8A8_UNORM};
   ColorFrame bridged{};
   require(bridge_color_frame(words, 44, 2000, bridged), "Bridge colour rejected");
   require(bridged.frame.colorHandle == 0x1234 && bridged.frame.colorWidth == 1920
      && bridged.frame.colorHeight == 1080 && bridged.frame.index == 9,
      "Bridge colour identity changed");
   require(bridged.frame.session == 44 && bridged.frame.generation == 1
      && bridged.frame.acquireKey == 0 && bridged.frame.releaseKey == 0,
      "Bridge colour ownership was not published");
   require(validate(bridged.frame) == Error::None, "Bridge colour is not a valid frame");
   std::uint64_t bad[5] = {0, 1920, 1080, 9, DXGI_FORMAT_B8G8R8A8_UNORM};
   require(!bridge_color_frame(bad, 44, 2000, bridged), "Bridge colour without a handle accepted");
   bad[0] = 1;
   bad[4] = DXGI_FORMAT_R16G16B16A16_FLOAT;
   require(!bridge_color_frame(bad, 44, 2000, bridged), "Bridge colour with an unsupported format accepted");
   bad[4] = DXGI_FORMAT_R10G10B10A2_UNORM;
   require(bridge_color_frame(bad, 44, 2000, bridged), "10-bit bridge colour rejected");
   require(bridged.frame.colorFormat == TextureFormat::Rgb10a2, "10-bit bridge format lost");
   std::cout << "GPU color packet freshness and ownership controls passed\n";
}
