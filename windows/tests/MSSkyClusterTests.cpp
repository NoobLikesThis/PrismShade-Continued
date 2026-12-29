#include "../proxy/MSSkyCluster.h"

#include <cstdlib>
#include <iostream>

using namespace prismshade::windows;

static void require(bool value, const char *message)
{
   if (!value) {
      std::cerr << message << "\n";
      std::exit(1);
   }
}

static ShaderCallSite site(std::uintptr_t module, std::uint32_t rva, std::uint64_t ms)
{
   ShaderCallSite call{};
   call.module = module;
   call.rva = rva;
   call.milliseconds = ms;
   return call;
}

// Six distinct sites inside the window is the burst; five is not.
static void check_burst_threshold()
{
   SkyCluster cluster;
   bool fired = false;
   for (unsigned index = 0; index < 5; ++index) {
      fired = cluster.observe(site(0x1000, 0x8000 + index * 0x100, 1000)) || fired;
   }
   require(!fired, "Five distinct sites must not count as the sky pass");

   fired = cluster.observe(site(0x1000, 0x8000 + 5 * 0x100, 1000));
   require(fired, "The sixth distinct site must be the moment to sample");
}

// Repeating one site is a loop, not a burst of different shaders.
static void check_repeats_do_not_count()
{
   SkyCluster cluster;
   bool fired = false;
   for (unsigned index = 0; index < 32; ++index) {
      fired = cluster.observe(site(0x1000, 0x9000, 1000 + index)) || fired;
   }
   require(!fired, "One site called repeatedly must not count as a burst");
}

// Sites scattered across megabytes are ordinary draw traffic.
static void check_scatter_does_not_count()
{
   SkyCluster cluster;
   bool fired = false;
   for (unsigned index = 0; index < 24; ++index) {
      fired = cluster.observe(site(0x1000, 0x10000 + index * 0x40000, 1000 + index)) || fired;
   }
   require(!fired, "Scattered call sites must not count as a burst");
}

// A different module is a different code region.
static void check_module_is_part_of_the_key()
{
   SkyCluster cluster;
   bool fired = false;
   for (unsigned index = 0; index < 8; ++index) {
      fired = cluster.observe(site(0x2000 + index * 0x1000, 0x8000 + index * 0x100, 1000)) || fired;
   }
   require(!fired, "Sites in different modules must not cluster together");
}

// Sampling is paced, so a fast sky pass cannot copy the surface per draw call.
static void check_sampling_is_paced()
{
   SkyCluster cluster;
   unsigned samples = 0;
   std::uint64_t now = 1000;
   for (unsigned round = 0; round < 4; ++round) {
      for (unsigned index = 0; index < 8; ++index) {
         if (cluster.observe(site(0x1000, 0x8000 + index * 0x100, now))) ++samples;
      }
      now += 5;   // five milliseconds later: still inside the pacing window
   }
   require(samples >= 1, "A burst must sample at least once");
   require(samples <= 4, "Sampling must be paced, not once per observation");
}

// The cluster goes quiet when the burst stops.
static void check_cluster_expires()
{
   SkyCluster cluster;
   for (unsigned index = 0; index < 6; ++index) {
      cluster.observe(site(0x1000, 0x8000 + index * 0x100, 5000));
   }
   require(cluster.active(5000 + SkyCluster::kHoldMilliseconds),
      "The cluster must stay live inside its hold window");
   require(!cluster.active(5000 + SkyCluster::kHoldMilliseconds + 1),
      "The cluster must expire once its hold window passes");
}

// Repeats of a site already in the window do not count toward the threshold,
// even when they sit between distinct sites.
static void check_duplicates_count_once()
{
   SkyCluster cluster;
   bool fired = false;
   const std::uint32_t sites[] = {0x8000, 0x8100, 0x8000, 0x8200, 0x8300, 0x8400};
   for (std::uint32_t rva : sites) {
      fired = cluster.observe(site(0x1000, rva, 1000)) || fired;
   }
   require(!fired, "Five distinct sites with one repeat must not count as the sky pass");

   fired = cluster.observe(site(0x1000, 0x8500, 1000));
   require(fired, "The sixth distinct site must be the moment to sample");
}

int main()
{
   check_burst_threshold();
   check_repeats_do_not_count();
   check_scatter_does_not_count();
   check_module_is_part_of_the_key();
   check_sampling_is_paced();
   check_cluster_expires();
   check_duplicates_count_once();
   std::cout << "Sky-pass cluster controls passed\n";
}
