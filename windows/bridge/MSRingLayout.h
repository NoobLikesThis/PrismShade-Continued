#pragma once
// The frame ring, MV's direction: the overlay owns the colour surfaces and the
// client opens them.  Nothing of the client's crosses a process boundary; the
// only shared object is this page, created by the host and opened by name from
// the client's own pid.
//
// Three phases, one writer each, so no phase needs a lock: the client writes the
// request and the publish, the host writes the layout.  A sequence is odd while
// its phase is being written and even once it is readable; a reader that sees an
// odd value, or a changed one, skips the frame instead of waiting.

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cwchar>
#include "../platform/MSProtect.h"

namespace psring {

inline constexpr std::uint32_t kSlots = 3;
// Version two adds publishLayout.  The magic changes with the record layout so
// an older host and client cannot interpret each other's words at new offsets.
inline constexpr std::uint64_t kMagic = 0x3247524D56505350ull;   // "PSPVMGR2"
inline constexpr std::uint64_t kVersion = 2;
inline constexpr std::size_t kSectionBytes = 4096;

struct Record {
   std::uint64_t magic;
   std::uint64_t recordVersion;
   // Each phase starts on its own cache line, spelled as explicit padding so the
   // layout is the same under every compiler and nothing is padded silently.
   std::uint64_t reserved0[6];
   // client to host: the shape the client's backbuffer wants.
   volatile std::uint64_t requestSequence;
   std::uint64_t requestWidth;
   std::uint64_t requestHeight;
   std::uint64_t requestFormat;
   std::uint64_t requestVersion;
   std::uint64_t reserved1[3];
   // host to client: the surfaces it created for that request.
   volatile std::uint64_t layoutSequence;
   std::uint64_t layoutWidth;
   std::uint64_t layoutHeight;
   std::uint64_t layoutFormat;
   std::uint64_t handle[kSlots];
   std::uint64_t reserved2[1];
   // client to host: which slot holds the newest presented frame.
   volatile std::uint64_t publishSequence;
   std::uint64_t publishSlot;
   std::uint64_t publishFrame;
   std::uint64_t publishMilliseconds;
   // Generation of the surfaces copied by this publish.  A completion from
   // an older layout is ignored even when it follows a resize rebuild.
   std::uint64_t publishLayout;
   // Bumped once per completed frame edge, so the host can tell a live hooked
   // route from one that never produces a usable presented frame.
   volatile std::uint64_t clientEntries;
   std::uint64_t reserved3[3];
};

static_assert(offsetof(Record, magic) == 0, "magic offset is part of the ABI");
static_assert(offsetof(Record, recordVersion) == 8, "version offset is part of the ABI");
static_assert(offsetof(Record, requestSequence) == 64, "request offset is part of the ABI");
static_assert(offsetof(Record, layoutSequence) == 128, "layout offset is part of the ABI");
static_assert(offsetof(Record, publishSequence) == 192, "publish offset is part of the ABI");
static_assert(offsetof(Record, publishLayout) == 224, "generation offset is part of the ABI");
static_assert(offsetof(Record, clientEntries) == 232, "entry offset is part of the ABI");
static_assert(sizeof(Record) == 264, "the phase offsets are part of the ABI");
static_assert(sizeof(Record) <= kSectionBytes, "the record must fit its page");

// Neutral on purpose: the mapped image is named graphics_cache.dll, so the page
// it talks to carries no product word a scanner could match.
inline void section_name(std::uint32_t process, wchar_t (&name)[64])
{
   // The page name is the one string that names the method on disk; protected
   // when the build has the pass enabled, plain in a development tree.
   const wchar_t *format = MS_WSTR(0x0401, L"Local\\GraphicsFrameCache-%u");
   std::swprintf(name, 64, format, static_cast<unsigned>(process));
}

}
