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

// Far enough into the page to miss every existing field. The last published
// offset in use is the clear-shader block around 0x738.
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
   // Shape of the first view the call carried, so a pass that targets a surface
   // other than the back buffer - a UI composite, a resolve - is visible without
   // attaching a debugger to the client.
   std::uint32_t width;
   std::uint32_t height;
   std::uint32_t format;    // DXGI_FORMAT
   std::uint32_t reserved;
};

struct PassRingHeader {
   std::uint32_t write;     // entries written since the process started
   std::uint32_t reserved;
};

inline constexpr std::size_t kPassRingBytes =
   sizeof(PassRingHeader) + static_cast<std::size_t>(kPassRingCapacity) * sizeof(PassRingEntry);

} // namespace prismshade::windows::bridge
