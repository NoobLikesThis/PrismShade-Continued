#include "MSExternalScene.h"

#include <algorithm>
#include <cmath>
#include <cstring>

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
constexpr std::uintptr_t kPrimitiveFlags = 0x1be;
constexpr unsigned kAnchoredFlag = 0x2;

// A part is a box, not a point: sampling it on a grid is what keeps a 128 m
// slab from painting one depth across the whole frame.
constexpr float kSampleMetres = 6.0f;
constexpr int kMaxSamplesPerAxis = 10;
constexpr std::size_t kMaxSamples = 120000;

// A corrupted length is a refused read, not a loop: the vector is bounded and
// every element is validated before it is used.
constexpr std::uint64_t kMaxPrimitives = 40000;
constexpr std::uint64_t kPointerChunk = 512;   // one 4 KiB read per batch
constexpr std::uintptr_t kMinAddress = 0x10000;
constexpr std::uintptr_t kMaxAddress = 0x00007FFFFFFFFFFFULL;

// One read covers CFrame, position, size and flags together.
constexpr std::uintptr_t kBlockStart = kPrimitiveCFrame;
constexpr std::size_t kBlockBytes = kPrimitiveSize + 12 - kBlockStart;
static_assert(kBlockStart <= kPrimitivePosition && kPrimitivePosition + 12 <= kBlockStart + kBlockBytes,
   "primitive block must carry the position");
static_assert(kBlockStart + kBlockBytes > kPrimitiveFlags, "primitive block must carry the flags");

bool read_pointer(ExternalReader &reader, std::uintptr_t address, std::uintptr_t *out)
{
   std::uint64_t value = 0;
   if (!reader.read(address, &value, sizeof(value))) return false;
   const auto pointer = static_cast<std::uintptr_t>(value);
   if (pointer < kMinAddress || pointer >= kMaxAddress) return false;
   *out = pointer;
   return true;
}

int steps_for(float extent)
{
   const float wanted = std::ceil(extent / kSampleMetres);
   return static_cast<int>(std::clamp(wanted, 1.0f, static_cast<float>(kMaxSamplesPerAxis)));
}

// Grid-walks one part, rotated by its CFrame, appending world-space samples.
void sample_part(const unsigned char *block, std::vector<ScenePoint> *points)
{
   float rotation[9]{};
   float position[3]{};
   float size[3]{};
   std::memcpy(rotation, block + (kPrimitiveCFrame - kBlockStart), sizeof(rotation));
   std::memcpy(position, block + (kPrimitivePosition - kBlockStart), sizeof(position));
   std::memcpy(size, block + (kPrimitiveSize - kBlockStart), sizeof(size));

   if (!(size[0] > 0.0f && size[1] > 0.0f && size[2] > 0.0f)) return;
   if (!(size[0] < 4096.0f && size[1] < 4096.0f && size[2] < 4096.0f)) return;

   const int nx = steps_for(size[0]);
   const int ny = steps_for(size[1]);
   const int nz = steps_for(size[2]);
   const float dx = size[0] / static_cast<float>(nx);
   const float dy = size[1] / static_cast<float>(ny);
   const float dz = size[2] / static_cast<float>(nz);
   const float radius = std::max(0.5f, std::min(0.5f * std::max({dx, dy, dz}), 6.0f));

   for (int iz = 0; iz < nz; ++iz) {
      for (int iy = 0; iy < ny; ++iy) {
         for (int ix = 0; ix < nx; ++ix) {
            const float localX = (ix + 0.5f) * dx - size[0] * 0.5f;
            const float localY = (iy + 0.5f) * dy - size[1] * 0.5f;
            const float localZ = (iz + 0.5f) * dz - size[2] * 0.5f;

            ScenePoint point{};
            point.x = position[0] + rotation[0] * localX + rotation[1] * localY + rotation[2] * localZ;
            point.y = position[1] + rotation[3] * localX + rotation[4] * localY + rotation[5] * localZ;
            point.z = position[2] + rotation[6] * localX + rotation[7] * localY + rotation[8] * localZ;
            point.radius = radius;
            points->push_back(point);
         }
      }
   }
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
   cache_.clear();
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

   ++generation_;
   std::vector<std::uintptr_t> pointers(static_cast<std::size_t>(std::min(kPointerChunk, count)));
   std::vector<ScenePoint> scratch;

   for (std::uint64_t offset = 0; offset < count; offset += kPointerChunk) {
      const std::uint64_t batch = std::min(kPointerChunk, count - offset);
      // One read for a whole run of pointers instead of one per part.
      if (!reader_->read(static_cast<std::uintptr_t>(begin) + offset * sizeof(std::uintptr_t),
             pointers.data(), static_cast<std::size_t>(batch) * sizeof(std::uintptr_t))) continue;

      for (std::uint64_t index = 0; index < batch; ++index) {
         if (points->size() >= kMaxSamples) break;
         const std::uintptr_t primitive = pointers[static_cast<std::size_t>(index)];
         if (primitive < kMinAddress || primitive >= kMaxAddress) continue;

         auto cached = cache_.find(primitive);
         if (cached != cache_.end() && cached->second.anchored) {
            // Anchored parts cannot move: reuse what was sampled the first time
            // they were seen, which is what keeps a 40 000 part place cheap.
            cached->second.generation = generation_;
            const std::size_t room = kMaxSamples - points->size();
            const std::size_t take = std::min(room, cached->second.points.size());
            points->insert(points->end(), cached->second.points.begin(),
               cached->second.points.begin() + static_cast<std::ptrdiff_t>(take));
            continue;
         }

         unsigned char block[kBlockBytes]{};
         if (!reader_->read(primitive + kBlockStart, block, sizeof(block))) continue;

         scratch.clear();
         sample_part(block, &scratch);
         if (scratch.empty()) {
            cache_.erase(primitive);
            continue;
         }
         const std::size_t room = kMaxSamples - points->size();
         const std::size_t take = std::min(room, scratch.size());
         points->insert(points->end(), scratch.begin(), scratch.begin() + static_cast<std::ptrdiff_t>(take));

         // Unanchored parts move, so nothing about them is worth remembering —
         // the entry is refreshed below only to keep the generation tidy.
         CachedPrimitive entry;
         entry.anchored = (block[kPrimitiveFlags - kBlockStart] & kAnchoredFlag) != 0;
         entry.generation = generation_;
         if (entry.anchored) entry.points = scratch;
         cache_[primitive] = std::move(entry);
      }
   }

   // Drop parts that left the world, otherwise a streaming place grows this map
   // until the process runs out of memory.
   if (cache_.size() > count + 1024) {
      for (auto it = cache_.begin(); it != cache_.end();) {
         it = it->second.generation == generation_ ? std::next(it) : cache_.erase(it);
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
