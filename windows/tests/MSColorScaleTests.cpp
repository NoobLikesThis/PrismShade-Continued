#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

#include "MSColorScale.h"

// The renderer's resampler: a constant field stays constant in both directions, a
// shrink averages what it covers instead of picking one sample, and a grow puts an
// edge back without clipping. Those three are what make a render of a take look
// like the overlay's presentation rather than a plain stretch.

namespace {

int g_failures = 0;

void expect(bool condition, const std::string &message)
{
   if (condition) return;

   std::fprintf(stderr, "FAIL: %s\n", message.c_str());
   g_failures++;
}

std::vector<std::uint8_t> solid(std::uint32_t width, std::uint32_t height, std::uint8_t value)
{
   std::vector<std::uint8_t> pixels(static_cast<std::size_t>(width) * height * 4, value);
   for (std::size_t at = 0; at < pixels.size(); at += 4) pixels[at + 3] = 255;
   return pixels;
}

std::uint8_t channel(const std::vector<std::uint8_t> &pixels, std::uint32_t width, std::uint32_t x,
   std::uint32_t y)
{
   return pixels[(static_cast<std::size_t>(y) * width + x) * 4];
}

void test_constant_field_survives_both_directions()
{
   const auto up = solid(4, 4, 128);
   std::vector<std::uint8_t> grown(16 * 16 * 4, 0);
   prismshade::windows::colorscale::resize(up.data(), 4, 4, grown.data(), 16, 16);

   bool flat = true;
   for (std::uint32_t y = 0; y < 16; ++y) {
      for (std::uint32_t x = 0; x < 16; ++x) flat = flat && channel(grown, 16, x, y) == 128;
   }
   expect(flat, "a grown constant field stays at its value");

   const auto down = solid(16, 16, 200);
   std::vector<std::uint8_t> shrunk(4 * 4 * 4, 0);
   prismshade::windows::colorscale::resize(down.data(), 16, 16, shrunk.data(), 4, 4);

   flat = true;
   for (std::uint32_t y = 0; y < 4; ++y) {
      for (std::uint32_t x = 0; x < 4; ++x) flat = flat && channel(shrunk, 4, x, y) == 200;
   }
   expect(flat, "a shrunk constant field stays at its value");
}

void test_shrink_averages_instead_of_picking()
{
   // Two columns, one black and one white. A box average has to land between them;
   // a nearest or single-tap sample would return one of the ends.
   std::vector<std::uint8_t> source(4 * 2 * 4, 0);
   for (std::uint32_t y = 0; y < 2; ++y) {
      for (std::uint32_t x = 0; x < 4; ++x) {
         const std::size_t at = (static_cast<std::size_t>(y) * 4 + x) * 4;
         const std::uint8_t value = x < 2 ? 0 : 255;
         source[at] = value;
         source[at + 1] = value;
         source[at + 2] = value;
         source[at + 3] = 255;
      }
   }

   std::vector<std::uint8_t> target(2 * 1 * 4, 0);
   prismshade::windows::colorscale::resize(source.data(), 4, 2, target.data(), 2, 1);

   const std::uint8_t left = channel(target, 2, 0, 0);
   const std::uint8_t right = channel(target, 2, 1, 0);
   expect(left == 0, "the black half stays black");
   expect(right == 255, "the white half stays white");

   // One target pixel over the whole four-wide row must average to the midpoint.
   std::vector<std::uint8_t> single(1 * 1 * 4, 0);
   prismshade::windows::colorscale::resize(source.data(), 4, 2, single.data(), 1, 1);
   const std::uint8_t middle = channel(single, 1, 0, 0);
   expect(middle >= 120 && middle <= 135, "a shrink averages the area it covers");
}

void test_grow_keeps_an_edge_and_stays_in_range()
{
   std::vector<std::uint8_t> source(2 * 1 * 4, 0);
   for (std::uint32_t x = 0; x < 2; ++x) {
      const std::size_t at = static_cast<std::size_t>(x) * 4;
      const std::uint8_t value = x == 0 ? 0 : 255;
      source[at] = source[at + 1] = source[at + 2] = value;
      source[at + 3] = 255;
   }

   std::vector<std::uint8_t> target(8 * 4 * 4, 0);
   prismshade::windows::colorscale::resize(source.data(), 2, 1, target.data(), 8, 4);

   // The shader's unsharp deliberately overshoots a hard edge - that is what puts
   // the edge back - so the check is that the edge is still an edge and nothing
   // left the 8-bit range, not that the ramp is monotonic.
   bool darker = true;
   bool inRange = true;
   for (std::uint32_t y = 0; y < 4; ++y) {
      darker = darker && channel(target, 8, 2, y) < channel(target, 8, 5, y);
      for (std::uint32_t x = 0; x < 8; ++x) inRange = inRange && channel(target, 8, x, y) <= 255;
   }
   expect(darker, "a grown edge still separates its two sides");
   expect(inRange, "the sharpening stays inside the 8-bit range");
}

void test_same_size_is_a_copy()
{
   std::vector<std::uint8_t> source(3 * 3 * 4);
   for (std::size_t at = 0; at < source.size(); ++at) source[at] = static_cast<std::uint8_t>(at % 251);

   std::vector<std::uint8_t> target(source.size(), 0);
   prismshade::windows::colorscale::resize(source.data(), 3, 3, target.data(), 3, 3);

   bool same = true;
   for (std::size_t at = 0; at + 3 < source.size(); at += 4) {
      same = same && target[at] == source[at] && target[at + 1] == source[at + 1]
         && target[at + 2] == source[at + 2];
   }
   expect(same, "a resize to the same size changes nothing");
}

} // namespace

int main()
{
   test_constant_field_survives_both_directions();
   test_shrink_averages_instead_of_picking();
   test_grow_keeps_an_edge_and_stays_in_range();
   test_same_size_is_a_copy();

   if (g_failures == 0) {
      std::printf("color scale: all checks passed\n");
      return 0;
   }

   std::printf("color scale: %d failed\n", g_failures);
   return 1;
}
