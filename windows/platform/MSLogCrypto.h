#pragma once

#include <cstdint>
#include <filesystem>
#include <map>
#include <mutex>
#include <string>

// Log encryption for the distribution build.
//
// A build carries one key, baked in at configure time, and every log the previous
// session wrote is encrypted with it at start-up. The same key is compiled into
// PrismShade-LogView.exe, which ships beside the installer so a log can still be
// read back. A different build generates a different key, so a viewer from one
// build reads only its own logs.
namespace prismshade::logging {

// True when this build was given a key. Development builds have none and leave
// their logs as plain text.
bool available();

// Encrypts `source` into `target`. Both are ordinary files; the result carries a
// small header so a wrong build's viewer refuses it rather than printing noise.
bool encrypt_file(const std::filesystem::path &source, const std::filesystem::path &target);

// Decrypts `source` into `text`. Returns false on a wrong key, a wrong file or a
// damaged header.
bool decrypt_file(const std::filesystem::path &source, std::string &text);

// Encrypts every *.log under `folder` into a .plog beside it and deletes or
// truncates the plain file. PrismShade.log included. Returns how many files were
// sealed. Only safe for files whose writers have closed (start-up and tests):
// truncating under a live writer leaves its offset past EOF, so the next write
// looks like a fresh append; the live controller uses LogSealer instead.
unsigned encrypt_previous(const std::filesystem::path &folder);

// Incremental sealer for logs a writer still holds open. For each *.log under
// `folder` it encrypts only the bytes appended since the previous call into the
// .plog beside it and does not truncate the plaintext (writer offsets stay
// valid). If a plaintext shrinks (truncated or rotated) tracking restarts at
// offset 0. When `truncate` is true the plaintext is removed/truncated after
// being fully sealed (exit path, writers closing); leftovers are harmless.
class LogSealer {
public:
   static constexpr std::uintmax_t kDefaultMaxSealedBytes = 64ull * 1024 * 1024;

   explicit LogSealer(std::uintmax_t maxSealedBytes = kDefaultMaxSealedBytes);

   // A .plog that would grow past maxSealedBytes rotates to .plog.1 (replacing
   // the old .1) before the new record is appended. Rotated files remain normal
   // PSL2 files readable by decrypt_file; LogView reads .plog as usual.
   // Returns how many files had new bytes sealed.
   unsigned seal(const std::filesystem::path &folder, bool truncate = false);

private:
   struct Tracked {
      std::uint64_t offset = 0;
      std::uint64_t identity = 0;
   };
   std::mutex guard_;
   std::uintmax_t maxSealedBytes_;
   std::map<std::wstring, Tracked> offsets_;
};

}
