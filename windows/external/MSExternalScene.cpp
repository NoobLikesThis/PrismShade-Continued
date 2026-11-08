#include "MSExternalScene.h"

#include <algorithm>
#include <cmath>

namespace prismshade::windows {
namespace {

// windows/generated/offsets.h for client build version-f0ea5da9412f4e35.
constexpr std::uintptr_t kVisualEnginePointer = 0x8942e38;
constexpr std::uintptr_t kFakeDataModelPointer = 0x8eb6960;
constexpr std::uintptr_t kFakeDataModelRealDataModel = 0x1f8;
constexpr std::uintptr_t kDataModelWorkspace = 0x148;
constexpr std::uintptr_t kDataModelPlaceId = 0x180;
constexpr std::uintptr_t kVisualEngineViewMatrix = 0x1b0;
constexpr std::uintptr_t kVisualEngineDimensions = 0xb10;
constexpr std::uintptr_t kWorkspaceWorld = 0x3f8;
constexpr std::uintptr_t kWorldPrimitives = 0x2a0;
constexpr std::uintptr_t kPrimitivePosition = 0xd4;
constexpr std::uintptr_t kPrimitiveSize = 0x1c4;
constexpr std::uintptr_t kPrimitiveCFrame = 0xb0;

// A corrupted length is a refused read, not a loop: the vector is bounded and
// every element is validated before it is used.
constexpr std::uint64_t kMaxPrimitives = 40000;
// A part is a box, not a point: sampling it on a grid is what keeps a 128 m
// slab from painting one depth across the whole frame.
constexpr float kSampleMetres = 6.0f;
constexpr int kMaxSamplesPerAxis = 10;
constexpr std::size_t kMaxSamples = 120000;
constexpr std::uintptr_t kMinAddress = 0x10000;
constexpr std::uintptr_t kMaxAddress = 0x00007FFFFFFFFFFFULL;

bool read_pointer(ExternalReader &reader, std::uintptr_t address, std::uintptr_t *out)
{
   std::uint64_t value = 0;
   if (!reader.read(address, &value, sizeof(value))) return false;
   const auto pointer = static_cast<std::uintptr_t>(value);
   if (pointer < kMinAddress || pointer >= kMaxAddress) return false;
   *out = pointer;
   return true;
}

}

bool ExternalScene::open(ExternalReader &reader, std::wstring *stage)
{
   reader_ = &reader;
   ExternalReader::Module module{};
   if (!reader.module(L"RobloxPlayerBeta.exe", &module)) {
      if (stage != nullptr) *stage = L"module";
      return false;
   }
   base_ = module.base;
   if (kVisualEnginePointer >= module.size || kFakeDataModelPointer >= module.size) {
      if (stage != nullptr) *stage = L"offsets-mismatch";
      return false;
   }

   std::uintptr_t fake = 0;
   if (!read_pointer(reader, base_ + kFakeDataModelPointer, &fake)) {
      if (stage != nullptr) *stage = L"no-fake-datamodel";
      return false;
   }
   if (!read_pointer(reader, fake + kFakeDataModelRealDataModel, &dataModel_)) {
      if (stage != nullptr) *stage = L"no-datamodel";
      return false;
   }
   if (!read_pointer(reader, dataModel_ + kDataModelWorkspace, &workspace_)) {
      if (stage != nullptr) *stage = L"no-workspace";
      return false;
   }
   if (!read_pointer(reader, base_ + kVisualEnginePointer, &visualEngine_)) {
      if (stage != nullptr) *stage = L"no-visual-engine";
      return false;
   }
   // Zero means the client is on its own menus.  The DataModel exists there,
   // but its "world" is interface scaffolding, not a place, and publishing that
   // as scene depth paints invented shapes over the frame.
   std::int64_t place = 0;
   placeId_ = reader.read(dataModel_ + kDataModelPlaceId, &place, sizeof(place)) ? place : 0;
   if (stage != nullptr) *stage = L"resolved";
   return true;
}

bool ExternalScene::viewport(std::uint32_t *width, std::uint32_t *height)
{
   if (reader_ == nullptr || width == nullptr || height == nullptr) return false;
   float values[2]{};
   if (!reader_->read(visualEngine_ + kVisualEngineDimensions, values, sizeof(values))) return false;
   if (!(values[0] >= 64.0f && values[0] <= 4096.0f)) return false;
   if (!(values[1] >= 64.0f && values[1] <= 4096.0f)) return false;
   *width = static_cast<std::uint32_t>(values[0]);
   *height = static_cast<std::uint32_t>(values[1]);
   return true;
}

bool ExternalScene::sample(std::vector<ScenePoint> *points, float worldToClip[16],
   std::wstring *stage)
{
   if (reader_ == nullptr || points == nullptr || worldToClip == nullptr) return false;
   points->clear();

   // Re-walk the whole chain every frame.  The client rebuilds its DataModel and
   // workspace when a place loads and on every teleport, and a cached chain then
   // reads zeros for the rest of the session — which is exactly why depth died on
   // any game entered after the host started.  Four pointer reads a frame is
   // nothing next to the geometry walk below.
   std::uintptr_t fake = 0;
   if (!read_pointer(*reader_, base_ + kFakeDataModelPointer, &fake)
      || !read_pointer(*reader_, fake + kFakeDataModelRealDataModel, &dataModel_)) {
      if (stage != nullptr) *stage = L"no-datamodel";
      return false;
   }
   if (!read_pointer(*reader_, dataModel_ + kDataModelWorkspace, &workspace_)) {
      if (stage != nullptr) *stage = L"no-workspace";
      return false;
   }
   if (!read_pointer(*reader_, base_ + kVisualEnginePointer, &visualEngine_)) {
      if (stage != nullptr) *stage = L"no-visual-engine";
      return false;
   }

   // Read the place id every frame: a host that attached while the client was
   // still on its home screen would otherwise latch "no place" forever and keep
   // publishing no-depth frames after the person joins an experience.
   std::int64_t place = 0;
   placeId_ = reader_->read(dataModel_ + kDataModelPlaceId, &place, sizeof(place)) ? place : 0;

   if (!reader_->read(visualEngine_ + kVisualEngineViewMatrix, worldToClip, 16 * sizeof(float))) {
      if (stage != nullptr) *stage = L"no-view-matrix";
      return false;
   }

   std::uintptr_t world = 0;
   if (!read_pointer(*reader_, workspace_ + kWorkspaceWorld, &world)) {
      if (stage != nullptr) *stage = L"no-world";
      return false;
   }

   std::uint64_t begin = 0;
   std::uint64_t end = 0;
   if (!reader_->read(world + kWorldPrimitives, &begin, sizeof(begin))
      || !reader_->read(world + kWorldPrimitives + 8, &end, sizeof(end))) {
      if (stage != nullptr) *stage = L"no-primitive-vector";
      return false;
   }
   if (begin < kMinAddress || end <= begin) {
      if (stage != nullptr) *stage = L"empty-world";
      return false;
   }

   std::uint64_t count = (end - begin) / sizeof(std::uintptr_t);
   count = std::min(count, kMaxPrimitives);
   points->reserve(static_cast<std::size_t>(count));

   for (std::uint64_t index = 0; index < count; ++index) {
      std::uintptr_t primitive = 0;
      if (!read_pointer(*reader_, static_cast<std::uintptr_t>(begin) + index * sizeof(std::uintptr_t),
             &primitive))
         continue;
      float position[3]{};
      float size[3]{};
      if (!reader_->read(primitive + kPrimitivePosition, position, sizeof(position))) continue;
      if (!reader_->read(primitive + kPrimitiveSize, size, sizeof(size))) continue;

      if (!(size[0] > 0.0f && size[1] > 0.0f && size[2] > 0.0f)) continue;
      if (!(size[0] < 4096.0f && size[1] < 4096.0f && size[2] < 4096.0f)) continue;

      float rotation[9]{};
      const bool rotated = reader_->read(primitive + kPrimitiveCFrame, rotation, sizeof(rotation));

      const auto steps = [](float extent) {
         const float wanted = std::ceil(extent / kSampleMetres);
         return static_cast<int>(std::clamp(wanted, 1.0f, static_cast<float>(kMaxSamplesPerAxis)));
      };
      const int nx = steps(size[0]);
      const int ny = steps(size[1]);
      const int nz = steps(size[2]);
      const float dx = size[0] / static_cast<float>(nx);
      const float dy = size[1] / static_cast<float>(ny);
      const float dz = size[2] / static_cast<float>(nz);
      const float radius = std::max(0.5f, std::min(0.5f * std::max({dx, dy, dz}), 6.0f));

      for (int iz = 0; iz < nz && points->size() < kMaxSamples; ++iz) {
         for (int iy = 0; iy < ny && points->size() < kMaxSamples; ++iy) {
            for (int ix = 0; ix < nx && points->size() < kMaxSamples; ++ix) {
               const float localX = (ix + 0.5f) * dx - size[0] * 0.5f;
               const float localY = (iy + 0.5f) * dy - size[1] * 0.5f;
               const float localZ = (iz + 0.5f) * dz - size[2] * 0.5f;

               ScenePoint point{};
               if (rotated) {
                  point.x = position[0] + rotation[0] * localX + rotation[1] * localY + rotation[2] * localZ;
                  point.y = position[1] + rotation[3] * localX + rotation[4] * localY + rotation[5] * localZ;
                  point.z = position[2] + rotation[6] * localX + rotation[7] * localY + rotation[8] * localZ;
               } else {
                  point.x = position[0] + localX;
                  point.y = position[1] + localY;
                  point.z = position[2] + localZ;
               }
               point.radius = radius;
               points->push_back(point);
            }
         }
      }
   }

   if (points->empty()) {
      if (stage != nullptr) *stage = L"no-primitives";
      return false;
   }
   if (stage != nullptr) *stage = L"sampled";
   return true;
}

}
