#include "../platform/MSLogCrypto.h"

#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>

int main()
{
   const auto folder = std::filesystem::temp_directory_path() / "prismshade-logcrypt-test";
   std::error_code ignored;
   std::filesystem::remove_all(folder, ignored);
   std::filesystem::create_directories(folder, ignored);

   const std::string first = "BUILD test process=1\nDEPTH source=shared\n";
   const std::string second = "COUNTERS om33=12 views=4\n";
   const auto plain = folder / "a.log";
   const auto sealed = folder / "a.plog";

   {
      std::ofstream file(plain, std::ios::binary | std::ios::trunc);
      file.write(first.data(), static_cast<std::streamsize>(first.size()));
   }
   bool ok = prismshade::logging::encrypt_file(plain, sealed);
   {
      std::ofstream file(plain, std::ios::binary | std::ios::trunc);
      file.write(second.data(), static_cast<std::streamsize>(second.size()));
   }
   ok = ok && prismshade::logging::encrypt_file(plain, sealed);

   std::string text;
   ok = ok && prismshade::logging::decrypt_file(sealed, text);
   ok = ok && text == first + second;

   // The sealed file must not contain either line in readable form.
   std::ifstream raw(sealed, std::ios::binary);
   const std::string bytes((std::istreambuf_iterator<char>(raw)), std::istreambuf_iterator<char>());
   ok = ok && bytes.find("BUILD") == std::string::npos && bytes.find("COUNTERS") == std::string::npos;
   ok = ok && bytes.size() > first.size() + second.size();

   const auto writeText = [](const std::filesystem::path &path, const std::string &content, bool append) {
      std::ofstream file(path, std::ios::binary | (append ? std::ios::app : std::ios::trunc));
      file.write(content.data(), static_cast<std::streamsize>(content.size()));
      return file.good();
   };
   const auto fileSize = [](const std::filesystem::path &path) -> std::uintmax_t {
      std::error_code error;
      const std::uintmax_t size = std::filesystem::file_size(path, error);
      return error ? 0 : size;
   };

   // Incremental sealing: the plaintext stays in place, only new bytes are
   // appended to the .plog, and no-growth calls append nothing.
   const auto incremental = folder / "incremental";
   std::filesystem::create_directories(incremental, ignored);
   const auto growing = incremental / "b.log";
   const auto growingSealed = incremental / "b.plog";
   prismshade::logging::LogSealer sealer;
   const std::string partOne = "ALPHA first line\n";
   const std::string partTwo = "BRAVO second line\n";
   ok = ok && writeText(growing, partOne, false);
   ok = ok && sealer.seal(incremental) == 1;
   ok = ok && prismshade::logging::decrypt_file(growingSealed, text) && text == partOne;
   ok = ok && std::filesystem::exists(growing) && fileSize(growing) == partOne.size();
   const std::uintmax_t sizeAfterOne = fileSize(growingSealed);
   ok = ok && sealer.seal(incremental) == 0;
   ok = ok && fileSize(growingSealed) == sizeAfterOne;
   ok = ok && writeText(growing, partTwo, true);
   ok = ok && sealer.seal(incremental) == 1;
   ok = ok && prismshade::logging::decrypt_file(growingSealed, text) && text == partOne + partTwo;

   // Shrunk/rotated plaintext resets the tracked offset instead of skipping.
   const std::string fresh = "FRESH\n";
   const std::string tail = "TAIL\n";
   ok = ok && writeText(growing, fresh, false);
   ok = ok && sealer.seal(incremental) == 1;
   ok = ok && prismshade::logging::decrypt_file(growingSealed, text)
      && text == partOne + partTwo + fresh;
   ok = ok && writeText(growing, tail, true);
   ok = ok && sealer.seal(incremental) == 1;
   ok = ok && prismshade::logging::decrypt_file(growingSealed, text)
      && text == partOne + partTwo + fresh + tail;

   // A plog crossing its cap rotates to .plog.1 before the new record lands.
   const auto rotation = folder / "rotation";
   std::filesystem::create_directories(rotation, ignored);
   const auto rotateLog = rotation / "c.log";
   const auto rotateSealed = rotation / "c.plog";
   const auto rotateOld = rotation / "c.plog.1";
   prismshade::logging::LogSealer small(64);
   const std::string rotateOne = "ROTATE-A\n";
   const std::string rotateTwo = "ROTATE-B\n";
   ok = ok && writeText(rotateLog, rotateOne, false);
   ok = ok && small.seal(rotation) == 1;
   ok = ok && std::filesystem::exists(rotateSealed) && !std::filesystem::exists(rotateOld);
   ok = ok && writeText(rotateLog, rotateTwo, true);
   ok = ok && small.seal(rotation) == 1;
   ok = ok && std::filesystem::exists(rotateOld);
   ok = ok && prismshade::logging::decrypt_file(rotateOld, text) && text == rotateOne;
   ok = ok && prismshade::logging::decrypt_file(rotateSealed, text) && text == rotateTwo;

   // encrypt_previous remains the closed-file start-up path: full seal + remove.
   const auto previous = folder / "previous";
   std::filesystem::create_directories(previous, ignored);
   const auto previousLog = previous / "d.log";
   const auto previousSealed = previous / "d.plog";
   ok = ok && writeText(previousLog, "PREVIOUS session\n", false);
   ok = ok && prismshade::logging::encrypt_previous(previous) == 1;
   ok = ok && !std::filesystem::exists(previousLog);
   ok = ok && prismshade::logging::decrypt_file(previousSealed, text)
      && text == "PREVIOUS session\n";

   // Exit path: incremental seal with truncate removes the already-sealed
   // plaintext after appending the remaining bytes.
   const auto exitPath = folder / "exit";
   std::filesystem::create_directories(exitPath, ignored);
   const auto exitLog = exitPath / "e.log";
   const auto exitSealed = exitPath / "e.plog";
   prismshade::logging::LogSealer exitSealer;
   ok = ok && writeText(exitLog, "FIRST\n", false);
   ok = ok && exitSealer.seal(exitPath) == 1;
   ok = ok && writeText(exitLog, "SECOND\n", true);
   ok = ok && exitSealer.seal(exitPath, true) == 1;
   ok = ok && !std::filesystem::exists(exitLog);
   ok = ok && prismshade::logging::decrypt_file(exitSealed, text)
      && text == "FIRST\nSECOND\n";

   std::filesystem::remove_all(folder, ignored);
   std::printf("%s\n", ok ? "logcrypt OK (AES-256, records, incremental, rotation)"
                          : "logcrypt FAILED");
   return ok ? 0 : 1;
}
