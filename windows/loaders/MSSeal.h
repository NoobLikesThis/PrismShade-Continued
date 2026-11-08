#pragma once

// Sealed payload support for the manual mapper.
//
// The shipped PrismShadeRuntime.dll is not a PE file on disk: `tools/harden/
// seal.py` writes "PSLD" + version + nonce + length + the image xored with a
// xorshift64 keystream seeded from the key below and the nonce.  A reader with
// the kit has no PE to parse, no strings to grep and no export names to read
// until the image exists in memory, and it only exists there for as long as the
// process runs.
//
// The matching recovery key is committed at tools/harden/keys/runtime.key, so
// the payload can be unsealed again with:
//     python tools/harden/seal.py --unseal PrismShadeRuntime.dll
//
// Keystream and format must stay byte-identical to that script.

#include <cstdint>
#include <cstring>
#include <vector>

namespace prismshade::windows {

inline constexpr std::uint8_t kPayloadKey[32] = {
   0x17, 0x41, 0x55, 0x5F, 0xC1, 0xB8, 0x7E, 0x69,
   0xF4, 0xC1, 0xEC, 0x79, 0xC6, 0xEF, 0xDB, 0xB8,
   0x34, 0xD3, 0x21, 0x5A, 0x0B, 0xE4, 0x1B, 0x47,
   0x4C, 0x9F, 0x39, 0x2D, 0xA7, 0x95, 0xAF, 0xAC,
};

inline constexpr std::uint8_t kSealMagic[4] = { 'P', 'S', 'L', 'D' };
inline constexpr std::uint32_t kSealVersion = 1;
inline constexpr std::size_t kSealHeaderBytes = 20;   // magic + version + nonce + size

namespace detail {

inline std::uint64_t seal_seed(std::uint64_t nonce)
{
   std::uint64_t state = 0xCBF29CE484222325ULL;
   constexpr std::uint64_t prime = 0x100000001B3ULL;
   for (std::uint8_t byte : kPayloadKey) state = (state ^ byte) * prime;
   for (int shift = 0; shift < 64; shift += 8)
      state = (state ^ ((nonce >> shift) & 0xFF)) * prime;
   return state;
}

} // namespace detail

// True when the buffer starts with the seal header, i.e. it was unsealed here
// and the caller can treat it as an image.  A plain PE is left untouched and
// also returns true; a malformed seal returns false so the mapper refuses it
// rather than parsing garbage as headers.
inline bool unseal_payload(std::vector<std::uint8_t> &image)
{
   if (image.size() < kSealHeaderBytes) return false;
   if (std::memcmp(image.data(), kSealMagic, sizeof(kSealMagic)) != 0) return true;

   std::uint32_t version = 0;
   std::uint64_t nonce = 0;
   std::uint32_t size = 0;
   std::memcpy(&version, image.data() + 4, sizeof(version));
   std::memcpy(&nonce, image.data() + 8, sizeof(nonce));
   std::memcpy(&size, image.data() + 16, sizeof(size));
   if (version != kSealVersion) return false;
   if (size == 0 || size > 256U * 1024U * 1024U) return false;
   if (image.size() - kSealHeaderBytes < size) return false;

   std::uint64_t state = detail::seal_seed(nonce);
   for (std::uint32_t index = 0; index < size; ++index) {
      state ^= state << 13;
      state ^= state >> 7;
      state ^= state << 17;
      image[kSealHeaderBytes + index] ^= static_cast<std::uint8_t>(state & 0xFF);
   }
   image.resize(kSealHeaderBytes + size);
   image.erase(image.begin(), image.begin() + static_cast<std::ptrdiff_t>(kSealHeaderBytes));
   return true;
}

} // namespace prismshade::windows
