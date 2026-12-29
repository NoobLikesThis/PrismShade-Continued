#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "MSDepthCodec.h"

// The recording depth codec: exact round trip at the quantised value, the sky
// stored as zero, a size that stays inside its own bound, and a ratio measured on
// a scene shaped like the ones this records - a flat sky over a ground plane that
// recedes - because the point of the codec is that a take is megabytes, not
// gigabytes.

namespace {

int g_failures = 0;

void expect(bool condition, const std::string &message)
{
   if (condition) return;

   std::fprintf(stderr, "FAIL: %s\n", message.c_str());
   g_failures++;
}

// Reversed Z as the client publishes it: 1.0 at the near plane, falling towards 0
// with distance, and exactly 0 for the sky.
std::vector<float> scene_depth(std::uint32_t width, std::uint32_t height)
{
   std::vector<float> depth(static_cast<std::size_t>(width) * height, 0.0f);
   for (std::uint32_t y = 0; y < height; ++y) {
      for (std::uint32_t x = 0; x < width; ++x) {
         const std::size_t index = static_cast<std::size_t>(y) * width + x;
         const double horizon = static_cast<double>(height) * 0.45;
         if (y < horizon) {
            depth[index] = 0.0f;   // sky
         } else {
            const double distance = (static_cast<double>(y) - horizon) / (height - horizon);
            depth[index] = static_cast<float>(1.0 - distance * 0.98);
         }
      }
   }
   return depth;
}

} // namespace

int main()
{
   using namespace prismshade::windows::depthcodec;

   const std::uint32_t width = 640;
   const std::uint32_t height = 360;
   const std::vector<float> depth = scene_depth(width, height);

   // Quantisation is idempotent and maps everything unusable to zero.
   expect(quantise(quantise(0.75f)) == quantise(0.75f), "quantise is idempotent");
   expect(quantise(0.0f) == 0.0f, "zero depth stays zero");
   expect(quantise(-1.0f) == 0.0f, "negative depth is not a depth");
   expect(quantise(std::nanf("")) == 0.0f, "nan is not a depth");
   expect(quantise(INFINITY) == 0.0f, "infinity is not a depth");

   const std::size_t capacity = bound(width, height);
   std::vector<std::uint8_t> encoded(capacity, 0);
   const std::size_t size = encode(depth.data(), width, height, encoded.data(), capacity);
   expect(size > 0, "encode produces a stream");
   expect(size <= capacity, "encode stays inside its bound");

   std::vector<float> decoded(depth.size(), -1.0f);
   expect(decode(encoded.data(), size, width, height, decoded.data()), "decode accepts what encode wrote");

   bool exact = true;
   for (std::size_t index = 0; index < depth.size(); ++index) {
      if (decoded[index] != quantise(depth[index])) {
         exact = false;
         break;
      }
   }
   expect(exact, "every sample round trips at the quantised value");

   // A bound that is smaller than the stream is refused rather than truncated.
   std::vector<std::uint8_t> small(capacity / 2, 0);
   expect(encode(depth.data(), width, height, small.data(), small.size()) == 0, "a short buffer is refused");

   // A truncated stream is refused, not half-decoded into the output.
   expect(!decode(encoded.data(), size / 2, width, height, decoded.data()), "a cut stream is refused");

   // Wrong size is refused: a reader that guesses the resolution gets nothing.
   expect(!decode(encoded.data(), size, width + 1, height, decoded.data()), "a mismatched size is refused");

   const double raw = static_cast<double>(depth.size()) * sizeof(float);
   const double ratio = raw / static_cast<double>(size);
   std::printf("depth codec: %ux%u raw %.0f KB, encoded %.1f KB, %.1fx\n", width, height, raw / 1024.0,
      static_cast<double>(size) / 1024.0, ratio);

   // The macOS recording is about 0.03 bytes per pixel on a scene like this. The
   // assertion is loose on purpose - the exact figure depends on the OS compressor -
   // but a codec that lands above one byte per pixel has lost the plot.
   const double bytesPerPixel = static_cast<double>(size) / static_cast<double>(depth.size());
   expect(bytesPerPixel < 1.0, "encoded depth stays under one byte per pixel");

   if (g_failures != 0) {
      std::fprintf(stderr, "%d failure(s)\n", g_failures);
      return 1;
   }

   std::puts("depth codec: all checks passed");
   return 0;
}
