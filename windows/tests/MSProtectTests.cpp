// Portable checks for MSProtect. These run without the generated header, so
// they cover the unprotected path (macros expand to their arguments) and the
// ChaCha20 primitive itself. The encrypted path is covered by
// `python3 tools/msprotect.py selftest`, which compiles a fixture with real
// generated data.

#include "../platform/MSProtect.h"

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <cwchar>

namespace {

int failures = 0;

void require(bool condition, const char *what)
{
   if (!condition) {
      std::printf("FAIL %s\n", what);
      ++failures;
   }
}

// RFC 8439 section 2.3.2, the ChaCha20 block function.
void chacha20_block_matches_rfc8439()
{
   std::uint8_t key[32];
   for (int index = 0; index < 32; ++index) {
      key[index] = static_cast<std::uint8_t>(index);
   }
   const std::uint8_t nonce[12] = {0x00, 0x00, 0x00, 0x09, 0x00, 0x00, 0x00, 0x4a, 0x00, 0x00, 0x00, 0x00};
   const std::uint8_t expected[64] = {
      0x10, 0xf1, 0xe7, 0xe4, 0xd1, 0x3b, 0x59, 0x15, 0x50, 0x0f, 0xdd, 0x1f, 0xa3, 0x20, 0x71, 0xc4,
      0xc7, 0xd1, 0xf4, 0xc7, 0x33, 0xc0, 0x68, 0x03, 0x04, 0x22, 0xaa, 0x9a, 0xc3, 0xd4, 0x6c, 0x4e,
      0xd2, 0x82, 0x64, 0x46, 0x07, 0x9f, 0xaa, 0x09, 0x14, 0xc2, 0xd7, 0x05, 0xd9, 0x8b, 0x02, 0xa2,
      0xb5, 0x12, 0x9c, 0xd1, 0xde, 0x16, 0x4e, 0xb9, 0xcb, 0xd0, 0x83, 0xe8, 0xa2, 0x50, 0x3c, 0x4e,
   };

   std::uint32_t state[16];
   state[0] = 0x61707865u;
   state[1] = 0x3320646eu;
   state[2] = 0x79622d32u;
   state[3] = 0x6b206574u;
   for (int index = 0; index < 8; ++index) {
      const std::uint32_t word = static_cast<std::uint32_t>(key[index * 4]) |
                                 (static_cast<std::uint32_t>(key[index * 4 + 1]) << 8) |
                                 (static_cast<std::uint32_t>(key[index * 4 + 2]) << 16) |
                                 (static_cast<std::uint32_t>(key[index * 4 + 3]) << 24);
      state[4 + index] = word;
   }
   state[12] = 1;
   for (int index = 0; index < 3; ++index) {
      state[13 + index] = static_cast<std::uint32_t>(nonce[index * 4]) |
                          (static_cast<std::uint32_t>(nonce[index * 4 + 1]) << 8) |
                          (static_cast<std::uint32_t>(nonce[index * 4 + 2]) << 16) |
                          (static_cast<std::uint32_t>(nonce[index * 4 + 3]) << 24);
   }

   std::uint8_t block[64]{};
   prismshade::windows::protect::detail::chacha20_block(state, block);
   require(std::memcmp(block, expected, sizeof(expected)) == 0, "ChaCha20 block matches RFC 8439");
}

void xor_round_trips()
{
   std::uint8_t key[32]{};
   for (int index = 0; index < 32; ++index) {
      key[index] = static_cast<std::uint8_t>(0x40 + index);
   }
   const std::uint8_t nonce[12] = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12};
   const std::uint8_t plaintext[] = "the quick brown fox jumps over the lazy dog, twice over";
   std::uint8_t ciphertext[sizeof(plaintext)]{};
   std::uint8_t recovered[sizeof(plaintext)]{};

   prismshade::windows::protect::detail::chacha20_xor(key, nonce, 0, plaintext, ciphertext, sizeof(plaintext));
   require(std::memcmp(ciphertext, plaintext, sizeof(plaintext)) != 0, "ciphertext differs from plaintext");
   prismshade::windows::protect::detail::chacha20_xor(key, nonce, 0, ciphertext, recovered, sizeof(ciphertext));
   require(std::memcmp(recovered, plaintext, sizeof(plaintext)) == 0, "ChaCha20 round trip");
}

void macro_paths()
{
#if MS_PROTECT_ENABLED
   // Generated data covers production sources; this test is excluded from the
   // scan on purpose. A missing entry decodes to empty, which is why the
   // `check` command is part of CI.
   require(prismshade::windows::protect::build_tag()[0] != '\0', "build tag is embedded");
#else
   const char *text = MS_STR(0x1001, "license expired");
   const wchar_t *wide = MS_WSTR(0x1002, L"PrismShadeDepth");
   const unsigned long long value = MS_IMM(0x2001, 0x2a7b4c);

   require(std::strcmp(text, "license expired") == 0, "MS_STR falls back to the literal");
   require(std::wcscmp(wide, L"PrismShadeDepth") == 0, "MS_WSTR falls back to the literal");
   require(value == 0x2a7b4cull, "MS_IMM falls back to the value");
   require(prismshade::windows::protect::build_tag()[0] == '\0', "no build tag without protection");
#endif
}

void secure_zero_clears()
{
   char buffer[16];
   std::memset(buffer, 0x5a, sizeof(buffer));
   prismshade::windows::protect::detail::secure_zero(buffer, sizeof(buffer));
   for (char value : buffer) {
      require(value == 0, "secure_zero");
   }
}

} // namespace

int main()
{
   chacha20_block_matches_rfc8439();
   xor_round_trips();
   macro_paths();
   secure_zero_clears();
   if (failures != 0) {
      std::printf("%d failure(s)\n", failures);
      return 1;
   }
   std::printf("MSProtect tests passed\n");
   return 0;
}
