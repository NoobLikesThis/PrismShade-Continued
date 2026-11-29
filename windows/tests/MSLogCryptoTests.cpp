#include "../platform/MSLogCrypto.h"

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

   std::filesystem::remove_all(folder, ignored);
   std::printf("%s\n", ok ? "logcrypt OK (AES-256, two records, no plaintext)" : "logcrypt FAILED");
   return ok ? 0 : 1;
}
