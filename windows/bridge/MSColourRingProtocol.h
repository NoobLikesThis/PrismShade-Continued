#pragma once

#include <dxgi.h>

#include <cstdint>

namespace psring {

// DXGI_PRESENT_TEST validates a Present without queueing a frame and can still
// return S_OK.  Only a real successful Present completes a colour frame.
inline bool completed_present(std::int32_t result, std::uint32_t flags)
{
   return result == S_OK && (flags & DXGI_PRESENT_TEST) == 0;
}

// D3D11 flip-discard never advances beyond buffer zero and refuses GetBuffer on
// nonzero indices.  The completed frame is addressable only on flip-sequential.
inline bool presented_buffer_index(DXGI_SWAP_EFFECT effect, std::uint32_t bufferCount,
   std::uint32_t currentIndex, std::uint32_t &presentedIndex)
{
   if (effect != DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL
      || bufferCount < 2 || currentIndex >= bufferCount) return false;
   presentedIndex = currentIndex == 0 ? bufferCount - 1 : currentIndex - 1;
   return true;
}

} // namespace psring
