#pragma once

// CPU depth rasteriser for the external path.
//
// The hook path reads the depth buffer the client already rendered.  Outside
// the process there is no depth buffer to read, so depth is reconstructed: a
// scene source yields world-space points, this class projects and splats them
// into a view-space distance buffer, and the result is published on the same
// depth pipe the runtime used.  Points rather than meshes because scene
// geometry is read as instances with positions and radii, not triangles.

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

   const std::vector<float> &pixels() const { return pixels_; }
   std::uint32_t width() const { return camera_.width; }
   std::uint32_t height() const { return camera_.height; }
   bool ready() const { return ready_; }

private:
   CameraView camera_{};
   std::vector<float> pixels_;
   float focalX_ = 0.0f;
   float focalY_ = 0.0f;
   bool ready_ = false;
};

}
