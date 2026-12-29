#pragma once

// CPU depth rasteriser for the external path.
//
// The hook path reads the depth buffer the client already rendered.  Outside
// the process there is no depth buffer to read, so depth is reconstructed: the
// scene source yields each part's box (centre, rotation, size), this class
// transforms its eight corners and rasterises the twelve triangles into a
// distance buffer at pixel resolution, and the result is published on the same
// depth pipe the runtime used.
//
// Boxes rather than sampled points: a point cloud drawn as discs has no
// silhouettes and no shared edges, so a wall of parts reads as a pile of
// circles instead of a surface.  Rasterising the boxes gives the same hard
// edges and occlusion the game has, for a fraction of the reads.

#include <cstdint>
#include <vector>

namespace prismshade::windows {

// Row-major 4x4 matrices, matching the convention used elsewhere in the tree.
struct CameraView {
   float worldToView[16]{};
   float projection[16]{};
   // Roblox publishes a combined world-to-clip matrix; when `combined` is set
   // it is used instead of the split pair, and clip w carries view depth.
   float worldToClip[16]{};
   std::uint32_t width = 0;
   std::uint32_t height = 0;
   float nearPlane = 0.05f;
   bool combined = false;
};

// One scene part: centre in world space, row-major 3x3 rotation, full extents.
struct SceneBox {
   float center[3]{};
   float rotation[9]{};
   float size[3]{};
};

// A sphere sample, still used by the synthetic self-test scene.
struct ScenePoint {
   float x = 0.0f;
   float y = 0.0f;
   float z = 0.0f;
   float radius = 0.5f;
};

class DepthRaster {
public:
   // Sizes the buffer and derives the focal lengths from the projection.
   // Fails closed: a nonsensical camera leaves the raster unusable rather than
   // producing a buffer that later reads as a valid frame.
   void configure(const CameraView &camera);

   // Swaps in a game-supplied world-to-clip matrix without reallocating the
   // buffer; call once per sampled frame.
   void update_clip(const float worldToClip[16]);

   void clear();

   // Projects one point and splats a perspective-sized disc.  Returns false for
   // anything behind the near plane or off-screen, which is normal traffic, not
   // an error.
   bool add(const ScenePoint &point);

   // Rasterises one part as twelve depth-tested triangles.  Parts that are
   // entirely behind the camera or off-screen are refused without touching the
   // buffer.
   bool add_box(const SceneBox &box);

   const std::vector<float> &pixels() const { return pixels_; }
   std::uint32_t width() const { return camera_.width; }
   std::uint32_t height() const { return camera_.height; }
   bool ready() const { return ready_; }

private:
   struct Projected {
      float x = 0.0f;       // pixel centre coordinates
      float y = 0.0f;
      float invW = 0.0f;    // 1 / clip w, linear in screen space
   };

   bool project(const float world[3], Projected *out) const;
   bool triangle(const Projected &a, const Projected &b, const Projected &c);

   CameraView camera_{};
   std::vector<float> pixels_;
   float focalX_ = 0.0f;
   float focalY_ = 0.0f;
   bool ready_ = false;
};

}
