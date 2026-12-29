#include "MSDepthSamples.h"

#include <cmath>

namespace prismshade::windows {
namespace {

// Histogram of 16 buckets over [0, 1].  Counting buckets rather than comparing
// floats is what makes "flat" cheap to detect and immune to noise.
constexpr unsigned kBuckets = 16;

}

bool has_scene_depth(const float *samples, std::size_t count)
{
   if (samples == nullptr || count < 64) return false;

   unsigned buckets[kBuckets]{};
   std::size_t usable = 0;
   float lowest = 1.0f;
   float highest = 0.0f;
   std::size_t atFar = 0;
   for (std::size_t index = 0; index < count; ++index) {
      const float value = samples[index];
      // NaN fails every comparison, so the range check rejects it too.
      if (!(value >= 0.0f && value <= 1.0f)) continue;
      ++usable;
      if (value < lowest) lowest = value;
      if (value > highest) highest = value;
      if (value <= 0.0f) ++atFar;
      const auto bucket = static_cast<unsigned>(value * static_cast<float>(kBuckets - 1) + 0.5f);
      ++buckets[bucket < kBuckets ? bucket : kBuckets - 1];
   }

   // A mostly-invalid grid is not a depth buffer; it is a failed copy.
   if (usable * 10 < count * 9) return false;
   // One value everywhere: a cleared target, a constant output, or the wrong
   // resource entirely.
   if (!(highest - lowest > 0.005f)) return false;
   // A single bucket holding nearly everything is the same failure in disguise.
   unsigned occupied = 0;
   unsigned dominant = 0;
   for (const unsigned bucket : buckets) {
      if (bucket != 0) ++occupied;
      if (bucket > dominant) dominant = bucket;
   }
   if (occupied < 2) return false;
   if (static_cast<std::size_t>(dominant) * 100 >= usable * 98) return false;
   // A real frame has both geometry and background: some pixels sit at the far
   // plane.  All-geometry is suspicious, but not impossible (a wall filling the
   // view), so it is only rejected when there is no spread at all.
   if (atFar == usable && !(highest - lowest > 0.05f)) return false;
   return true;
}

}
