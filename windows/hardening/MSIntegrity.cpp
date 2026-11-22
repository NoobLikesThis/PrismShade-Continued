#include "MSIntegrity.h"

#include <cstring>
#include <vector>

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#if defined(PRISMSHADE_SPOOF) && PRISMSHADE_SPOOF

namespace prismshade::windows::spoof::integrity {
namespace {

constexpr std::uint8_t kMagic[16] = {'P', 'S', 'G', 'U', 'A', 'R', 'D', '0', '0', '1', 0, 0, 0, 0, 0, 0};
constexpr std::size_t kTrailer = 4 + 8 + sizeof(kMagic);

struct State {
   bool present = false;
   bool ready = false;
   std::uint32_t crc = 0;
   // The file says where the bytes are (PointerToRawData); memory says where they
   // landed (VirtualAddress). Both are needed and they are not the same number.
   std::uint32_t rawOffset = 0;
   std::uint32_t virtualAddress = 0;
   std::uint32_t size = 0;
   std::vector<std::uint8_t> expected;
};

State &state()
{
   static State value;
   return value;
}

std::uint32_t crc32(const std::uint8_t *data, std::size_t size)
{
   std::uint32_t crc = 0xFFFFFFFFu;

   for (std::size_t at = 0; at < size; ++at) {
      crc ^= data[at];
      for (int bit = 0; bit < 8; ++bit) crc = (crc >> 1) ^ (0xEDB88320u & (0u - (crc & 1u)));
   }

   return crc ^ 0xFFFFFFFFu;
}

std::vector<std::uint8_t> own_file()
{
   wchar_t path[32768]{};
   if (GetModuleFileNameW(nullptr, path, 32768) == 0) return {};

   HANDLE file = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING,
      FILE_ATTRIBUTE_NORMAL, nullptr);
   if (file == INVALID_HANDLE_VALUE) return {};

   LARGE_INTEGER size{};
   std::vector<std::uint8_t> bytes;
   if (GetFileSizeEx(file, &size) && size.QuadPart > 0 && size.QuadPart < (512ll << 20)) {
      bytes.resize(static_cast<std::size_t>(size.QuadPart));
      DWORD read = 0;
      if (!ReadFile(file, bytes.data(), static_cast<DWORD>(bytes.size()), &read, nullptr) || read != bytes.size()) {
         bytes.clear();
      }
   }

   CloseHandle(file);
   return bytes;
}

// The .text range from the image's own headers. Only valid before the headers are
// wiped, which is why arm() runs first.
bool text_range(std::uint32_t &rawOffset, std::uint32_t &virtualAddress, std::uint32_t &size)
{
   const auto base = reinterpret_cast<const std::uint8_t *>(GetModuleHandleW(nullptr));
   if (base == nullptr) return false;

   const auto dos = reinterpret_cast<const IMAGE_DOS_HEADER *>(base);
   if (dos->e_magic != IMAGE_DOS_SIGNATURE) return false;

   const auto nt = reinterpret_cast<const IMAGE_NT_HEADERS *>(base + dos->e_lfanew);
   if (nt->Signature != IMAGE_NT_SIGNATURE) return false;

   const IMAGE_SECTION_HEADER *section = IMAGE_FIRST_SECTION(nt);
   for (WORD at = 0; at < nt->FileHeader.NumberOfSections; ++at, ++section) {
      if (std::memcmp(section->Name, ".text", 5) != 0) continue;

      rawOffset = section->PointerToRawData;
      virtualAddress = section->VirtualAddress;
      size = section->SizeOfRawData;
      return size != 0 && rawOffset != 0;
   }

   return false;
}

} // namespace

std::uint32_t expected_checksum() { return state().crc; }

bool armed() { return state().ready; }

bool arm()
{
   State &value = state();
   if (value.ready) return true;

   const auto file = own_file();
   if (file.size() <= kTrailer) return true;

   if (std::memcmp(file.data() + file.size() - sizeof(kMagic), kMagic, sizeof(kMagic)) != 0) {
      return true;   // no guard in this build
   }

   const std::size_t trailer = file.size() - kTrailer;
   std::memcpy(&value.crc, file.data() + trailer, sizeof(value.crc));

   std::uint64_t size = 0;
   std::memcpy(&size, file.data() + trailer + 4, sizeof(size));

   std::uint32_t rawOffset = 0;
   std::uint32_t virtualAddress = 0;
   std::uint32_t textSize = 0;
   if (!text_range(rawOffset, virtualAddress, textSize)) return true;
   if (size != textSize) return false;
   if (static_cast<std::size_t>(rawOffset) + textSize > trailer) return false;

   value.expected.assign(file.begin() + rawOffset, file.begin() + rawOffset + textSize);
   value.virtualAddress = virtualAddress;
   value.size = textSize;

   if (crc32(value.expected.data(), value.expected.size()) != value.crc) return false;

   value.present = true;
   value.ready = true;
   return true;
}

bool intact()
{
   State &value = state();
   if (!value.present || !value.ready) return true;

   const auto base = reinterpret_cast<const std::uint8_t *>(GetModuleHandleW(nullptr));
   if (base == nullptr) return false;

   return std::memcmp(base + value.virtualAddress, value.expected.data(), value.size) == 0;
}

} // namespace prismshade::windows::spoof::integrity

#else

namespace prismshade::windows::spoof::integrity {

bool arm() { return true; }

bool intact() { return true; }

std::uint32_t expected_checksum() { return 0; }

bool armed() { return false; }

} // namespace prismshade::windows::spoof::integrity

#endif
