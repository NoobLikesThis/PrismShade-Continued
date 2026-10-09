#include "../platform/MSProcessLog.h"

#include <cstdlib>
#include <iostream>

using namespace prismshade::windows;

static void require(bool value, const char *message)
{
   if (!value) { std::cerr << message << "\n"; std::exit(1); }
}

int main()
{
   const auto root = std::filesystem::current_path() / (L"log-control-" + std::to_wstring(GetCurrentProcessId()));
   std::filesystem::create_directories(root / L"blocked");
   FILE *blocker = open_file((root / L"blocked/logs").c_str(), L"w");
   require(blocker != nullptr, "Cannot create logging negative control");
   std::fclose(blocker);
   std::filesystem::path first;
   {
      ProcessLog normal(root / L"normal", L"injector", root / L"fallback");
      require(normal.file() && normal.directory() == root / L"normal/logs", "Writable kit did not receive diagnostics");
      first = normal.path();
      ProcessLog fallback(root / L"blocked", L"overlay", root / L"fallback");
      require(fallback.file() && fallback.directory() == root / L"fallback", "Unwritable kit did not fall back");
      require(first != fallback.path(), "Separate process roles overwrote diagnostics");
      ProcessLog unavailable(root / L"blocked", L"injector", root / L"blocked/logs/fallback");
      require(!unavailable.file(), "Unwritable logging destinations reported success");
   }
   require(std::filesystem::file_size(first) > 0, "Early build diagnostics were not written");
   std::filesystem::remove_all(root);
   std::cout << "Early logging, writable kit, fallback and failure controls passed\n";
}
