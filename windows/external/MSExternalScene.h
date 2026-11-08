#pragma once

// Reads the scene a depth pass needs, from outside the process.
//
// Chain, all read-only through the external reader:
//   module + FakeDataModel pointer -> RealDataModel -> Workspace -> World
//   World.Primitives (vector<Primitive*>) -> each Primitive's CFrame and size
//   VisualEngine.ViewMatrix (combined world-to-clip)
//
// The RVAs below come from windows/generated/offsets.h, produced by
// tools/build/dumper.  A client update moves them; open() refuses a pointer that
// falls outside the image so a stale table fails loudly instead of reading junk.

#include "MSDepthRaster.h"
#include "MSExternalReader.h"

#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>

namespace prismshade::windows {

// Everything one part contributes to the depth pass: where it is, how it is
// turned and how big it is.  Anchored parts cannot move, so their entry is
// reused every frame instead of being re-read: a place with tens of thousands
// of parts otherwise spends its whole frame in ReadProcessMemory.
struct CachedPrimitive {
   SceneBox box;
   bool anchored = false;
   std::uint64_t generation = 0;
};

class ExternalScene {
public:
   bool open(ExternalReader &reader, std::wstring *stage = nullptr);

   // Fills the scene's part boxes and the current camera matrix.  Empty
   // geometry is a normal state (menu screen), so callers fall back rather than
   // fail.
   bool sample(std::vector<SceneBox> *boxes, float worldToClip[16],
      std::wstring *stage = nullptr);

   // Render target size the game is drawing at.  Depth must match the colour
   // frame or the overlay refuses to pair them, so this sizes the raster.
   bool viewport(std::uint32_t *width, std::uint32_t *height);

   std::uintptr_t data_model() const { return dataModel_; }

   // Zero while the client sits on its menus; the place id otherwise.
   std::int64_t place_id() const { return placeId_; }

private:
   ExternalReader *reader_ = nullptr;
   std::uintptr_t base_ = 0;
   std::uintptr_t visualEngine_ = 0;
   std::uintptr_t dataModel_ = 0;
   std::uintptr_t workspace_ = 0;
   std::int64_t placeId_ = 0;
   std::unordered_map<std::uintptr_t, CachedPrimitive> cache_;
   std::uint64_t generation_ = 0;
   // Per-frame counters the host logs, so a cache that stops paying is visible.
   unsigned partsSeen_ = 0;
   unsigned anchoredSeen_ = 0;
   unsigned cacheHits_ = 0;
   // The primitive vector as read this frame: begin, end and the element count
   // the pointer range implies before the safety clamp.
   std::uint64_t begin_ = 0;
   std::uint64_t end_ = 0;
   std::uint64_t range_ = 0;

public:
   unsigned last_parts() const { return partsSeen_; }
   unsigned last_anchored() const { return anchoredSeen_; }
   unsigned last_hits() const { return cacheHits_; }
   std::uint64_t last_begin() const { return begin_; }
   std::uint64_t last_end() const { return end_; }
   std::uint64_t last_range() const { return range_; }
};

}
