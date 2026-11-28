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

#include <cstdint>
#include <cstdio>
#include <cwchar>

namespace psring {

inline constexpr std::uint32_t kSlots = 3;
inline constexpr std::uint64_t kMagic = 0x4652474D56505350ull;   // "PSPVMGRF"
inline constexpr std::size_t kSectionBytes = 4096;

struct Record {
   std::uint64_t magic;
   // Each phase starts on its own cache line, spelled as explicit padding so the
   // layout is the same under every compiler and nothing is padded silently.
   std::uint64_t reserved0[7];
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
   // Bumped on every OM entry before any target is examined, so the host can
   // tell "the entry never runs" from "it runs and the target is not usable".
   volatile std::uint64_t clientEntries;
   std::uint64_t reserved3[3];
};

static_assert(sizeof(Record) == 256, "the phase offsets are part of the ABI");
static_assert(sizeof(Record) <= kSectionBytes, "the record must fit its page");

// Neutral on purpose: the mapped image is named graphics_cache.dll, so the page
// it talks to carries no product word a scanner could match.
inline void section_name(std::uint32_t process, wchar_t (&name)[64])
{
   std::swprintf(name, 64, L"Local\\GraphicsFrameCache-%u", static_cast<unsigned>(process));
}

}
