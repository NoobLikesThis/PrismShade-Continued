#pragma once

// MSProtect — build-time string and constant protection.
//
// Strings and integer constants are stored encrypted in the binary and decoded
// on use. The build step lives in tools/msprotect.py; it scans the sources for
// MS_STR / MS_IMM uses, encrypts every value with a per-build ChaCha20 key and
// writes MSProtectData.h beside this header.
//
// What this is: a static-analysis speed bump. It removes readable strings and
// offset tables from .rdata, which is what a competitor reads first when they
// open the binary in a disassembler.
//
// What this is not: secrecy. The key ships in the binary because the program
// must decode its own data. Anyone with a debugger and ten minutes can recover
// every value at runtime. Do not put a secret here that must stay secret from
// the person running the program — API keys, signing keys and passwords belong
// on the server.
//
// Usage:
//   1. Build with -DMS_PROTECT_ENABLED=1 after running tools/msprotect.py.
//   2. Replace leaked literals:   log(MS_STR(0x1001, "license expired"));
//   3. Replace leaked constants:  addr + MS_IMM(0x2001, 0x2a7b4c);
//
// When MS_PROTECT_ENABLED is not defined the macros expand to the original
// literal, so debug builds, editor tooling and the portable macOS/Linux test
// runs all behave exactly as before.

#include <cstddef>
#include <cstdint>
#include <cstring>

#ifndef MS_PROTECT_ENABLED
#define MS_PROTECT_ENABLED 0
#endif

#if MS_PROTECT_ENABLED && !defined(__has_include)
#error "MS_PROTECT_ENABLED needs __has_include to locate MSProtectData.h"
#endif

#if MS_PROTECT_ENABLED && !__has_include("MSProtectData.h")
#error "MS_PROTECT_ENABLED is set but MSProtectData.h is missing: run tools/msprotect.py generate"
#endif

#if MS_PROTECT_ENABLED
#include "MSProtectData.h"
#endif

namespace prismshade::windows::protect {

namespace detail {

using id_type = std::uint64_t;

// ---------------------------------------------------------------- primitives

inline void secure_zero(void *data, std::size_t size) noexcept
{
   volatile unsigned char *bytes = static_cast<volatile unsigned char *>(data);
   while (size-- != 0) {
      *bytes++ = 0;
   }
}

inline std::uint32_t rotate_left(std::uint32_t value, unsigned int amount) noexcept
{
   return static_cast<std::uint32_t>((value << amount) | (value >> (32u - amount)));
}

inline std::uint32_t load_le32(const std::uint8_t *bytes) noexcept
{
   return static_cast<std::uint32_t>(bytes[0]) | (static_cast<std::uint32_t>(bytes[1]) << 8) |
          (static_cast<std::uint32_t>(bytes[2]) << 16) | (static_cast<std::uint32_t>(bytes[3]) << 24);
}

inline void store_le32(std::uint8_t *bytes, std::uint32_t value) noexcept
{
   bytes[0] = static_cast<std::uint8_t>(value & 0xffu);
   bytes[1] = static_cast<std::uint8_t>((value >> 8) & 0xffu);
   bytes[2] = static_cast<std::uint8_t>((value >> 16) & 0xffu);
   bytes[3] = static_cast<std::uint8_t>((value >> 24) & 0xffu);
}

// ---------------------------------------------------------------- chacha20

inline void quarter_round(std::uint32_t &a, std::uint32_t &b, std::uint32_t &c, std::uint32_t &d) noexcept
{
   a = static_cast<std::uint32_t>(a + b);
   d = rotate_left(d ^ a, 16);
   c = static_cast<std::uint32_t>(c + d);
   b = rotate_left(b ^ c, 12);
   a = static_cast<std::uint32_t>(a + b);
   d = rotate_left(d ^ a, 8);
   c = static_cast<std::uint32_t>(c + d);
   b = rotate_left(b ^ c, 7);
}

inline void chacha20_block(const std::uint32_t input[16], std::uint8_t output[64]) noexcept
{
   std::uint32_t state[16];
   for (int index = 0; index < 16; ++index) {
      state[index] = input[index];
   }
   for (int round = 0; round < 10; ++round) {
      quarter_round(state[0], state[4], state[8], state[12]);
      quarter_round(state[1], state[5], state[9], state[13]);
      quarter_round(state[2], state[6], state[10], state[14]);
      quarter_round(state[3], state[7], state[11], state[15]);
      quarter_round(state[0], state[5], state[10], state[15]);
      quarter_round(state[1], state[6], state[11], state[12]);
      quarter_round(state[2], state[7], state[8], state[13]);
      quarter_round(state[3], state[4], state[9], state[14]);
   }
   for (int index = 0; index < 16; ++index) {
      store_le32(output + index * 4, static_cast<std::uint32_t>(state[index] + input[index]));
   }
}

inline void chacha20_xor(const std::uint8_t key[32], const std::uint8_t nonce[12], std::uint32_t counter,
   const std::uint8_t *input, std::uint8_t *output, std::size_t size) noexcept
{
   std::uint32_t state[16];
   state[0] = 0x61707865u;
   state[1] = 0x3320646eu;
   state[2] = 0x79622d32u;
   state[3] = 0x6b206574u;
   for (int index = 0; index < 8; ++index) {
      state[4 + index] = load_le32(key + index * 4);
   }
   state[12] = counter;
   for (int index = 0; index < 3; ++index) {
      state[13 + index] = load_le32(nonce + index * 4);
   }

   std::uint8_t block[64];
   std::size_t offset = 0;
   while (offset < size) {
      chacha20_block(state, block);
      const std::size_t chunk = (size - offset) < 64 ? (size - offset) : 64;
      for (std::size_t index = 0; index < chunk; ++index) {
         output[offset + index] = static_cast<std::uint8_t>(input[offset + index] ^ block[index]);
      }
      state[12] = static_cast<std::uint32_t>(state[12] + 1);
      offset += chunk;
   }
   secure_zero(block, sizeof(block));
   secure_zero(state, sizeof(state));
}

// ---------------------------------------------------------------- key material

#if MS_PROTECT_ENABLED

inline std::uint8_t key_layer(std::size_t index) noexcept
{
   return static_cast<std::uint8_t>((0xa5u + index * 31u) & 0xffu);
}

inline void build_key(std::uint8_t key[32]) noexcept
{
   for (std::size_t index = 0; index < 32; ++index) {
      key[index] = static_cast<std::uint8_t>(generated::kKey[index] ^ generated::kKeyMask[index] ^ key_layer(index));
   }
}

inline const generated::RawEntry *find_entry(id_type id) noexcept
{
   std::size_t low = 0;
   std::size_t high = generated::kEntryCount;
   while (low < high) {
      const std::size_t middle = low + (high - low) / 2;
      if (generated::kEntries[middle].id < id) {
         low = middle + 1;
      } else {
         high = middle;
      }
   }
   if (low < generated::kEntryCount && generated::kEntries[low].id == id) return &generated::kEntries[low];
   return nullptr;
}

// Decodes an entry into `output`. Returns the decoded length, or 0 when the
// entry is missing or does not fit. `output` is always NUL terminated on
// success. The caller owns zeroing `output` when the value is sensitive.
inline std::size_t decode(id_type id, char *output, std::size_t capacity) noexcept
{
   if (output == nullptr || capacity == 0) return 0;
   const generated::RawEntry *entry = find_entry(id);
   if (entry == nullptr) return 0;
   const std::size_t length = entry->length;
   if (length + 1 > capacity) return 0;

   const std::uint8_t *record = generated::kBlob + entry->offset;
   std::uint8_t key[32];
   build_key(key);
   chacha20_xor(key, record, 0, record + 12, reinterpret_cast<std::uint8_t *>(output), length);
   secure_zero(key, sizeof(key));
   output[length] = '\0';
   return length;
}

template <id_type Id, std::size_t Capacity>
inline const char *string_literal() noexcept
{
   static thread_local char decoded[Capacity]{};
   if (decode(Id, decoded, Capacity) == 0) {
      decoded[0] = '\0';
   }
   return decoded;
}

template <id_type Id>
inline std::uint64_t immediate() noexcept
{
   // One spare byte: decode always terminates its output.
   char bytes[sizeof(std::uint64_t) + 1]{};
   if (decode(Id, bytes, sizeof(bytes)) != sizeof(std::uint64_t)) return 0;
   std::uint64_t value = 0;
   for (int index = 7; index >= 0; --index) {
      value = (value << 8) | static_cast<std::uint8_t>(bytes[index]);
   }
   secure_zero(bytes, sizeof(bytes));
   return value;
}

// Wide strings are stored as UTF-16LE, which is what wchar_t is on Windows.
// The template is still compiled on the portable checks, so guard the shape
// rather than the platform.
template <id_type Id, std::size_t Capacity>
inline const wchar_t *wide_literal() noexcept
{
   static_assert(sizeof(wchar_t) == 2, "MS_WSTR requires a 2-byte wchar_t (Windows)");
   static thread_local wchar_t decoded[Capacity]{};
   const std::size_t bytes = static_cast<std::size_t>(Capacity) * sizeof(wchar_t);
   if (decode(Id, reinterpret_cast<char *>(decoded), bytes) == 0) {
      decoded[0] = L'\0';
   }
   return decoded;
}

#else

template <id_type, std::size_t>
inline const char *string_literal() noexcept
{
   return "";
}

template <id_type>
inline std::uint64_t immediate() noexcept
{
   return 0;
}

template <id_type, std::size_t>
inline const wchar_t *wide_literal() noexcept
{
   return L"";
}

#endif

} // namespace detail

// Returns the per-build watermark. It is embedded encrypted and is the value a
// leaked binary can be traced back to (build id, customer id, or both).
inline const char *build_tag() noexcept
{
#if MS_PROTECT_ENABLED
   static thread_local char tag[17]{};
   if (detail::decode(generated::kBuildTagId, tag, sizeof(tag)) == 0) {
      tag[0] = '\0';
   }
   return tag;
#else
   return "";
#endif
}

} // namespace prismshade::windows::protect

// MS_STR(id, "literal") — a context-sensitive string that never appears in the
// binary. The result points at a thread-local buffer owned by the call site, so
// it stays valid until that same call site runs again. Do not hold it across a
// call that re-enters the same macro expansion.
#if MS_PROTECT_ENABLED
#define MS_STR(id, literal)                                                                                            \
   (::prismshade::windows::protect::detail::string_literal<                                                           \
      static_cast<::prismshade::windows::protect::detail::id_type>(id), sizeof(literal)>())
#else
#define MS_STR(id, literal) (literal)
#endif

// MS_IMM(id, value) — an integer constant stored encrypted. `value` is read by
// tools/msprotect.py at build time and is not present in the binary when
// protection is on. It must be a plain integer literal.
#if MS_PROTECT_ENABLED
#define MS_IMM(id, value)                                                                                              \
   (::prismshade::windows::protect::detail::immediate<static_cast<::prismshade::windows::protect::detail::id_type>(id)>())
#else
#define MS_IMM(id, value) (value)
#endif

// MS_WSTR(id, L"literal") — the wide-string equivalent of MS_STR. The value is
// stored as UTF-16LE, which matches wchar_t on Windows. Use it for pipe names,
// registry paths and window classes; do not use it during static
// initialisation, where the generated table may not be ready yet.
#if MS_PROTECT_ENABLED
#define MS_WSTR(id, literal)                                                                                           \
   (::prismshade::windows::protect::detail::wide_literal<                                                              \
      static_cast<::prismshade::windows::protect::detail::id_type>(id), sizeof(literal) / sizeof(wchar_t)>())
#else
#define MS_WSTR(id, literal) (literal)
#endif
