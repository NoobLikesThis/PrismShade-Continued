#pragma once

#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

// The depth sidecar of a recording: a header, then one record per captured frame.
// Same shape as the macOS file (MSCaptureFormat.h) so a take made on either
// platform reads with the same code, with the codec in MSDepthCodec.
namespace prismshade::windows::recording {

struct Header {
   std::uint32_t frameWidth = 0;
   std::uint32_t frameHeight = 0;
   std::uint32_t depthWidth = 0;
   std::uint32_t depthHeight = 0;
};

struct FrameRecord {
   std::uint32_t index = 0;
   std::int64_t ptsMicroseconds = 0;
};

// Writes the header. Returns false when the file will not take it.
bool write_header(std::FILE *file, const Header &header);
bool read_header(std::FILE *file, Header &header);

// One frame: index, timestamp, size, then the encoded depth. Returns false when
// the write did not complete.
bool write_frame(std::FILE *file, const FrameRecord &frame, const std::uint8_t *encoded, std::uint32_t size);

// Reads the next frame. Returns 1 for a frame, 0 at the end, -1 for a record that
// is cut short - a recording the machine was closed on ends exactly there.
int read_frame(std::FILE *file, FrameRecord &frame, std::vector<std::uint8_t> &encoded);

} // namespace prismshade::windows::recording
