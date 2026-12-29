#include "MSSkyCluster.h"

namespace prismshade::windows {

void SkyCluster::reset()
{
   count_ = 0;
   next_ = 0;
   activeModule_ = 0;
   activeLow_ = 0;
   activeHigh_ = 0;
   activeSeen_ = 0;
   lastSample_ = 0;
   sampled_ = false;
}

unsigned SkyCluster::distinct_around(std::uintptr_t module, std::uint32_t host, bool countNewest) const
{
   // The newest observation is the candidate itself, so it is only counted when
   // the caller stores it first; the caller decides by passing countNewest.
   (void)countNewest;
   const std::uint32_t low = host > kWindowBytes ? host - kWindowBytes : 0;
   // Runs for every PSSetShader call, so dedupe against the handful of distinct
   // sites collected so far instead of rescanning the whole history per entry.
   std::uint32_t seen[kDistinctSites]{};
   unsigned distinct = 0;
   for (std::size_t index = 0; index < count_; ++index) {
      const Entry &entry = history_[index];
      if (entry.module != module) continue;
      if (entry.rva < low || entry.rva > host) continue;
      // Count distinct RVAs, not observations: one site hammering the same
      // shader is a loop, not a burst of different shaders.
      bool known = false;
      for (unsigned other = 0; other < distinct; ++other) {
         if (seen[other] == entry.rva) {
            known = true;
            break;
         }
      }
      if (!known) {
         seen[distinct++] = entry.rva;
         if (distinct >= kDistinctSites) return distinct;
      }
   }
   return distinct;
}

bool SkyCluster::active(std::uint64_t now) const
{
   return activeModule_ != 0 && now >= activeSeen_ && now - activeSeen_ <= kHoldMilliseconds;
}

bool SkyCluster::observe(const ShaderCallSite &site)
{
   history_[next_] = Entry{site.module, site.rva, site.milliseconds};
   next_ = (next_ + 1) % kHistory;
   if (count_ < kHistory) ++count_;

   const unsigned distinct = distinct_around(site.module, site.rva, true);
   if (distinct >= kDistinctSites) {
      // Widen the recorded window as the burst grows so the whole sky pass is
      // covered, not just the sub-range of the first qualifying call.
      if (activeModule_ != site.module || activeSeen_ == 0) {
         // A new burst covers its whole window, not just the call that opened
         // it: the other sites of the pass arrive on the following calls and
         // they sit below this RVA as often as above it.
         activeLow_ = site.rva > kWindowBytes ? site.rva - kWindowBytes : 0;
         activeHigh_ = site.rva;
         activeModule_ = site.module;
      } else {
         const std::uint32_t low = site.rva > kWindowBytes ? site.rva - kWindowBytes : 0;
         if (low < activeLow_) activeLow_ = low;
         if (site.rva > activeHigh_) activeHigh_ = site.rva;
      }
      activeSeen_ = site.milliseconds;
   }

   if (!active(site.milliseconds)) return false;
   if (site.module != activeModule_) return false;
   if (site.rva < activeLow_ || site.rva > activeHigh_ + kWindowBytes) return false;

   // Sampling is paced: the copy itself is cheap, but once per draw call is
   // still hundreds of copies a frame.
   if (sampled_ && site.milliseconds >= lastSample_
      && site.milliseconds - lastSample_ < kSampleMilliseconds) {
      return false;
   }
   lastSample_ = site.milliseconds;
   sampled_ = true;
   return true;
}

}
