#include "MSDepthRaster.h"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace prismshade::windows {
namespace {

float row_dot(const float *matrix, int row, float x, float y, float z)
{
   return matrix[row * 4 + 0] * x + matrix[row * 4 + 1] * y
      + matrix[row * 4 + 2] * z + matrix[row * 4 + 3];
}

}

void DepthRaster::configure(const CameraView &camera)
{
   camera_ = camera;
   ready_ = camera.width > 0 && camera.height > 0
      && camera.width <= 4096 && camera.height <= 4096;
   if (!ready_) {
      pixels_.clear();
      return;
   }
   pixels_.assign(static_cast<std::size_t>(camera.width) * camera.height, 0.0f);
   if (camera.combined) {
      focalX_ = camera.worldToClip[0] * 0.5f * static_cast<float>(camera.width);
      focalY_ = camera.worldToClip[5] * 0.5f * static_cast<float>(camera.height);
   } else {
      focalX_ = camera.projection[0] * 0.5f * static_cast<float>(camera.width);
      focalY_ = camera.projection[5] * 0.5f * static_cast<float>(camera.height);
   }
}

void DepthRaster::update_clip(const float worldToClip[16])
{
   std::memcpy(camera_.worldToClip, worldToClip, sizeof(camera_.worldToClip));
   camera_.combined = true;
   focalX_ = camera_.worldToClip[0] * 0.5f * static_cast<float>(camera_.width);
   focalY_ = camera_.worldToClip[5] * 0.5f * static_cast<float>(camera_.height);
}

void DepthRaster::clear()
{
   std::fill(pixels_.begin(), pixels_.end(), 0.0f);
}

bool DepthRaster::add(const ScenePoint &point)
{
   if (!ready_) return false;

   float clipW = 0.0f;
   float ndcX = 0.0f;
   float ndcY = 0.0f;
   float depth = 0.0f;
   if (camera_.combined) {
      clipW = row_dot(camera_.worldToClip, 3, point.x, point.y, point.z);
      if (clipW <= camera_.nearPlane) return false;
      depth = clipW;
      ndcX = row_dot(camera_.worldToClip, 0, point.x, point.y, point.z) / clipW;
      ndcY = row_dot(camera_.worldToClip, 1, point.x, point.y, point.z) / clipW;
   } else {
      const float viewX = row_dot(camera_.worldToView, 0, point.x, point.y, point.z);
      const float viewY = row_dot(camera_.worldToView, 1, point.x, point.y, point.z);
      const float viewZ = row_dot(camera_.worldToView, 2, point.x, point.y, point.z);
      clipW = row_dot(camera_.projection, 3, viewX, viewY, viewZ);
      if (clipW <= 1e-4f) return false;
      depth = -viewZ;
      if (depth <= camera_.nearPlane) return false;
      ndcX = row_dot(camera_.projection, 0, viewX, viewY, viewZ) / clipW;
      ndcY = row_dot(camera_.projection, 1, viewX, viewY, viewZ) / clipW;
   }
   if (ndcX < -1.3f || ndcX > 1.3f || ndcY < -1.3f || ndcY > 1.3f) return false;

   const float screenX = (ndcX * 0.5f + 0.5f) * static_cast<float>(camera_.width);
   const float screenY = (0.5f - ndcY * 0.5f) * static_cast<float>(camera_.height);
   // Combined matrices fold camera rotation into every row, so the projected
   // size of a sphere comes from the row derivative at this point, not one
   // matrix element: d(ndc)/dp = (row - ndc * wRow) / w.
   float pixelRadius = point.radius * focalY_ / depth;
   if (camera_.combined) {
      const float *m = camera_.worldToClip;
      const float ax = m[0] - ndcX * m[12];
      const float ay = m[1] - ndcX * m[13];
      const float az = m[2] - ndcX * m[14];
      const float bx = m[4] - ndcY * m[12];
      const float by = m[5] - ndcY * m[13];
      const float bz = m[6] - ndcY * m[14];
      const float scaleX = std::sqrt(ax * ax + ay * ay + az * az) * 0.5f
         * static_cast<float>(camera_.width) / depth;
      const float scaleY = std::sqrt(bx * bx + by * by + bz * bz) * 0.5f
         * static_cast<float>(camera_.height) / depth;
      pixelRadius = point.radius * std::max(scaleX, scaleY);
   }
   const float radius = std::max(0.75f, pixelRadius);

   const int left = std::max(0, static_cast<int>(std::floor(screenX - radius)));
   const int right = std::min(static_cast<int>(camera_.width) - 1,
      static_cast<int>(std::ceil(screenX + radius)));
   const int top = std::max(0, static_cast<int>(std::floor(screenY - radius)));
   const int bottom = std::min(static_cast<int>(camera_.height) - 1,
      static_cast<int>(std::ceil(screenY + radius)));
   if (left > right || top > bottom) return false;

   const float radiusSquared = radius * radius;
   const std::size_t stride = camera_.width;
   for (int y = top; y <= bottom; ++y) {
      const float deltaY = static_cast<float>(y) + 0.5f - screenY;
      for (int x = left; x <= right; ++x) {
         const float deltaX = static_cast<float>(x) + 0.5f - screenX;
         if (deltaX * deltaX + deltaY * deltaY > radiusSquared) continue;
         float &slot = pixels_[static_cast<std::size_t>(y) * stride + static_cast<std::size_t>(x)];
         if (slot == 0.0f || depth < slot) slot = depth;
      }
   }
   return true;
}

}
