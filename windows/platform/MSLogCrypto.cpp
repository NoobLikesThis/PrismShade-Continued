#include "MSLogCrypto.h"

#include <windows.h>
#include <bcrypt.h>

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <cwctype>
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
// Sealing reads the new plaintext in bounded chunks so one huge log cannot make
// the controller thread allocate the whole file at once.
constexpr std::size_t kSealChunkBytes = 8 * 1024 * 1024;

// The key compiled into both the controller and the viewer of one build. A build
// without it leaves logs readable.
#ifdef PRISMSHADE_LOG_KEY_HEX
constexpr char kKeyHex[] = PRISMSHADE_LOG_KEY_HEX;
#else
constexpr char kKeyHex[] = "";
#endif

// Serialises appends from encrypt_file/encrypt_previous and every LogSealer.
// Leaked on purpose: the controller's detached sealing thread can still be in
// here while static destructors run at process exit.
std::mutex &seal_mutex()
{
   static std::mutex *guard = new std::mutex();
   return *guard;
}

bool key_bytes(unsigned char key[kKeyBytes])
{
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

bool read_range(const std::filesystem::path &path, std::uint64_t offset,
   std::size_t bytes, std::vector<unsigned char> &out)
{
   std::ifstream file(path, std::ios::binary);
   if (!file) return false;
   file.seekg(static_cast<std::streamoff>(offset), std::ios::beg);
   if (!file) return false;
   out.resize(bytes);
   file.read(reinterpret_cast<char *>(out.data()), static_cast<std::streamsize>(bytes));
   return file.gcount() == static_cast<std::streamsize>(bytes);
}

// Appends one AES-CBC record (length, IV, ciphertext) to `target`, writing the
// PSL2 magic first when the file is new or empty. When `cap` is non-zero and
// the record would push the file past it, the existing file rotates to `.1`
// (replacing the old `.1`) so growth is bounded. Rotation failure falls back
// to appending rather than dropping the record.
bool append_record(const unsigned char *plain, std::size_t size,
   const std::filesystem::path &target, std::uintmax_t cap)
{
   if (size == 0) return true;
   unsigned char key[kKeyBytes]{};
   if (!key_bytes(key)) return false;
   unsigned char iv[kIvBytes]{};
   if (BCryptGenRandom(nullptr, iv, static_cast<ULONG>(kIvBytes), BCRYPT_USE_SYSTEM_PREFERRED_RNG) != 0) return false;

   std::vector<unsigned char> sealed;
   if (!aes_crypt(true, key, iv, plain, size, sealed)) return false;

   std::error_code sizeError;
   std::uintmax_t existing = std::filesystem::file_size(target, sizeError);
   if (sizeError) existing = 0;
   const std::uintmax_t recordBytes = 4 + kIvBytes + sealed.size();
   if (cap != 0 && existing != 0 && existing + recordBytes > cap) {
      std::filesystem::path rotated = target;
      rotated += L".1";
      std::error_code ignored;
      std::filesystem::remove(rotated, ignored);
      ignored.clear();
      std::filesystem::rename(target, rotated, ignored);
      if (!ignored) existing = 0;
   }
   const bool fresh = existing == 0;
   std::ofstream file(target, std::ios::binary | std::ios::app);
   if (!file) return false;
   if (fresh) file.write(reinterpret_cast<const char *>(kMagic), sizeof(kMagic));
   const std::uint32_t length = static_cast<std::uint32_t>(sealed.size());
   file.write(reinterpret_cast<const char *>(&length), sizeof(length));
   file.write(reinterpret_cast<const char *>(iv), static_cast<std::streamsize>(kIvBytes));
   file.write(reinterpret_cast<const char *>(sealed.data()), static_cast<std::streamsize>(sealed.size()));
   return file.good();
}

// Removes the plaintext only when no writer holds it open. Truncating a live
// writer's file leaves its file pointer past EOF, so later appends get lost;
// an open log is left in place (already sealed) instead.
bool clear_plaintext(const std::filesystem::path &path)
{
   return DeleteFileW(path.c_str()) != FALSE;
}

std::wstring normalize_key(const std::filesystem::path &path)
{
   std::wstring key = path.lexically_normal().wstring();
   for (wchar_t &ch : key) ch = static_cast<wchar_t>(towlower(ch));
   return key;
}

} // namespace

bool available()
{
   unsigned char key[kKeyBytes]{};
   return key_bytes(key);
}

// Appends the file's current contents as one sealed record. Callers that need
// repeated passes over a writer-held file must use LogSealer instead: this
// always reads from byte 0.
bool encrypt_file(const std::filesystem::path &source, const std::filesystem::path &target)
{
   if (!available()) return false;
   std::vector<unsigned char> plain;
   if (!read_all(source, plain)) return false;
   if (plain.empty()) return true;
   const std::lock_guard<std::mutex> lock(seal_mutex());
   return append_record(plain.data(), plain.size(), target, LogSealer::kDefaultMaxSealedBytes);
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
      for (std::size_t index = plain.size() - pad; index < plain.size(); ++index) {
         if (plain[index] != pad) return false;
      }
      plain.resize(plain.size() - pad);
      text.append(reinterpret_cast<const char *>(plain.data()), plain.size());
   }
   return true;
}

unsigned encrypt_previous(const std::filesystem::path &folder)
{
   if (!available()) return 0;
   const std::lock_guard<std::mutex> lock(seal_mutex());
   std::error_code walk;
   unsigned sealed = 0;
   for (std::filesystem::directory_iterator it(folder, walk), last; !walk && it != last; it.increment(walk)) {
      std::error_code entryError;
      if (!it->is_regular_file(entryError) || entryError) continue;
      if (_wcsicmp(it->path().extension().c_str(), L".log") != 0) continue;
      std::error_code sizeError;
      if (std::filesystem::file_size(it->path(), sizeError) < 1 || sizeError) continue;
      const std::filesystem::path source = it->path();
      std::filesystem::path target = source;
      target.replace_extension(L".plog");
      std::vector<unsigned char> plain;
      if (!read_all(source, plain) || plain.empty()) continue;
      if (append_record(plain.data(), plain.size(), target, LogSealer::kDefaultMaxSealedBytes)) {
         // Safe at start-up/tests where the writer is closed; while a writer
         // holds the log open, truncating leaves its offset past EOF and the
         // next write re-reads the same bytes. The controller thread never uses
         // this path.
         clear_plaintext(source);
         ++sealed;
      }
   }
   return sealed;
}

LogSealer::LogSealer(std::uintmax_t maxSealedBytes)
   : maxSealedBytes_(maxSealedBytes)
{
}

unsigned LogSealer::seal(const std::filesystem::path &folder, bool truncate)
{
   if (!available()) return 0;
   const std::lock_guard<std::mutex> guard(guard_);
   const std::lock_guard<std::mutex> shared(seal_mutex());
   std::error_code walk;
   unsigned sealedFiles = 0;
   for (std::filesystem::directory_iterator it(folder, walk), last; !walk && it != last; it.increment(walk)) {
      std::error_code entryError;
      if (!it->is_regular_file(entryError) || entryError) continue;
      const std::filesystem::path source = it->path();
      if (_wcsicmp(source.extension().c_str(), L".log") != 0) continue;
      const std::wstring key = normalize_key(source);
      WIN32_FILE_ATTRIBUTE_DATA attributes{};
      if (!GetFileAttributesExW(source.c_str(), GetFileExInfoStandard, &attributes)) continue;
      const std::uint64_t size = (static_cast<std::uint64_t>(attributes.nFileSizeHigh) << 32)
         | static_cast<std::uint64_t>(attributes.nFileSizeLow);
      const std::uint64_t identity = (static_cast<std::uint64_t>(attributes.ftCreationTime.dwHighDateTime) << 32)
         | static_cast<std::uint64_t>(attributes.ftCreationTime.dwLowDateTime);
      Tracked state;
      if (const auto tracked = offsets_.find(key); tracked != offsets_.end()) state = tracked->second;
      std::uint64_t offset = state.offset;
      // A recreated file can reach or pass the old offset before this pass; its
      // creation time differs, so restart from zero rather than skipping the new
      // prefix. A shrink also means the writer restarted at zero.
      if (state.identity != identity || size < offset) {
         offset = 0;
         state = Tracked{};
         state.identity = identity;
      }
      state.offset = offset;
      offsets_[key] = state;
      std::filesystem::path target = source;
      target.replace_extension(L".plog");
      bool appended = false;
      bool complete = true;
      while (offset < size) {
         const std::uint64_t remaining = size - offset;
         const std::size_t chunk = remaining > kSealChunkBytes
            ? kSealChunkBytes : static_cast<std::size_t>(remaining);
         std::vector<unsigned char> plain;
         if (!read_range(source, offset, chunk, plain)) {
            complete = false;
            break;
         }
         if (!append_record(plain.data(), plain.size(), target, maxSealedBytes_)) {
            complete = false;
            break;
         }
         offset += chunk;
         state.offset = offset;
         offsets_[key] = state;
         appended = true;
      }
      if (appended) ++sealedFiles;
      if (truncate && complete) {
         if (clear_plaintext(source)) offsets_.erase(key);
      }
   }
   return sealedFiles;
}

} // namespace prismshade::logging
