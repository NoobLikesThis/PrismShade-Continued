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

// Corners are numbered bitwise: bit 0 is +x, bit 1 is +y, bit 2 is +z.  Two
// triangles per face, wound consistently so the barycentric test needs no
// per-face special case.
constexpr int kFaces[6][4] = {
   {0, 1, 3, 2},   // -z
   {4, 6, 7, 5},   // +z
   {0, 4, 5, 1},   // -y
   {2, 3, 7, 6},   // +y
   {0, 2, 6, 4},   // -x
   {1, 5, 7, 3},   // +x
};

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

bool DepthRaster::project(const float world[3], Projected *out) const
{
   float clipX = 0.0f;
   float clipY = 0.0f;
   float clipW = 0.0f;
   if (camera_.combined) {
      clipX = row_dot(camera_.worldToClip, 0, world[0], world[1], world[2]);
      clipY = row_dot(camera_.worldToClip, 1, world[0], world[1], world[2]);
      clipW = row_dot(camera_.worldToClip, 3, world[0], world[1], world[2]);
   } else {
      const float viewX = row_dot(camera_.worldToView, 0, world[0], world[1], world[2]);
      const float viewY = row_dot(camera_.worldToView, 1, world[0], world[1], world[2]);
      const float viewZ = row_dot(camera_.worldToView, 2, world[0], world[1], world[2]);
      clipX = row_dot(camera_.projection, 0, viewX, viewY, viewZ);
      clipY = row_dot(camera_.projection, 1, viewX, viewY, viewZ);
      clipW = row_dot(camera_.projection, 3, viewX, viewY, viewZ);
   }
   // A corner at or behind the eye has no screen position; the face it belongs
   // to is dropped rather than smeared across the frame.
   if (!(clipW > camera_.nearPlane)) return false;
   const float invW = 1.0f / clipW;
   out->x = (clipX * invW * 0.5f + 0.5f) * static_cast<float>(camera_.width);
   out->y = (0.5f - clipY * invW * 0.5f) * static_cast<float>(camera_.height);
   out->invW = invW;
   return true;
}

bool DepthRaster::triangle(const Projected &a, const Projected &b, const Projected &c)
{
   const float area = (b.x - a.x) * (c.y - a.y) - (b.y - a.y) * (c.x - a.x);
   if (std::fabs(area) < 1e-6f) return false;
   const float inverseArea = 1.0f / area;

   const int left = std::max(0, static_cast<int>(std::floor(std::min({a.x, b.x, c.x}))));
   const int right = std::min(static_cast<int>(camera_.width) - 1,
      static_cast<int>(std::ceil(std::max({a.x, b.x, c.x}))));
   const int top = std::max(0, static_cast<int>(std::floor(std::min({a.y, b.y, c.y}))));
   const int bottom = std::min(static_cast<int>(camera_.height) - 1,
      static_cast<int>(std::ceil(std::max({a.y, b.y, c.y}))));
   if (left > right || top > bottom) return false;

   const std::size_t stride = camera_.width;
   bool drawn = false;
   for (int y = top; y <= bottom; ++y) {
      const float pixelY = static_cast<float>(y) + 0.5f;
      for (int x = left; x <= right; ++x) {
         const float pixelX = static_cast<float>(x) + 0.5f;
         const float weightA = ((b.x - pixelX) * (c.y - pixelY) - (b.y - pixelY) * (c.x - pixelX)) * inverseArea;
         const float weightB = ((c.x - pixelX) * (a.y - pixelY) - (c.y - pixelY) * (a.x - pixelX)) * inverseArea;
         const float weightC = 1.0f - weightA - weightB;
         if (weightA < 0.0f || weightB < 0.0f || weightC < 0.0f) continue;
         // Clip w is linear in world space and 1/w is linear in screen space, so
         // the interpolated reciprocal is exact across the triangle.
         const float inverseW = weightA * a.invW + weightB * b.invW + weightC * c.invW;
         if (!(inverseW > 0.0f)) continue;
         const float depth = 1.0f / inverseW;
         float &slot = pixels_[static_cast<std::size_t>(y) * stride + static_cast<std::size_t>(x)];
         if (slot == 0.0f || depth < slot) {
            slot = depth;
            drawn = true;
         }
      }
   }
   return drawn;
}

bool DepthRaster::add_box(const SceneBox &box)
{
   if (!ready_) return false;
   if (!(box.size[0] > 0.0f && box.size[1] > 0.0f && box.size[2] > 0.0f)) return false;
   if (!(box.size[0] < 4096.0f && box.size[1] < 4096.0f && box.size[2] < 4096.0f)) return false;

   float corners[8][3]{};
   for (int index = 0; index < 8; ++index) {
      const float localX = ((index & 1) != 0 ? 0.5f : -0.5f) * box.size[0];
      const float localY = ((index & 2) != 0 ? 0.5f : -0.5f) * box.size[1];
      const float localZ = ((index & 4) != 0 ? 0.5f : -0.5f) * box.size[2];
      corners[index][0] = box.center[0] + box.rotation[0] * localX + box.rotation[1] * localY + box.rotation[2] * localZ;
      corners[index][1] = box.center[1] + box.rotation[3] * localX + box.rotation[4] * localY + box.rotation[5] * localZ;
      corners[index][2] = box.center[2] + box.rotation[6] * localX + box.rotation[7] * localY + box.rotation[8] * localZ;
   }

   bool drawn = false;
   for (const auto &face : kFaces) {
      Projected quad[4];
      bool visible = true;
      for (int index = 0; index < 4 && visible; ++index) {
         visible = project(corners[face[index]], &quad[index]);
      }
      if (!visible) continue;
      drawn |= triangle(quad[0], quad[1], quad[2]);
      drawn |= triangle(quad[0], quad[2], quad[3]);
   }
   return drawn;
}

}
