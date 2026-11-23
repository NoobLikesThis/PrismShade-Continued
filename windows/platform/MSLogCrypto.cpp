#include "MSLogCrypto.h"

#include <windows.h>
#include <bcrypt.h>

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <mutex>
#include <vector>

#pragma comment(lib, "bcrypt.lib")

namespace prismshade::logging {
namespace {

constexpr unsigned char kMagic[4] = {'P', 'S', 'L', '2'};
constexpr std::size_t kIvBytes = 16;
constexpr std::size_t kKeyBytes = 32;

// The key compiled into both the controller and the viewer of one build. A build
// without it leaves logs readable.
#ifdef PRISMSHADE_LOG_KEY_HEX
constexpr char kKeyHex[] = PRISMSHADE_LOG_KEY_HEX;
#else
constexpr char kKeyHex[] = "";
#endif

bool key_bytes(unsigned char key[kKeyBytes])
{
   static_assert(sizeof(kKeyHex) - 1 == 0 || true, "key is a compile-time string");
   if (sizeof(kKeyHex) - 1 != kKeyBytes * 2) return false;
   for (std::size_t index = 0; index < kKeyBytes; ++index) {
      const auto nibble = [](char digit) -> int {
         if (digit >= '0' && digit <= '9') return digit - '0';
         if (digit >= 'a' && digit <= 'f') return digit - 'a' + 10;
         if (digit >= 'A' && digit <= 'F') return digit - 'A' + 10;
         return -1;
      };
      const int high = nibble(kKeyHex[index * 2]);
      const int low = nibble(kKeyHex[index * 2 + 1]);
      if (high < 0 || low < 0) return false;
      key[index] = static_cast<unsigned char>((high << 4) | low);
   }
   return true;
}

bool aes_ready(BCRYPT_ALG_HANDLE &algorithm, unsigned char key[kKeyBytes])
{
   if (!key_bytes(key)) return false;
   if (BCryptOpenAlgorithmProvider(&algorithm, BCRYPT_AES_ALGORITHM, nullptr, 0) != 0) return false;
   if (BCryptSetProperty(algorithm, BCRYPT_CHAINING_MODE,
          reinterpret_cast<PUCHAR>(const_cast<wchar_t *>(BCRYPT_CHAIN_MODE_CBC)),
          sizeof(BCRYPT_CHAIN_MODE_CBC), 0) != 0) {
      BCryptCloseAlgorithmProvider(algorithm, 0);
      algorithm = nullptr;
      return false;
   }
   return true;
}

bool aes_crypt(bool encrypt, const unsigned char key[kKeyBytes], const unsigned char *iv,
   const unsigned char *input, std::size_t size, std::vector<unsigned char> &output)
{
   BCRYPT_ALG_HANDLE algorithm = nullptr;
   unsigned char localKey[kKeyBytes]{};
   std::memcpy(localKey, key, kKeyBytes);
   if (!aes_ready(algorithm, localKey)) return false;

   BCRYPT_KEY_HANDLE handle = nullptr;
   const NTSTATUS imported = BCryptGenerateSymmetricKey(algorithm, &handle, nullptr, 0,
      localKey, static_cast<ULONG>(kKeyBytes), 0);
   SecureZeroMemory(localKey, sizeof(localKey));
   if (imported != 0) {
      BCryptCloseAlgorithmProvider(algorithm, 0);
      return false;
   }

   unsigned char localIv[kIvBytes]{};
   std::memcpy(localIv, iv, kIvBytes);
   BCryptSetProperty(handle, BCRYPT_INITIALIZATION_VECTOR, localIv, static_cast<ULONG>(kIvBytes), 0);

   ULONG produced = 0;
   const ULONG flags = encrypt ? BCRYPT_BLOCK_PADDING : 0;
   // Decrypt, not encrypt: the first version called the wrong primitive and every
   // sealed file was unreadable.
   NTSTATUS status = encrypt
      ? BCryptEncrypt(handle, const_cast<PUCHAR>(input), static_cast<ULONG>(size),
           nullptr, localIv, static_cast<ULONG>(kIvBytes), nullptr, 0, &produced, flags)
      : BCryptDecrypt(handle, const_cast<PUCHAR>(input), static_cast<ULONG>(size),
           nullptr, localIv, static_cast<ULONG>(kIvBytes), nullptr, 0, &produced, flags);
   if (status != 0) {
      BCryptDestroyKey(handle);
      BCryptCloseAlgorithmProvider(algorithm, 0);
      return false;
   }

   output.resize(produced);
   // The size query can advance the IV; the real call starts from the original.
   std::memcpy(localIv, iv, kIvBytes);
   status = encrypt
      ? BCryptEncrypt(handle, const_cast<PUCHAR>(input), static_cast<ULONG>(size),
           nullptr, localIv, static_cast<ULONG>(kIvBytes), output.data(), produced, &produced, flags)
      : BCryptDecrypt(handle, const_cast<PUCHAR>(input), static_cast<ULONG>(size),
           nullptr, localIv, static_cast<ULONG>(kIvBytes), output.data(), produced, &produced, flags);
   output.resize(status == 0 ? produced : 0);

   BCryptDestroyKey(handle);
   BCryptCloseAlgorithmProvider(algorithm, 0);
   return status == 0 && !output.empty();
}

bool read_all(const std::filesystem::path &path, std::vector<unsigned char> &bytes)
{
   std::ifstream file(path, std::ios::binary);
   if (!file) return false;
   bytes.assign(std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>());
   return file.good() || file.eof();
}

} // namespace

bool available()
{
   unsigned char key[kKeyBytes]{};
   return key_bytes(key);
}

// Appends the file's current contents as one sealed record. The writer's file is
// truncated after this, so each pass carries only what was written since the last
// one; records are joined on read, which keeps the history without ever holding
// the whole log in memory twice.
bool encrypt_file(const std::filesystem::path &source, const std::filesystem::path &target)
{
   if (!available()) return false;
   std::vector<unsigned char> plain;
   if (!read_all(source, plain)) return false;
   if (plain.empty()) return true;

   unsigned char key[kKeyBytes]{};
   key_bytes(key);
   unsigned char iv[kIvBytes]{};
   if (BCryptGenRandom(nullptr, iv, static_cast<ULONG>(kIvBytes), BCRYPT_USE_SYSTEM_PREFERRED_RNG) != 0) return false;

   std::vector<unsigned char> sealed;
   if (!aes_crypt(true, key, iv, plain.data(), plain.size(), sealed)) return false;

   std::error_code sizeError;
   const bool fresh = std::filesystem::file_size(target, sizeError) == 0 || sizeError;
   std::ofstream file(target, std::ios::binary | std::ios::app);
   if (!file) return false;
   if (fresh) file.write(reinterpret_cast<const char *>(kMagic), sizeof(kMagic));
   const std::uint32_t length = static_cast<std::uint32_t>(sealed.size());
   file.write(reinterpret_cast<const char *>(&length), sizeof(length));
   file.write(reinterpret_cast<const char *>(iv), static_cast<std::streamsize>(kIvBytes));
   file.write(reinterpret_cast<const char *>(sealed.data()), static_cast<std::streamsize>(sealed.size()));
   return file.good();
}

bool decrypt_file(const std::filesystem::path &source, std::string &text)
{
   if (!available()) return false;
   std::vector<unsigned char> bytes;
   if (!read_all(source, bytes)) return false;
   if (bytes.size() < sizeof(kMagic) + 4) return false;
   if (std::memcmp(bytes.data(), kMagic, sizeof(kMagic)) != 0) return false;

   unsigned char key[kKeyBytes]{};
   key_bytes(key);

   text.clear();
   std::size_t at = sizeof(kMagic);
   while (at + 4 <= bytes.size()) {
      std::uint32_t length = 0;
      std::memcpy(&length, bytes.data() + at, sizeof(length));
      at += 4;
      if (length == 0 || at + kIvBytes + length > bytes.size()) return false;
      const unsigned char *iv = bytes.data() + at;
      const unsigned char *body = iv + kIvBytes;
      at += kIvBytes + length;

      std::vector<unsigned char> plain;
      if (!aes_crypt(false, key, iv, body, length, plain)) return false;
      if (plain.empty()) continue;
      const unsigned char pad = plain.back();
      if (pad == 0 || pad > 16 || pad > plain.size()) return false;
      plain.resize(plain.size() - pad);
      text.append(reinterpret_cast<const char *>(plain.data()), plain.size());
   }
   return true;
}

unsigned encrypt_previous(const std::filesystem::path &folder)
{
   if (!available()) return 0;
   static std::mutex guard;
   const std::lock_guard<std::mutex> lock(guard);
   std::error_code walk;
   unsigned sealed = 0;
   for (std::filesystem::directory_iterator it(folder, walk), last; !walk && it != last; it.increment(walk)) {
      if (!it->is_regular_file(walk)) continue;
      if (_wcsicmp(it->path().extension().c_str(), L".log") != 0) continue;
      std::error_code sizeError;
      if (std::filesystem::file_size(it->path(), sizeError) < 1 || sizeError) continue;
      std::filesystem::path target = it->path();
      target.replace_extension(L".plog");
      if (encrypt_file(it->path(), target)) {
         // The writer holds this file open, so a delete usually fails. Truncating
         // it to zero is what removes the plaintext: the next append continues
         // past the new end and the following pass seals that too.
         if (!DeleteFileW(it->path().c_str())) {
            HANDLE handle = CreateFileW(it->path().c_str(), GENERIC_WRITE,
               FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
               OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
            if (handle != INVALID_HANDLE_VALUE) {
               SetEndOfFile(handle);
               CloseHandle(handle);
            }
         }
         ++sealed;
      }
   }
   return sealed;
}

} // namespace prismshade::logging
