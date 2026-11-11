#pragma once

#include <cstdint>
#include <filesystem>
#include <string>

// Per-build offsets harvested from a live client by
// `prismshade-injector.exe dump <pid> [outdir]`.
//
// Two kinds of value end up in the file and they are not interchangeable:
//   * build-durable: module RVAs and the swapchain field offset.  These stay
//     valid until the client build changes.
//   * launch-specific: object addresses.  Recorded so a dump can be read back
//     and compared, never reused -- the allocator moves them every launch.
//
// The loader refuses a file whose recorded client build does not match the
// process it is attached to, so a stale dump can never be applied silently.

namespace prismshade::windows {

struct OffsetDump {
   std::uint32_t format = 1;
   std::uint64_t clientBase = 0;   // launch-specific
   std::uint64_t clientSize = 0;   // PE SizeOfImage, the build identity
   std::uint32_t clientTimestamp = 0; // PE TimeDateStamp, also build identity
   wchar_t clientName[64]{};
   std::uint64_t dxgiBase = 0;
   std::uint64_t dxgiSize = 0;
   std::uint64_t d3d11Base = 0;
   std::uint64_t d3d11Size = 0;
   std::uint64_t presentRva = 0;
   std::uint64_t swapchainObject = 0;      // launch-specific
   std::uint64_t swapchainVtableRva = 0;   // durable, inside dxgi.dll
   std::uint32_t swapchainPresentIndex = 8;
   std::uint64_t wrapperObject = 0;        // launch-specific
   std::uint64_t wrapperTableRva = 0;      // durable, inside the client image
   std::uint64_t wrapperSwapchainField = 0; // durable: offset to the swapchain pointer
   std::uint32_t wrapperSlots = 24;
};

// Read-only discovery; writes offsets.json, offsets.h and a copy of the kit's
// binaries into outDirectory.  Nothing is mapped and no target page is written.
// `shipKit` copies the kit beside the offsets so the folder is self-contained.
// The per-build cache the runtime fills passes false: it only ever reads back
// offsets.json.
bool dump_offsets(std::uint32_t pid, const std::filesystem::path &outDirectory,
   std::wstring *error, bool shipKit = true);

bool load_offsets(const std::filesystem::path &path, OffsetDump *out, std::wstring *error);

// True when the dump records this exact client build (PE identity), which is
// what makes the RVAs in it usable.
bool offsets_match_build(const OffsetDump &dump, std::uint32_t pid);

// PE identity of the client image running in `pid`, which is what a dump is
// keyed by.  Lets the runtime name a cache entry before it has read one.
bool client_build_identity(std::uint32_t pid, std::uint64_t *size, std::uint32_t *stamp);

} // namespace prismshade::windows
