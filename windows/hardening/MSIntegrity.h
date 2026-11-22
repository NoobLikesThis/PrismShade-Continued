#pragma once

#include <cstdint>

// Self-integrity for a spoofed image.
//
// The build appends a guard trailer after linking:
//
//     [crc32 of .text][size as u64][b"PSGUARD001" + six zero bytes]
//
// `arm()` runs at startup, before anything else touches the process: it reads the
// image's own file, recomputes the checksum over the file's .text, compares it with
// the trailer, and keeps the bytes. `intact()` then compares those bytes with what
// is actually in memory, so a patch applied while the program runs is caught by the
// watchdog rather than only at load.
namespace prismshade::windows::spoof::integrity {

// Returns false when the image has been altered before it ran. A build without a
// guard trailer returns true: nothing to check.
bool arm();

// Returns false when the code in memory no longer matches the code that was armed.
bool intact();

// The checksum the build wrote, for a log line. Zero when there is no trailer.
std::uint32_t expected_checksum();

// True once arm() has seen a trailer and cached the text it covers.
bool armed();

} // namespace prismshade::windows::spoof::integrity
