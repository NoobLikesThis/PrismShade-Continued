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
   std::cout << "GPU color packet freshness and ownership controls passed\n";
}
