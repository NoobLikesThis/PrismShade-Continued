#include "MSColorScale.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstring>
#include <thread>
#include <vector>

namespace prismshade::windows::colorscale {
namespace {

struct Tap {
   std::uint32_t index = 0;
   float weight = 0.0f;
};

struct TapRange {
   std::uint32_t offset = 0;
   std::uint32_t count = 0;
};

struct FlatAxis {
   std::vector<TapRange> ranges;
   std::vector<Tap> taps;
   bool allTwoOrLess = false;
};

struct alignas(16) PixelF {
   float b;
   float g;
   float r;
   float pad;
};

// Where each target sample comes from. Shrinking uses the area each target pixel
// covers; growing uses the two bilinear taps around it. Stored flat to eliminate
// per-pixel heap pointer indirection inside inner loops.
FlatAxis build_axis(std::uint32_t source, std::uint32_t target)
{
   FlatAxis out;
   out.ranges.resize(target);
   out.taps.reserve(static_cast<std::size_t>(target) * 2 + 16);
   bool twoOrLess = true;

   if (target <= source) {
      const double scale = static_cast<double>(source) / static_cast<double>(target);

      for (std::uint32_t i = 0; i < target; ++i) {
         const double begin = i * scale;
         const double end = std::min(static_cast<double>(source), (i + 1) * scale);
         const std::uint32_t first = static_cast<std::uint32_t>(std::floor(begin));
         const std::uint32_t last = std::min(source - 1, static_cast<std::uint32_t>(std::ceil(end)) - 1);

         const std::uint32_t start = static_cast<std::uint32_t>(out.taps.size());
         double total = 0.0;
         for (std::uint32_t s = first; s <= last; ++s) {
            const double overlap = std::min(end, s + 1.0) - std::max(begin, static_cast<double>(s));
            if (overlap <= 0.0) continue;
            out.taps.push_back({s, static_cast<float>(overlap)});
            total += overlap;
         }

         if (total <= 0.0) {
            out.taps.push_back({std::min(source - 1, first), 1.0f});
         } else {
            const float invTotal = static_cast<float>(1.0 / total);
            for (std::size_t k = start; k < out.taps.size(); ++k) {
               out.taps[k].weight *= invTotal;
            }
         }
         const std::uint32_t count = static_cast<std::uint32_t>(out.taps.size()) - start;
         if (count > 2) twoOrLess = false;
         out.ranges[i] = {start, count};
      }
      out.allTwoOrLess = twoOrLess;
      return out;
   }

   const double scale = static_cast<double>(source) / static_cast<double>(target);

   for (std::uint32_t i = 0; i < target; ++i) {
      const double centre = (i + 0.5) * scale - 0.5;
      const double floorAt = std::floor(centre);
      const double fraction = centre - floorAt;
      const auto left = static_cast<std::uint32_t>(std::max(0.0, floorAt));
      const auto right = std::min(source - 1, static_cast<std::uint32_t>(std::max(0.0, floorAt) + 1));

      const std::uint32_t start = static_cast<std::uint32_t>(out.taps.size());
      if (left == right) {
         out.taps.push_back({left, 1.0f});
      } else {
         out.taps.push_back({left, static_cast<float>(1.0 - fraction)});
         out.taps.push_back({right, static_cast<float>(fraction)});
      }
      out.ranges[i] = {start, static_cast<std::uint32_t>(out.taps.size()) - start};
   }
   out.allTwoOrLess = true;
   return out;
}

struct ScaleWorkspace {
   std::uint32_t srcW = 0;
   std::uint32_t srcH = 0;
   std::uint32_t dstW = 0;
   std::uint32_t dstH = 0;
   FlatAxis xAxis;
   FlatAxis yAxis;
   std::vector<PixelF> scratch;
   std::vector<PixelF> vertical;

   void prepare(std::uint32_t sw, std::uint32_t sh, std::uint32_t dw, std::uint32_t dh)
   {
      if (srcW != sw || dstW != dw) {
         xAxis = build_axis(sw, dw);
      }
      if (srcH != sh || dstH != dh) {
         yAxis = build_axis(sh, dh);
      }
      srcW = sw;
      srcH = sh;
      dstW = dw;
      dstH = dh;
      const std::size_t scratchNeed = static_cast<std::size_t>(dw) * sh;
      if (scratch.size() < scratchNeed) scratch.resize(scratchNeed);
      const std::size_t outNeed = static_cast<std::size_t>(dw) * dh;
      if (vertical.size() < outNeed) vertical.resize(outNeed);
   }
};

inline std::uint8_t clamp_round_u8(float v) noexcept
{
   if (v <= 0.0f) return 0u;
   if (v >= 255.0f) return 255u;
   return static_cast<std::uint8_t>(v + 0.5f);
}

template <typename Fn>
void parallel_rows(std::uint32_t totalRows, std::uint32_t numThreads, Fn &&fn)
{
   if (numThreads <= 1 || totalRows < numThreads * 16) {
      fn(0, totalRows);
      return;
   }
   std::vector<std::thread> workers;
   workers.reserve(numThreads - 1);
   const std::uint32_t chunk = (totalRows + numThreads - 1) / numThreads;
   for (std::uint32_t t = 1; t < numThreads; ++t) {
      const std::uint32_t y0 = t * chunk;
      if (y0 >= totalRows) break;
      const std::uint32_t y1 = std::min(totalRows, y0 + chunk);
      workers.emplace_back([&, y0, y1]() { fn(y0, y1); });
   }
   fn(0, std::min(totalRows, chunk));
   for (auto &w : workers) w.join();
}

} // namespace

void resize(const std::uint8_t *source, std::uint32_t sourceWidth, std::uint32_t sourceHeight,
   std::uint8_t *target, std::uint32_t targetWidth, std::uint32_t targetHeight)
{
   if (source == nullptr || target == nullptr) return;
   if (sourceWidth == 0 || sourceHeight == 0 || targetWidth == 0 || targetHeight == 0) return;

   if (sourceWidth == targetWidth && sourceHeight == targetHeight) {
      const std::size_t pixels = static_cast<std::size_t>(sourceWidth) * sourceHeight;
      for (std::size_t i = 0; i < pixels; ++i) {
         target[i * 4 + 0] = source[i * 4 + 0];
         target[i * 4 + 1] = source[i * 4 + 1];
         target[i * 4 + 2] = source[i * 4 + 2];
         target[i * 4 + 3] = 255;
      }
      return;
   }

   thread_local ScaleWorkspace ws;
   ws.prepare(sourceWidth, sourceHeight, targetWidth, targetHeight);

   const bool growing = targetHeight > sourceHeight || targetWidth > sourceWidth;
   const std::size_t workPixels = std::max(
      static_cast<std::size_t>(sourceWidth) * sourceHeight,
      static_cast<std::size_t>(targetWidth) * targetHeight);
   const unsigned hw = std::thread::hardware_concurrency();
   const std::uint32_t numThreads = workPixels >= 262144u
      ? std::clamp(hw > 0 ? hw : 4u, 1u, 8u) : 1u;

   const TapRange *xRanges = ws.xAxis.ranges.data();
   const Tap *xTaps = ws.xAxis.taps.data();
   const TapRange *yRanges = ws.yAxis.ranges.data();
   const Tap *yTaps = ws.yAxis.taps.data();
   PixelF *scratch = ws.scratch.data();
   PixelF *vertical = ws.vertical.data();

   // Pass 1: horizontal resample directly from packed uint8 BGRA -> interleaved PixelF
   // (eliminates 3 separate planar float source buffers and 3x memory passes).
   parallel_rows(sourceHeight, numThreads, [&](std::uint32_t yBegin, std::uint32_t yEnd) {
      for (std::uint32_t y = yBegin; y < yEnd; ++y) {
         const std::uint8_t *srcRow = source + static_cast<std::size_t>(y) * sourceWidth * 4;
         PixelF *dstRow = scratch + static_cast<std::size_t>(y) * targetWidth;

         if (ws.xAxis.allTwoOrLess) {
            for (std::uint32_t x = 0; x < targetWidth; ++x) {
               const TapRange r = xRanges[x];
               const Tap &t0 = xTaps[r.offset];
               const std::uint8_t *p0 = srcRow + static_cast<std::size_t>(t0.index) * 4;
               float b = static_cast<float>(p0[0]) * t0.weight;
               float g = static_cast<float>(p0[1]) * t0.weight;
               float red = static_cast<float>(p0[2]) * t0.weight;
               if (r.count == 2) {
                  const Tap &t1 = xTaps[r.offset + 1];
                  const std::uint8_t *p1 = srcRow + static_cast<std::size_t>(t1.index) * 4;
                  b += static_cast<float>(p1[0]) * t1.weight;
                  g += static_cast<float>(p1[1]) * t1.weight;
                  red += static_cast<float>(p1[2]) * t1.weight;
               }
               dstRow[x] = {b, g, red, 0.0f};
            }
         } else {
            for (std::uint32_t x = 0; x < targetWidth; ++x) {
               const TapRange r = xRanges[x];
               float b = 0.0f, g = 0.0f, red = 0.0f;
               const Tap *tp = xTaps + r.offset;
               for (std::uint32_t k = 0; k < r.count; ++k) {
                  const std::uint8_t *p = srcRow + static_cast<std::size_t>(tp[k].index) * 4;
                  const float w = tp[k].weight;
                  b += static_cast<float>(p[0]) * w;
                  g += static_cast<float>(p[1]) * w;
                  red += static_cast<float>(p[2]) * w;
               }
               dstRow[x] = {b, g, red, 0.0f};
            }
         }
      }
   });

   // Pass 2: vertical resample. When shrinking (no sharpen needed), pack straight
   // into uint8 BGRA target without touching the intermediate vertical buffer!
   if (!growing) {
      parallel_rows(targetHeight, numThreads, [&](std::uint32_t yBegin, std::uint32_t yEnd) {
         std::vector<PixelF> rowBuf(targetWidth);
         PixelF *acc = rowBuf.data();
         for (std::uint32_t y = yBegin; y < yEnd; ++y) {
            const TapRange r = yRanges[y];
            const Tap *tp = yTaps + r.offset;
            const PixelF *row0 = scratch + static_cast<std::size_t>(tp[0].index) * targetWidth;
            const float w0 = tp[0].weight;
            for (std::uint32_t x = 0; x < targetWidth; ++x) {
               acc[x].b = row0[x].b * w0;
               acc[x].g = row0[x].g * w0;
               acc[x].r = row0[x].r * w0;
            }
            for (std::uint32_t k = 1; k < r.count; ++k) {
               const PixelF *rowK = scratch + static_cast<std::size_t>(tp[k].index) * targetWidth;
               const float wk = tp[k].weight;
               for (std::uint32_t x = 0; x < targetWidth; ++x) {
                  acc[x].b += rowK[x].b * wk;
                  acc[x].g += rowK[x].g * wk;
                  acc[x].r += rowK[x].r * wk;
               }
            }
            std::uint8_t *dstRow = target + static_cast<std::size_t>(y) * targetWidth * 4;
            for (std::uint32_t x = 0; x < targetWidth; ++x) {
               dstRow[x * 4 + 0] = clamp_round_u8(acc[x].b);
               dstRow[x * 4 + 1] = clamp_round_u8(acc[x].g);
               dstRow[x * 4 + 2] = clamp_round_u8(acc[x].r);
               dstRow[x * 4 + 3] = 255;
            }
         }
      });
      return;
   }

   // Growing: vertical resample into `vertical`, then fused 4-neighbor unsharp + uint8 pack
   // (eliminates 3 full-frame `blurred` buffers and 11M libm lround calls).
   parallel_rows(targetHeight, numThreads, [&](std::uint32_t yBegin, std::uint32_t yEnd) {
      for (std::uint32_t y = yBegin; y < yEnd; ++y) {
         const TapRange r = yRanges[y];
         const Tap *tp = yTaps + r.offset;
         PixelF *dstRow = vertical + static_cast<std::size_t>(y) * targetWidth;
         const PixelF *row0 = scratch + static_cast<std::size_t>(tp[0].index) * targetWidth;
         const float w0 = tp[0].weight;
         if (r.count == 2) {
            const PixelF *row1 = scratch + static_cast<std::size_t>(tp[1].index) * targetWidth;
            const float w1 = tp[1].weight;
            for (std::uint32_t x = 0; x < targetWidth; ++x) {
               dstRow[x].b = row0[x].b * w0 + row1[x].b * w1;
               dstRow[x].g = row0[x].g * w0 + row1[x].g * w1;
               dstRow[x].r = row0[x].r * w0 + row1[x].r * w1;
            }
         } else {
            for (std::uint32_t x = 0; x < targetWidth; ++x) {
               dstRow[x].b = row0[x].b * w0;
               dstRow[x].g = row0[x].g * w0;
               dstRow[x].r = row0[x].r * w0;
            }
            for (std::uint32_t k = 1; k < r.count; ++k) {
               const PixelF *rowK = scratch + static_cast<std::size_t>(tp[k].index) * targetWidth;
               const float wk = tp[k].weight;
               for (std::uint32_t x = 0; x < targetWidth; ++x) {
                  dstRow[x].b += rowK[x].b * wk;
                  dstRow[x].g += rowK[x].g * wk;
                  dstRow[x].r += rowK[x].r * wk;
               }
            }
         }
      }
   });

   parallel_rows(targetHeight, numThreads, [&](std::uint32_t yBegin, std::uint32_t yEnd) {
      for (std::uint32_t y = yBegin; y < yEnd; ++y) {
         const PixelF *rowC = vertical + static_cast<std::size_t>(y) * targetWidth;
         const PixelF *rowU = vertical + static_cast<std::size_t>(y > 0 ? y - 1 : y) * targetWidth;
         const PixelF *rowD = vertical + static_cast<std::size_t>(y + 1 < targetHeight ? y + 1 : y) * targetWidth;
         std::uint8_t *dstRow = target + static_cast<std::size_t>(y) * targetWidth * 4;

         auto write_sharpened = [&](std::uint32_t x, std::uint32_t xl, std::uint32_t xr) {
            const PixelF &c = rowC[x];
            const PixelF &l = rowC[xl];
            const PixelF &ri = rowC[xr];
            const PixelF &u = rowU[x];
            const PixelF &d = rowD[x];
            // c + (c - (l+ri+u+d)*0.25) * 0.6 == 1.6*c - 0.15*(l+ri+u+d)
            const float sb = 1.6f * c.b - 0.15f * (l.b + ri.b + u.b + d.b);
            const float sg = 1.6f * c.g - 0.15f * (l.g + ri.g + u.g + d.g);
            const float sr = 1.6f * c.r - 0.15f * (l.r + ri.r + u.r + d.r);
            dstRow[x * 4 + 0] = clamp_round_u8(sb);
            dstRow[x * 4 + 1] = clamp_round_u8(sg);
            dstRow[x * 4 + 2] = clamp_round_u8(sr);
            dstRow[x * 4 + 3] = 255;
         };

         if (targetWidth == 1) {
            write_sharpened(0, 0, 0);
         } else {
            write_sharpened(0, 0, 1);
            for (std::uint32_t x = 1; x + 1 < targetWidth; ++x) {
               write_sharpened(x, x - 1, x + 1);
            }
            write_sharpened(targetWidth - 1, targetWidth - 2, targetWidth - 1);
         }
      }
   });
}

} // namespace prismshade::windows::colorscale
