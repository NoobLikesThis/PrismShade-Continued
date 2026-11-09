#pragma once

// Finds the frame's sky pass from the call sites of PSSetShader.
//
// Outside the client there is no way to ask "is a depth view bound right now?",
// and at Present the answer is almost always no.  Mid-frame it is bound, but
// only for part of the frame.  The sky pass is the useful window: it runs after
// the opaque geometry, so the main depth-stencil already holds real scene
// depth, and the engine sets a dense burst of pixel shaders from one small
// region of its own code while drawing it.
//
// That burst is the signature this finds: many *distinct* call sites inside a
// few pages of one module, close together in time.  Ordinary draws scatter
// their PSSetShader calls across the whole module, so a tight cluster of
// distinct sites is what separates the sky setup from everything else.
//
// The logic is deliberately pure: no D3D, no clock, no globals.  The caller
// feeds it observations and asks whether the current call should be sampled.

#include <cstddef>
#include <cstdint>

namespace prismshade::windows {

// Where one PSSetShader call came from, plus the moment it was seen.
struct ShaderCallSite {
   std::uintptr_t module = 0;   // module base the caller lives in
   std::uint32_t rva = 0;       // caller's offset inside that module
   std::uint64_t milliseconds = 0;
};

class SkyCluster {
public:
   // How wide the window of call sites is, in bytes of code. 16 KB covers
   // SetupAtlas/DrawEnv and the small helpers they call directly; a whole
   // module's draw code spans megabytes, so it cannot be confused with this.
   static constexpr std::uint32_t kWindowBytes = 16u * 1024u;
   // Distinct call sites inside the window before it counts as the burst.
   static constexpr unsigned kDistinctSites = 6;
   // The burst has to be tight in time as well as in space: a sky pass sets
   // these shaders within a few frames of each other.
   static constexpr std::uint64_t kBurstMilliseconds = 400;
   // A cluster keeps its status this long after its last observation.
   static constexpr std::uint64_t kHoldMilliseconds = 2000;
   // Sampling cadence while the cluster is active, so a fast sky pass does not
   // copy the depth surface once per draw call.
   static constexpr std::uint64_t kSampleMilliseconds = 16;

   void reset();

   // Records one call and reports whether this call is the moment to sample:
   // true at most once per kSampleMilliseconds, and only from the cluster the
   // burst was seen in.
   bool observe(const ShaderCallSite &site);

   // True while a burst is considered live (for logging and tests).
   bool active(std::uint64_t now) const;

private:
   static constexpr std::size_t kHistory = 192;
   struct Entry {
      std::uintptr_t module = 0;
      std::uint32_t rva = 0;
      std::uint64_t milliseconds = 0;
   };

   // Distinct sites inside [host - kWindowBytes, host] on one module.
   unsigned distinct_around(std::uintptr_t module, std::uint32_t host, bool countNewest) const;

   Entry history_[kHistory]{};
   std::size_t count_ = 0;
   std::size_t next_ = 0;
   // The window that last qualified: its low edge and module.
   std::uintptr_t activeModule_ = 0;
   std::uint32_t activeLow_ = 0;
   std::uint32_t activeHigh_ = 0;
   std::uint64_t activeSeen_ = 0;
   std::uint64_t lastSample_ = 0;
   bool sampled_ = false;
};

}
