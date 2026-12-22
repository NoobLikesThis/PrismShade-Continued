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
   // Format 4: the swapchain/wrapper discovery is back beside the bridge record.
   // Format 3 dropped it with the external route that read it, which left a dump
   // taken without an armed stub with nothing to say.  A format-1, -2 or -3 file
   // still loads; keys it does not carry are left at zero.
   std::uint32_t format = 4;
   std::uint64_t clientBase = 0;   // launch-specific
   std::uint64_t clientSize = 0;   // PE SizeOfImage, the build identity
   std::uint32_t clientTimestamp = 0; // PE TimeDateStamp, also build identity
   wchar_t clientName[64]{};
   std::uint64_t dxgiBase = 0;
   std::uint64_t dxgiSize = 0;
   std::uint64_t d3d11Base = 0;
   std::uint64_t d3d11Size = 0;

   // The route the kit actually runs, read from the live client through the
   // bridge rather than guessed from the module image: the stub publishes the
   // table it is called through, that table's clear entry, and the entry the host
   // replaced.  The slots are COM-interface order and durable; the table is a
   // heap copy and launch-specific; the two RVAs are what this d3d11 build holds
   // at those entries.
   std::uint32_t omAnchorSlot = 53;    // table[53]: the clear entry
   std::uint32_t omForwardSlot = 33;   // table[33]: the OM entry the client calls
   std::uint64_t omTableObject = 0;    // launch-specific: the client's heap copy
   std::uint64_t omClearRva = 0;       // durable: d3d11 RVA of table[53]
   std::uint64_t omForwardRva = 0;     // durable: d3d11 RVA the host replaced

   // The swapchain route, found by scanning the client when no bridge record is
   // there to read.  Present and the wrapper's table are module RVAs and stay
   // valid for the build; the two objects are launch-specific.
   std::uint64_t presentRva = 0;       // durable: dxgi RVA of the Present the client calls
   std::uint64_t swapchainObject = 0;  // launch-specific
   std::uint64_t wrapperObject = 0;    // launch-specific
   std::uint64_t wrapperTableRva = 0;  // durable: the wrapper's table inside the client image

   // Measured camera: client RVA of the global VisualEngine pointer, and the
   // view-matrix offset inside the VisualEngine object.  Both are build-durable;
   // the pointer value itself is launch-specific and never stored.
   std::uint64_t visualEngineRva = 0;
   std::uint64_t visualEngineViewMatrix = 0;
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
