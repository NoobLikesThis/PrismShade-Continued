#include "MSDepthPacket.h"

#include <cstdio>
#include <cstdlib>
#include <limits>

using namespace prismshade::windows;

static void require(bool condition, const char *message)
{
   if (!condition) {
      std::fprintf(stderr, "Depth packet control failed: %s\n", message);
      std::exit(1);
   }
}

int main()
{
   DepthHeader header{};
   header.reason = DepthReason::Candidate;
   header.process = 123;
   header.frame = 42;
   header.capturedMilliseconds = 1000;
   header.width = 640;
   header.height = 360;
   header.samples = 1;
   header.drawVertices = 600;
   const DepthPacket wire = encode_depth(header);
   DepthHeader decoded{};
   require(decode_depth(wire, decoded), "valid metadata decodes");
   require(encode_depth(decoded) == wire, "full metadata round trip");
   require(depth_payload_bytes(decoded) == 640U * 360U * 4U, "bounded float payload size");
   DepthPacket bad = wire;
   bad[0] = 0;
   require(!decode_depth(bad, decoded), "bad magic rejected");
   bad = wire;
   bad[4] = 2;
   require(!decode_depth(bad, decoded), "future version rejected");
   bad = wire;
   bad[60] = 1;
   require(!decode_depth(bad, decoded), "reserved data rejected");
   header.width = std::numeric_limits<std::uint32_t>::max();
   require(!decode_depth(encode_depth(header), decoded), "overflowing dimensions rejected");
   header.width = 640;
   header.samples = 4;
   require(!decode_depth(encode_depth(header), decoded), "MSAA cannot be marked readable");
   header.reason = DepthReason::Multisample;
   require(decode_depth(encode_depth(header), decoded), "MSAA refusal is valid diagnostics");
   require(depth_payload_bytes(decoded) == 0, "refusal sends no pixels");
   require(!scene_dimensions_match(512, 512, 1920, 1080), "shadow square rejected");
   require(scene_dimensions_match(960, 540, 1920, 1080), "half resolution candidate accepted");
   require(!scene_dimensions_match(100, 100, 0, 0), "missing color rejected");
   require(!scene_dimensions_match(128, 72, 1920, 1080), "tiny depth pass rejected");
   require(depth_to_gray(0.0F, false) == 0 && depth_to_gray(1.0F, false) == 255,
      "raw near/far values remain distinct");
   require(depth_to_gray(0.0F, true) == 255 && depth_to_gray(1.0F, true) == 0,
      "display inversion changes the control");
   require(depth_to_gray(std::numeric_limits<float>::quiet_NaN(), false) == 0,
      "nonfinite pixel handled");
   std::puts("Raw depth controls verified: packet bounds, MSAA refusal, pass dimensions and grayscale");
   return 0;
}
