#pragma once

#include <cstdint>
#include <string>

// The machine's load for the Performance page: processor, graphics and
// memory use, for the whole system, the game and the overlay. A thread of
// its own samples once a second, and only while the page asks for it, since
// reading the graphics engines' counters can take several milliseconds.
namespace prismshade::menu {

// A value below zero is one that could not be read.
struct SystemSnapshot {
   bool sampled = false;
   std::string cpu_name;
   std::string gpu_name;
   double cpu_percent = -1.0;
   double game_cpu_percent = -1.0;
   double overlay_cpu_percent = -1.0;
   double gpu_percent = -1.0;
   double game_gpu_percent = -1.0;
   double overlay_gpu_percent = -1.0;
   double gpu_memory_used = -1.0;
   double gpu_memory_total = -1.0;
   double memory_used = -1.0;
   double memory_total = -1.0;
   double game_memory = -1.0;
   double overlay_memory = -1.0;
};

// Asks for samples for the next couple of seconds; `game_process` is the
// game's process id, zero when there is none. The first call starts the
// sampling thread.
void request_system_stats(std::uint32_t game_process);

// The latest sample.
SystemSnapshot system_stats();

// Lets the sampling thread finish. It holds a reference to the add-on until
// it does, so this never waits for it.
void stop_system_stats();

}
