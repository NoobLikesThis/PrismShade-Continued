#pragma once

#include <cstddef>
#include <cstdint>

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

// Hyperion's YARA pass walks executable regions of 0xA000 bytes or more.  The
// disguised section view makes each code section's pages private, so a section
// at or over that floor is the shape that gets the client killed.  The loader
// refuses that image before it can be scanned and reports error code 69.
namespace prismshade::windows::detection {

inline constexpr std::uint32_t kExitCode = 69;
inline constexpr std::size_t kExecutableFloor = 0xA000;
inline constexpr wchar_t kMessage[] =
   L"error code 69 - they detected us again <3 please tell the devs to fix it ( sorry blame roblox )";

inline std::uint32_t page_rounded(std::uint32_t bytes)
{
   return (bytes + 0xFFFu) & ~0xFFFu;
}

// True when any executable section's page-rounded span reaches the scan floor.
// `widest` receives the largest executable section span; `offenderRva` receives
// the first section at or over the floor.  Malformed headers fail closed as
// "not over" here because the caller's own header parser refuses them.
inline bool image_executable_over_floor(const std::uint8_t *file, std::size_t size,
   std::uint32_t *widest = nullptr, std::uint32_t *offenderRva = nullptr)
{
   if (widest != nullptr) *widest = 0;
   if (offenderRva != nullptr) *offenderRva = 0;
   if (file == nullptr || size < sizeof(IMAGE_DOS_HEADER)) return false;
   const auto *dos = reinterpret_cast<const IMAGE_DOS_HEADER *>(file);
   if (dos->e_magic != IMAGE_DOS_SIGNATURE) return false;
   const std::size_t ntOffset = static_cast<std::size_t>(dos->e_lfanew);
   if (ntOffset < sizeof(IMAGE_DOS_HEADER) || ntOffset > size
      || sizeof(IMAGE_NT_HEADERS64) > size - ntOffset) return false;
   const auto *nt = reinterpret_cast<const IMAGE_NT_HEADERS64 *>(file + ntOffset);
   if (nt->Signature != IMAGE_NT_SIGNATURE
      || nt->FileHeader.Machine != IMAGE_FILE_MACHINE_AMD64
      || nt->OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR64_MAGIC) return false;
   const std::size_t sectionTable = ntOffset + sizeof(IMAGE_NT_HEADERS64);
   if (static_cast<std::size_t>(nt->FileHeader.NumberOfSections)
         > (size - sectionTable) / sizeof(IMAGE_SECTION_HEADER)) return false;
   const auto *sections = reinterpret_cast<const IMAGE_SECTION_HEADER *>(file + sectionTable);
   bool over = false;
   for (WORD index = 0; index < nt->FileHeader.NumberOfSections; ++index) {
      const auto &section = sections[index];
      if ((section.Characteristics & IMAGE_SCN_MEM_EXECUTE) == 0) continue;
      const std::uint32_t span = section.Misc.VirtualSize != 0
         ? section.Misc.VirtualSize : section.SizeOfRawData;
      if (span == 0) continue;
      const std::uint32_t rounded = page_rounded(span);
      if (widest != nullptr && rounded > *widest) *widest = rounded;
      if (rounded >= kExecutableFloor) {
         over = true;
         if (offenderRva != nullptr && *offenderRva == 0) *offenderRva = section.VirtualAddress;
      }
   }
   return over;
}

} // namespace prismshade::windows::detection
