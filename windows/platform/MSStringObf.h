#pragma once

// Per-string keyed obfuscation for the literals that would otherwise be a
// fingerprint: module names, API names and export names sitting in .rdata.
//
// A single static key (the classic 0x55 / 0x3737 schemes) is one signature
// match away from de-anonymising the whole string table: find the decoder or
// the blob, XOR once, read every name back. Here the key is derived from the
// literal itself at compile time, so no two strings share a key and there is
// no shared decoder table to match against. Only the ciphertext reaches the
// binary; the plaintext exists for the length of one call.

#include <cstddef>
#include <cstdint>
#include <string>

namespace prismshade::windows {

namespace detail {

constexpr std::uint8_t obf_key(const char *data, std::size_t size)
{
   std::uint64_t hash = 1469598103934665603ULL;
   for (std::size_t i = 0; i < size; ++i) {
      hash ^= static_cast<std::uint8_t>(data[i]);
      hash *= 1099511628211ULL;
   }
   const auto key = static_cast<std::uint8_t>((hash >> 24) ^ hash);
   return key == 0 ? 0xA5 : key;
}

} // namespace detail

template<std::size_t N>
class ObfuscatedString {
public:
   constexpr ObfuscatedString(const char (&text)[N]) : key_(detail::obf_key(text, N - 1))
   {
      for (std::size_t i = 0; i + 1 < N; ++i)
         data_[i] = static_cast<char>(static_cast<std::uint8_t>(text[i])
            ^ static_cast<std::uint8_t>(key_ + i));
      data_[N - 1] = '\0';
   }

   std::string decode() const
   {
      std::string out(N - 1, '\0');
      for (std::size_t i = 0; i + 1 < N; ++i)
         out[i] = static_cast<char>(static_cast<std::uint8_t>(data_[i])
            ^ static_cast<std::uint8_t>(key_ + i));
      return out;
   }

   std::wstring decode_wide() const
   {
      const std::string narrow = decode();
      return std::wstring(narrow.begin(), narrow.end());
   }

private:
   char data_[N]{};
   std::uint8_t key_{};
};

} // namespace prismshade::windows

#define PS_OBF(text) (::prismshade::windows::ObfuscatedString<sizeof(text)>(text).decode())
#define PS_OBF_WIDE(text) (::prismshade::windows::ObfuscatedString<sizeof(text)>(text).decode_wide())
