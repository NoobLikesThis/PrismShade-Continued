#pragma once

#include <array>
#include <cstdint>

namespace prismshade::menu {

inline constexpr std::uint32_t kMenuGrainSize = 64;

// Fixed noise avoids temporal shimmer. Each runtime uploads this tile once.
inline std::array<std::uint32_t, kMenuGrainSize * kMenuGrainSize> make_menu_grain()
{
   std::array<std::uint32_t, kMenuGrainSize * kMenuGrainSize> pixels{};
   std::uint32_t seed = 0x6a09e667u;
   for (std::uint32_t &pixel : pixels) {
      seed ^= seed << 13;
      seed ^= seed >> 17;
      seed ^= seed << 5;
      std::uint32_t luminance = seed >> 24;
      pixel = 0xff000000u | luminance | (luminance << 8) | (luminance << 16);
   }
   return pixels;
}

}
