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

// arm() has three outcomes and two bools to express them:
//   no trailer       -> arm() true,  armed() false
//   trailer verified -> arm() true,  armed() true
//   trailer mismatch -> arm() false, armed() false
enum class Guard : std::uint8_t { Absent, Verified, Mismatch };

struct State {
   Guard guard = Guard::Absent;
   std::uint32_t crc = 0;
   std::uint32_t virtualAddress = 0;
   std::uint32_t size = 0;
   // .text as it was in memory when arm() ran, not as it is in the file: the
   // loader applies base relocations before we run, so file bytes and live bytes
   // legitimately differ, and this baseline is what intact() later compares to.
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

// The first code section from the image's own headers. Only valid before the
// headers are wiped, which is why arm() runs first.
//
// Located by characteristic, not by name: the release pipeline renames every
// section, so ".text" is not a stable identifier. The range is checked against
// SizeOfImage so a corrupt section table cannot point intact() at memory that is
// not part of this image.
bool text_range(std::uint32_t &rawOffset, std::uint32_t &virtualAddress, std::uint32_t &size)
{
   const auto base = reinterpret_cast<const std::uint8_t *>(GetModuleHandleW(nullptr));
   if (base == nullptr) return false;

   const auto dos = reinterpret_cast<const IMAGE_DOS_HEADER *>(base);
   if (dos->e_magic != IMAGE_DOS_SIGNATURE) return false;

   const auto nt = reinterpret_cast<const IMAGE_NT_HEADERS *>(base + dos->e_lfanew);
   if (nt->Signature != IMAGE_NT_SIGNATURE) return false;

   const DWORD imageSize = nt->OptionalHeader.SizeOfImage;
   const IMAGE_SECTION_HEADER *section = IMAGE_FIRST_SECTION(nt);
   for (WORD at = 0; at < nt->FileHeader.NumberOfSections; ++at, ++section) {
      if ((section->Characteristics & IMAGE_SCN_CNT_CODE) == 0) continue;
      if (section->SizeOfRawData == 0 || section->PointerToRawData == 0) return false;
      if (section->VirtualAddress > imageSize
         || section->SizeOfRawData > imageSize - section->VirtualAddress) return false;

      rawOffset = section->PointerToRawData;
      virtualAddress = section->VirtualAddress;
      size = section->SizeOfRawData;
      return true;
   }

   return false;
}

// The trailer is not at EOF in a signed image: Authenticode appends the
// certificate after it. Scan from the end for the last magic instead.
std::size_t trailer_magic(const std::vector<std::uint8_t> &file)
{
   constexpr std::size_t none = static_cast<std::size_t>(-1);
   if (file.size() < sizeof(kMagic)) return none;
   for (std::size_t at = file.size() - sizeof(kMagic) + 1; at-- > 0;) {
      if (std::memcmp(file.data() + at, kMagic, sizeof(kMagic)) == 0) return at;
   }
   return none;
}

} // namespace

std::uint32_t expected_checksum() { return state().crc; }

bool armed() { return state().guard == Guard::Verified; }

bool arm()
{
   State &value = state();
   if (value.guard != Guard::Absent) return value.guard == Guard::Verified;

   const auto file = own_file();
   if (file.size() <= kTrailer) return true;

   const std::size_t magic = trailer_magic(file);
   if (magic == static_cast<std::size_t>(-1)) return true;   // no guard in this build
   if (magic < kTrailer - sizeof(kMagic)) { value.guard = Guard::Mismatch; return false; }

   const std::size_t trailer = magic - (4 + 8);
   std::uint32_t crc = 0;
   std::memcpy(&crc, file.data() + trailer, sizeof(crc));

   std::uint64_t size = 0;
   std::memcpy(&size, file.data() + trailer + 4, sizeof(size));

   // A guard that is present but cannot be verified is a failure, not an
   // absence: unreadable .text or a size that does not match means the file is
   // not the one the guard was written for.
   std::uint32_t rawOffset = 0;
   std::uint32_t virtualAddress = 0;
   std::uint32_t textSize = 0;
   if (!text_range(rawOffset, virtualAddress, textSize)) { value.guard = Guard::Mismatch; return false; }
   if (size != textSize) { value.guard = Guard::Mismatch; return false; }
   if (static_cast<std::uint64_t>(rawOffset) + textSize > trailer) { value.guard = Guard::Mismatch; return false; }

   if (crc32(file.data() + rawOffset, textSize) != crc) { value.guard = Guard::Mismatch; return false; }

   const auto base = reinterpret_cast<const std::uint8_t *>(GetModuleHandleW(nullptr));
   if (base == nullptr) { value.guard = Guard::Mismatch; return false; }

   value.expected.assign(base + virtualAddress, base + virtualAddress + textSize);
   value.crc = crc;
   value.virtualAddress = virtualAddress;
   value.size = textSize;
   value.guard = Guard::Verified;
   return true;
}

bool intact()
{
   State &value = state();
   if (value.guard == Guard::Mismatch) return false;
   if (value.guard != Guard::Verified) return true;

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
