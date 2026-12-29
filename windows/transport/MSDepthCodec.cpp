#include "MSDepthCodec.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <vector>

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <winternl.h>

// The compressor lives in ntdll and the SDK does not declare it; the prototypes
// are stable and documented in the WDK's ntifs.h.
extern "C" {
NTSYSAPI NTSTATUS NTAPI RtlGetCompressionWorkSpaceSize(USHORT formatAndEngine, PULONG bufferWorkSpace,
   PULONG fragmentWorkSpace);
NTSYSAPI NTSTATUS NTAPI RtlCompressBuffer(USHORT formatAndEngine, PUCHAR uncompressed, ULONG uncompressedBytes,
   PUCHAR compressed, ULONG compressedCapacity, ULONG chunkBytes, PULONG finalBytes, PVOID workspace);
NTSYSAPI NTSTATUS NTAPI RtlDecompressBuffer(USHORT format, PUCHAR uncompressed, ULONG uncompressedCapacity,
   PUCHAR compressed, ULONG compressedBytes, PULONG finalBytes);
}

namespace prismshade::windows::depthcodec {
namespace {

constexpr USHORT kCompressionFormat = 0x0002;   // COMPRESSION_FORMAT_LZNT1

constexpr std::uint8_t kMagic[4] = {'P', 'S', 'D', '1'};
constexpr std::uint32_t kLargestFiniteBits = 0x7F7FFFFFu;
constexpr std::uint32_t kLargestLevel = kLargestFiniteBits >> kDroppedBits;
constexpr std::uint8_t kStored = 0;
constexpr std::uint8_t kPacked = 1;
// LZNT1 compresses in 4 KiB chunks; the API wants the chunk size, not the size of
// the buffer.
constexpr USHORT kChunkBytes = 4096;

std::uint32_t bits_of(float value)
{
   std::uint32_t bits = 0;
   std::memcpy(&bits, &value, sizeof(bits));
   return bits;
}

float float_of(std::uint32_t bits)
{
   float value = 0.0f;
   std::memcpy(&value, &bits, sizeof(value));
   return value;
}

std::uint32_t level_of(float depth)
{
   if (!std::isfinite(depth) || depth <= 0.0f) return 0;
   const std::uint32_t rounding = 1U << (kDroppedBits - 1);
   const std::uint32_t level = (bits_of(depth) + rounding) >> kDroppedBits;
   return std::min(level, kLargestLevel);
}

float depth_of(std::uint32_t level) { return float_of(level << kDroppedBits); }

// Median edge detector, the predictor lossless image coding uses: follow the
// continuing side along an edge, the plane through three neighbours on a smooth
// surface.
std::int32_t predicted_level(bool hasLeft, bool hasUp, std::int32_t left, std::int32_t up, std::int32_t upLeft)
{
   if (!hasLeft && !hasUp) return 0;
   if (!hasUp) return left;
   if (!hasLeft) return up;
   const std::int32_t high = std::max(left, up);
   const std::int32_t low = std::min(left, up);
   if (upLeft >= high) return low;
   if (upLeft <= low) return high;
   return left + up - upLeft;
}

std::uint32_t zigzag(std::int32_t value)
{
   return (static_cast<std::uint32_t>(value) << 1) ^ static_cast<std::uint32_t>(value >> 31);
}

std::int32_t unzigzag(std::uint32_t value)
{
   return static_cast<std::int32_t>((value >> 1) ^ (~(value & 1) + 1));
}

void put_u32(std::uint8_t *&at, std::uint32_t value) { std::memcpy(at, &value, sizeof(value)); at += sizeof(value); }
void put_u64(std::uint8_t *&at, std::uint64_t value) { std::memcpy(at, &value, sizeof(value)); at += sizeof(value); }

std::uint32_t get_u32(const std::uint8_t *&at)
{
   std::uint32_t value = 0;
   std::memcpy(&value, at, sizeof(value));
   at += sizeof(value);
   return value;
}

std::uint64_t get_u64(const std::uint8_t *&at)
{
   std::uint64_t value = 0;
   std::memcpy(&value, at, sizeof(value));
   at += sizeof(value);
   return value;
}

// LZNT1 through ntdll: the compressor ships with Windows, so a recording needs no
// bundled library and no licence decision.
bool pack(const std::uint8_t *input, std::size_t size, std::vector<std::uint8_t> &output)
{
   if (size == 0) return false;
   DWORD workspaceSize = 0;
   DWORD fragmentSize = 0;
   if (RtlGetCompressionWorkSpaceSize(kCompressionFormat, &workspaceSize, &fragmentSize) < 0) return false;
   std::vector<std::uint8_t> workspace(workspaceSize, 0);
   output.resize(size);
   ULONG written = 0;
   const NTSTATUS status = RtlCompressBuffer(kCompressionFormat, const_cast<PUCHAR>(input),
      static_cast<ULONG>(size), output.data(), static_cast<ULONG>(output.size()), kChunkBytes, &written,
      workspace.data());
   if (status < 0 || written == 0) return false;
   output.resize(written);
   return true;
}

bool unpack(const std::uint8_t *input, std::size_t size, std::size_t expected, std::vector<std::uint8_t> &output)
{
   if (size == 0 || expected == 0) return false;
   output.resize(expected);
   ULONG written = 0;
   const NTSTATUS status = RtlDecompressBuffer(kCompressionFormat, output.data(),
      static_cast<ULONG>(output.size()), const_cast<PUCHAR>(input), static_cast<ULONG>(size), &written);
   return status >= 0 && written == expected;
}

} // namespace

float quantise(float depth) { return depth_of(level_of(depth)); }

std::size_t bound(std::uint32_t width, std::uint32_t height)
{
   // Every residual can take five bytes, every plane can grow by a header, and the
   // stream carries its own header: anything smaller than this is refused rather
   // than silently truncated.
   const std::size_t pixels = static_cast<std::size_t>(width) * height;
   return 32 + kPlanes * 16 + pixels * 5;
}

std::size_t encode(const float *depth, std::uint32_t width, std::uint32_t height, std::uint8_t *out,
   std::size_t capacity)
{
   if (depth == nullptr || out == nullptr || width == 0 || height == 0) return 0;
   if (capacity < bound(width, height)) return 0;

   const std::size_t pixels = static_cast<std::size_t>(width) * height;
   std::vector<std::uint32_t> levels(pixels, 0);
   for (std::size_t index = 0; index < pixels; ++index) levels[index] = level_of(depth[index]);

   // Byte planes, low byte first: the high bytes of a residual are zero almost
   // everywhere, which is what the compressor then has nothing to do with.
   std::vector<std::uint8_t> planes[kPlanes];
   for (std::size_t index = 0; index < pixels; ++index) {
      const std::size_t x = index % width;
      const bool hasLeft = x > 0;
      const bool hasUp = index >= width;
      const std::int32_t left = hasLeft ? static_cast<std::int32_t>(levels[index - 1]) : 0;
      const std::int32_t up = hasUp ? static_cast<std::int32_t>(levels[index - width]) : 0;
      const std::int32_t upLeft = (hasLeft && hasUp) ? static_cast<std::int32_t>(levels[index - width - 1]) : 0;
      const std::int32_t prediction = predicted_level(hasLeft, hasUp, left, up, upLeft);
      const std::uint32_t residual = zigzag(static_cast<std::int32_t>(levels[index]) - prediction);
      // Four bytes, one per plane, always: symmetric with the reader, and the upper
      // planes are constant on anything smooth, which is what the compressor is for.
      planes[0].push_back(static_cast<std::uint8_t>(residual & 0xFFU));
      planes[1].push_back(static_cast<std::uint8_t>((residual >> 8) & 0xFFU));
      planes[2].push_back(static_cast<std::uint8_t>((residual >> 16) & 0xFFU));
      planes[3].push_back(static_cast<std::uint8_t>((residual >> 24) & 0xFFU));
   }

   std::uint8_t *at = out;
   std::memcpy(at, kMagic, sizeof(kMagic));
   at += sizeof(kMagic);
   put_u32(at, width);
   put_u32(at, height);
   put_u32(at, kPlanes);

   for (std::uint32_t plane = 0; plane < kPlanes; ++plane) {
      std::vector<std::uint8_t> packed;
      const bool usePacked = pack(planes[plane].data(), planes[plane].size(), packed)
         && packed.size() < planes[plane].size();
      const std::vector<std::uint8_t> &body = usePacked ? packed : planes[plane];
      put_u32(at, static_cast<std::uint32_t>(planes[plane].size()));
      put_u32(at, static_cast<std::uint32_t>(body.size()));
      *at++ = usePacked ? kPacked : kStored;
      if (!body.empty()) {
         std::memcpy(at, body.data(), body.size());
         at += body.size();
      }
   }

   return static_cast<std::size_t>(at - out);
}

bool decode(const std::uint8_t *encoded, std::size_t size, std::uint32_t width, std::uint32_t height, float *out)
{
   if (encoded == nullptr || out == nullptr || width == 0 || height == 0) return false;
   const std::size_t pixels = static_cast<std::size_t>(width) * height;
   if (size < 20) return false;

   const std::uint8_t *at = encoded;
   if (std::memcmp(at, kMagic, sizeof(kMagic)) != 0) return false;
   at += sizeof(kMagic);
   const std::uint32_t storedWidth = get_u32(at);
   const std::uint32_t storedHeight = get_u32(at);
   const std::uint32_t storedPlanes = get_u32(at);
   if (storedWidth != width || storedHeight != height || storedPlanes != kPlanes) return false;

   std::vector<std::uint8_t> planes[kPlanes];
   for (std::uint32_t plane = 0; plane < kPlanes; ++plane) {
      if (static_cast<std::size_t>(at - encoded) + 9 > size) return false;
      const std::uint32_t rawSize = get_u32(at);
      const std::uint32_t bodySize = get_u32(at);
      const std::uint8_t flag = *at++;
      // The encoder writes exactly one byte per pixel into every plane, so a
      // stream that says anything else is refused before unpack can size an
      // allocation from it: a 20-byte crafted header would otherwise ask for
      // gigabytes and take the process down with bad_alloc.
      if (rawSize != pixels) return false;
      if (flag != kStored && flag != kPacked) return false;
      if (static_cast<std::size_t>(at - encoded) + bodySize > size) return false;
      if (flag == kPacked) {
         if (!unpack(at, bodySize, rawSize, planes[plane])) return false;
      } else {
         planes[plane].assign(at, at + bodySize);
      }
      at += bodySize;
   }

   std::vector<std::uint32_t> levels(pixels, 0);
   std::size_t cursor[kPlanes] = {0, 0, 0, 0};
   for (std::size_t index = 0; index < pixels; ++index) {
      if (cursor[0] >= planes[0].size() || cursor[1] >= planes[1].size()
         || cursor[2] >= planes[2].size() || cursor[3] >= planes[3].size()) return false;
      const std::uint32_t residual = static_cast<std::uint32_t>(planes[0][cursor[0]++])
         | (static_cast<std::uint32_t>(planes[1][cursor[1]++]) << 8)
         | (static_cast<std::uint32_t>(planes[2][cursor[2]++]) << 16)
         | (static_cast<std::uint32_t>(planes[3][cursor[3]++]) << 24);
      const std::int32_t delta = unzigzag(residual);

      const std::size_t x = index % width;
      const bool hasLeft = x > 0;
      const bool hasUp = index >= width;
      const std::int32_t left = hasLeft ? static_cast<std::int32_t>(levels[index - 1]) : 0;
      const std::int32_t up = hasUp ? static_cast<std::int32_t>(levels[index - width]) : 0;
      const std::int32_t upLeft = (hasLeft && hasUp) ? static_cast<std::int32_t>(levels[index - width - 1]) : 0;
      const std::int32_t prediction = predicted_level(hasLeft, hasUp, left, up, upLeft);
      const std::int32_t value = prediction + delta;
      levels[index] = static_cast<std::uint32_t>(std::max(0, value));

      out[index] = depth_of(levels[index]);
   }

   return true;
}

} // namespace prismshade::windows::depthcodec
