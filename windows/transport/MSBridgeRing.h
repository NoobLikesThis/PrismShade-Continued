#pragma once

#include <cstddef>
#include <cstdint>

// The pass-order ring: the client's render-target and depth-clear calls, in the
// order they happen, written by the stub into the bridge page and drained by the
// overlay.
//
// The stub cannot open a file - the mapped image has no CRT and no file imports,
// and calling into one killed a client at 20:08 - so the only writer is memory it
// already owns: the bridge page the host allocates. The overlay already reads
// that page for the depth handoff, has a CRT, and writes the text file.
//
// Recording is cheap and unconditional: a few stores per call, into a ring the
// size of a few hundred kilobytes of a one-megabyte page. The overlay only turns
// it into a file while the pass-order flag exists, so a session nobody is
// measuring pays the stores and nothing else.

namespace prismshade::windows::bridge {

// Far enough into the page to miss every existing field: the last bridge block
// ends at 0x1FA8 and the scene blocks start at 0x20000, so the ring fits in the
// span between them.
inline constexpr std::uintptr_t kPassRingOffset = 0x8000;

inline constexpr std::uint32_t kPassRingCapacity = 4096;

enum class PassKind : std::uint32_t {
   RenderTargets = 1,   // OMSetRenderTargets / AndUnorderedAccessViews
   DepthClear = 2,      // ClearDepthStencilView
};

struct PassRingEntry {
   std::uint32_t sequence;
   std::uint32_t kind;      // a PassKind value
   std::uint32_t targets;   // render targets bound, or clear flags for a clear
   std::uint32_t depth;     // non-zero when the call carried a depth view
};

struct PassRingHeader {
   std::uint32_t write;     // entries written since the process started
   std::uint32_t reserved;
};

inline constexpr std::size_t kPassRingBytes =
   sizeof(PassRingHeader) + static_cast<std::size_t>(kPassRingCapacity) * sizeof(PassRingEntry);

static_assert(kPassRingOffset + kPassRingBytes <= 0x20000,
   "the pass ring runs into the scene preset path");

// Publishes one entry.  The payload stores come first and the sequence word
// last: a reader accepts an entry only when sequence matches, so an entry seen
// half-written is rejected instead of logged wrong.  All stores are volatile,
// and x64 does not reorder stores, so the order here is the order the reader
// observes.
inline void publish_pass_entry(volatile PassRingEntry *entry, volatile PassRingHeader *header,
   std::uint32_t sequence, PassKind kind, std::uint32_t targets, std::uint32_t depth)
{
   entry->kind = static_cast<std::uint32_t>(kind);
   entry->targets = targets;
   entry->depth = depth;
   entry->sequence = sequence;
   header->write = sequence + 1;
}

} // namespace prismshade::windows::bridge
