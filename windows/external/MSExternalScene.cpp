#include "MSExternalScene.h"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace prismshade::windows {
namespace {

// windows/generated/offsets.h for client build version-4ea8e85481e34f46.
constexpr std::uintptr_t kVisualEnginePointer = 0x8a11808;
constexpr std::uintptr_t kFakeDataModelPointer = 0x8f8e968;
constexpr std::uintptr_t kFakeDataModelRealDataModel = 0x1f8;
constexpr std::uintptr_t kDataModelWorkspace = 0x168;
constexpr std::uintptr_t kDataModelPlaceId = 0x1a0;
constexpr std::uintptr_t kVisualEngineViewMatrix = 0x1b0;
constexpr std::uintptr_t kVisualEngineDimensions = 0xb10;
constexpr std::uintptr_t kWorkspaceWorld = 0x3f8;
constexpr std::uintptr_t kWorldPrimitives = 0x2a0;
// Primitive CFrame and Position did not resolve on this build even with a place
// loaded, so the previous build's rows are carried and the dumper's "properties
// still hidden" count is the signal to re-run it from inside a live place.  Only
// the raster fallback reads these; the shared-surface route takes real depth.
constexpr std::uintptr_t kPrimitivePosition = 0xd4;
constexpr std::uintptr_t kPrimitiveSize = 0x1c4;
constexpr std::uintptr_t kPrimitiveCFrame = 0xb0;
constexpr std::uintptr_t kPrimitiveFlags = 0x1be;
constexpr unsigned kAnchoredFlag = 0x2;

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

// Turns one part's block into a box.  A part with no volume cannot occlude
// anything, so it is dropped rather than rasterised as a sliver.
bool read_box(const unsigned char *block, SceneBox *box)
{
   std::memcpy(box->rotation, block + (kPrimitiveCFrame - kBlockStart), sizeof(box->rotation));
   std::memcpy(box->center, block + (kPrimitivePosition - kBlockStart), sizeof(box->center));
   std::memcpy(box->size, block + (kPrimitiveSize - kBlockStart), sizeof(box->size));

   for (int axis = 0; axis < 3; ++axis) {
      if (!(box->size[axis] > 0.0f && box->size[axis] < 4096.0f)) return false;
      if (!std::isfinite(box->center[axis])) return false;
   }
   for (float value : box->rotation) {
      if (!std::isfinite(value)) return false;
   }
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

bool ExternalScene::sample(std::vector<SceneBox> *boxes, float worldToClip[16],
   std::wstring *stage)
{
   if (reader_ == nullptr || boxes == nullptr || worldToClip == nullptr) return false;
   boxes->clear();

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
      begin_ = begin;
      end_ = end;
      range_ = 0;
      if (stage != nullptr) *stage = L"empty-world";
      return false;
   }

   begin_ = begin;
   end_ = end;
   range_ = (end - begin) / sizeof(std::uintptr_t);

   std::uint64_t count = range_;
   count = std::min(count, kMaxPrimitives);

   ++generation_;
   partsSeen_ = 0;
   anchoredSeen_ = 0;
   cacheHits_ = 0;
   std::vector<std::uintptr_t> pointers(static_cast<std::size_t>(std::min(kPointerChunk, count)));

   for (std::uint64_t offset = 0; offset < count; offset += kPointerChunk) {
      if (boxes->size() >= kMaxPrimitives) break;
      const std::uint64_t batch = std::min(kPointerChunk, count - offset);
      // One read for a whole run of pointers instead of one per part.
      const std::uintptr_t batchAddress = static_cast<std::uintptr_t>(begin) + offset * sizeof(std::uintptr_t);
      if (!reader_->read(batchAddress, pointers.data(), static_cast<std::size_t>(batch) * sizeof(std::uintptr_t))) {
         // A batch that straddles an unmapped page must not swallow the rest of
         // the list: fall back to element reads so a run is trimmed, not lost.
         for (std::uint64_t index = 0; index < batch; ++index) {
            std::uint64_t value = 0;
            pointers[static_cast<std::size_t>(index)] = reader_->read(
               batchAddress + index * sizeof(std::uintptr_t), &value, sizeof(value)) ? value : 0;
         }
      }

      for (std::uint64_t index = 0; index < batch; ++index) {
         const std::uintptr_t primitive = pointers[static_cast<std::size_t>(index)];
         if (primitive < kMinAddress || primitive >= kMaxAddress) continue;

         ++partsSeen_;
         auto cached = cache_.find(primitive);
         if (cached != cache_.end() && cached->second.anchored) {
            ++cacheHits_;
            // Anchored parts cannot move: reuse the box read the first time they
            // were seen, which is what keeps a 40 000 part place cheap.
            cached->second.generation = generation_;
            boxes->push_back(cached->second.box);
            continue;
         }

         unsigned char block[kBlockBytes]{};
         if (!reader_->read(primitive + kBlockStart, block, sizeof(block))) continue;

         CachedPrimitive entry;
         if (!read_box(block, &entry.box)) {
            cache_.erase(primitive);
            continue;
         }
         entry.anchored = (block[kPrimitiveFlags - kBlockStart] & kAnchoredFlag) != 0;
         entry.generation = generation_;
         if (entry.anchored) ++anchoredSeen_;
         boxes->push_back(entry.box);
         cache_[primitive] = entry;
      }
   }

   // Drop parts that left the world, otherwise a streaming place grows this map
   // until the process runs out of memory.
   if (cache_.size() > count + 1024) {
      for (auto it = cache_.begin(); it != cache_.end();) {
         it = it->second.generation == generation_ ? std::next(it) : cache_.erase(it);
      }
   }

   if (boxes->empty()) {
      if (stage != nullptr) *stage = L"no-primitives";
      return false;
   }
   if (stage != nullptr) *stage = L"sampled";
   return true;
}

}
