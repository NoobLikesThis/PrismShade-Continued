#pragma once

// Reads the scene a depth pass needs, from outside the process.
//
// Chain, all read-only through the external reader:
//   module + FakeDataModel pointer -> RealDataModel -> Workspace -> World
//   World.Primitives (vector<Primitive*>) -> each Primitive's position and size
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

// Sampled world-space points for one primitive.  Anchored parts cannot move, so
// their samples are reused every frame instead of being re-read and re-walked:
// a place with tens of thousands of parts otherwise spends its whole frame in
// ReadProcessMemory.  Unanchored parts are rebuilt each frame because they do.
struct CachedPrimitive {
   std::vector<ScenePoint> points;
   bool anchored = false;
   std::uint64_t generation = 0;
};

class ExternalScene {
public:
   bool open(ExternalReader &reader, std::wstring *stage = nullptr);

   // Fills world-space points and the current camera matrix.  Empty geometry is
   // a normal state (menu screen), so callers fall back rather than fail.
   bool sample(std::vector<ScenePoint> *points, float worldToClip[16],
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
};

}
