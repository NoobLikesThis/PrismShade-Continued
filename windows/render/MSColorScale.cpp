#include "MSColorScale.h"

#include <algorithm>
#include <cmath>
#include <vector>

namespace prismshade::windows::colorscale {
namespace {

struct Tap {
   std::uint32_t index = 0;
   float weight = 0.0f;
};

// Where each target sample comes from. Shrinking uses the area each target pixel
// covers; growing uses the two bilinear taps around it.
std::vector<std::vector<Tap>> axis(std::uint32_t source, std::uint32_t target)
{
   std::vector<std::vector<Tap>> table(target);

   if (target <= source) {
      const double scale = static_cast<double>(source) / static_cast<double>(target);

      for (std::uint32_t i = 0; i < target; ++i) {
         const double begin = i * scale;
         const double end = std::min(static_cast<double>(source), (i + 1) * scale);
         const std::uint32_t first = static_cast<std::uint32_t>(std::floor(begin));
         const std::uint32_t last = std::min(source - 1, static_cast<std::uint32_t>(std::ceil(end)) - 1);

         double total = 0.0;
         for (std::uint32_t s = first; s <= last; ++s) {
            const double overlap = std::min(end, s + 1.0) - std::max(begin, static_cast<double>(s));
            if (overlap <= 0.0) continue;
            table[i].push_back({s, static_cast<float>(overlap)});
            total += overlap;
         }

         if (total <= 0.0) {
            table[i] = {{std::min(source - 1, first), 1.0f}};
            continue;
         }
         for (Tap &tap : table[i]) tap.weight = static_cast<float>(tap.weight / total);
      }
      return table;
   }

   const double scale = static_cast<double>(source) / static_cast<double>(target);

   for (std::uint32_t i = 0; i < target; ++i) {
      const double centre = (i + 0.5) * scale - 0.5;
      const double floorAt = std::floor(centre);
      const double fraction = centre - floorAt;
      const auto left = static_cast<std::uint32_t>(std::max(0.0, floorAt));
      const auto right = std::min(source - 1, static_cast<std::uint32_t>(std::max(0.0, floorAt) + 1));

      if (left == right) {
         table[i] = {{left, 1.0f}};
      } else {
         table[i] = {{left, static_cast<float>(1.0 - fraction)}, {right, static_cast<float>(fraction)}};
      }
   }

   return table;
}

// One colour plane, as floats, so two passes do not round twice.
void resample(const std::vector<float> &source, std::uint32_t sourceWidth, std::uint32_t sourceHeight,
   std::vector<float> &scratch, std::uint32_t targetWidth, std::vector<float> &target,
   const std::vector<std::vector<Tap>> &xTaps, const std::vector<std::vector<Tap>> &yTaps)
{
   const std::uint32_t targetHeight = static_cast<std::uint32_t>(yTaps.size());
   scratch.assign(static_cast<std::size_t>(targetWidth) * sourceHeight, 0.0f);

   for (std::uint32_t y = 0; y < sourceHeight; ++y) {
      const float *row = source.data() + static_cast<std::size_t>(y) * sourceWidth;
      float *out = scratch.data() + static_cast<std::size_t>(y) * targetWidth;

      for (std::uint32_t x = 0; x < targetWidth; ++x) {
         float value = 0.0f;
         for (const Tap &tap : xTaps[x]) value += row[tap.index] * tap.weight;
         out[x] = value;
      }
   }

   target.assign(static_cast<std::size_t>(targetWidth) * targetHeight, 0.0f);

   for (std::uint32_t y = 0; y < targetHeight; ++y) {
      float *out = target.data() + static_cast<std::size_t>(y) * targetWidth;

      for (const Tap &tap : yTaps[y]) {
         const float *row = scratch.data() + static_cast<std::size_t>(tap.index) * targetWidth;
         for (std::uint32_t x = 0; x < targetWidth; ++x) out[x] += row[x] * tap.weight;
      }
   }
}

} // namespace

void resize(const std::uint8_t *source, std::uint32_t sourceWidth, std::uint32_t sourceHeight,
   std::uint8_t *target, std::uint32_t targetWidth, std::uint32_t targetHeight)
{
   if (source == nullptr || target == nullptr) return;
   if (sourceWidth == 0 || sourceHeight == 0 || targetWidth == 0 || targetHeight == 0) return;

   const std::size_t sourcePixels = static_cast<std::size_t>(sourceWidth) * sourceHeight;

   std::vector<float> blue(sourcePixels), green(sourcePixels), red(sourcePixels);
   for (std::size_t at = 0; at < sourcePixels; ++at) {
      blue[at] = source[at * 4 + 0];
      green[at] = source[at * 4 + 1];
      red[at] = source[at * 4 + 2];
   }

   const auto xTaps = axis(sourceWidth, targetWidth);
   const auto yTaps = axis(sourceHeight, targetHeight);
   const bool growing = targetHeight > sourceHeight || targetWidth > sourceWidth;

   std::vector<float> scratch, outBlue, outGreen, outRed;
   resample(blue, sourceWidth, sourceHeight, scratch, targetWidth, outBlue, xTaps, yTaps);
   resample(green, sourceWidth, sourceHeight, scratch, targetWidth, outGreen, xTaps, yTaps);
   resample(red, sourceWidth, sourceHeight, scratch, targetWidth, outRed, xTaps, yTaps);

   if (growing) {
      // The shader's unsharp: subtract a four-neighbour average, at 0.6, which is
      // enough to put the edge back without ringing.
      const auto sharpen = [&](std::vector<float> &plane) {
         std::vector<float> blurred(plane.size());
         for (std::uint32_t y = 0; y < targetHeight; ++y) {
            const std::uint32_t up = y > 0 ? y - 1 : y;
            const std::uint32_t down = y + 1 < targetHeight ? y + 1 : y;
            for (std::uint32_t x = 0; x < targetWidth; ++x) {
               const std::uint32_t left = x > 0 ? x - 1 : x;
               const std::uint32_t right = x + 1 < targetWidth ? x + 1 : x;
               const std::size_t at = static_cast<std::size_t>(y) * targetWidth + x;
               blurred[at] = (plane[static_cast<std::size_t>(y) * targetWidth + left]
                                 + plane[static_cast<std::size_t>(y) * targetWidth + right]
                                 + plane[static_cast<std::size_t>(up) * targetWidth + x]
                                 + plane[static_cast<std::size_t>(down) * targetWidth + x])
                  * 0.25f;
            }
         }
         for (std::size_t at = 0; at < plane.size(); ++at) {
            plane[at] = std::clamp(plane[at] + (plane[at] - blurred[at]) * 0.6f, 0.0f, 255.0f);
         }
      };

      sharpen(outBlue);
      sharpen(outGreen);
      sharpen(outRed);
   }

   const auto store = [&](float value) {
      return static_cast<std::uint8_t>(std::clamp(std::lround(value), 0L, 255L));
   };

   for (std::size_t at = 0; at < outBlue.size(); ++at) {
      target[at * 4 + 0] = store(outBlue[at]);
      target[at * 4 + 1] = store(outGreen[at]);
      target[at * 4 + 2] = store(outRed[at]);
      target[at * 4 + 3] = 255;
   }
}

} // namespace prismshade::windows::colorscale
