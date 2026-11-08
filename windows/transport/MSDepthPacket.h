#pragma once

#include <array>
#include <cstddef>
#include <cstdint>

namespace prismshade::windows {

enum class DepthReason : std::uint32_t {
   Candidate = 0, NoCandidate = 1, Multisample = 2, UnsupportedFormat = 3,
   ReadbackPending = 4, ReadbackFailed = 5, Stopped = 6,
   // A shared GPU texture instead of a pixel payload: the handle is carried in
   // drawVertices and the size in width/height.  Nothing crosses the CPU.
   SharedDepth = 7,
};

struct DepthHeader {
   DepthReason reason = DepthReason::NoCandidate;
   std::uint32_t process = 0;
   std::uint32_t width = 0;
   std::uint32_t height = 0;
   std::uint32_t samples = 0;
   std::uint64_t frame = 0;
   std::uint64_t capturedMilliseconds = 0;
   std::uint64_t drawVertices = 0;
};

constexpr std::size_t DepthHeaderSize = 64;

// Frame block the runtime stores into the bridge page the injector commits in
// the target.  The writer is the client's own render thread, so it performs
// plain stores only: no lock, no handle, no thread, no ntdll call.
struct BridgeFrame {
   volatile std::uint64_t sequence;   // odd while a frame is being written
   std::uint32_t headerBytes;
   std::uint32_t payloadBytes;
   std::uint64_t frame;
   std::uint64_t capturedMilliseconds;
   std::uint64_t drawVertices;
   std::uint32_t process;
   std::uint32_t reason;
   std::uint32_t width;
   std::uint32_t height;
   std::uint32_t samples;
   std::uint32_t reserved;
};
static_assert(sizeof(BridgeFrame) == 64, "bridge frame must stay one cache line");
// Payload starts on the next page so a reader never shares a cache line with
// the sequence it is ordering against.
constexpr std::size_t BridgePayloadOffset = 4096;
// Plain-store liveness counter the Present detour bumps before doing any work.
// It sits in the first page, clear of the frame header and the payload, so a
// reader can tell "the detour never ran" from "it ran and something later
// failed" even after the target is gone.
constexpr std::size_t BridgeMarkerOffset = 0x3F8;


// Per-session key slot.  The injector writes a fresh 64-bit key here when it
// commits the page; the runtime and the reader both take it from there.
constexpr std::size_t BridgeKeyOffset = 0x3F0;

// Shared-depth handoff written by the runtime's Present detour and read by the
// injector: the NT handle of the game's own depth surface plus its shape.  The
// overlay opens it on its own device, so depth reaches ReShade through the GPU
// with no readback and no reconstruction.
struct BridgeSharedDepth {
   volatile std::uint64_t sequence;   // odd while a record is being written
   std::uint64_t handle;
   std::uint64_t frame;
   std::uint32_t width;
   std::uint32_t height;
   std::uint32_t format;
   std::uint32_t reserved;
};
constexpr std::size_t BridgeSharedOffset = 0x380;


// Frame records are stored under this mask, not in the clear: a scan of the
// client's memory finds noise where the frame record would sit.  XOR with a
// lane-mixed key, so the same call encodes and decodes.
enum BridgeLane : unsigned {
   BridgeLaneHeaderBytes = 1,
   BridgeLanePayloadBytes,
   BridgeLaneFrame,
   BridgeLaneMilliseconds,
   BridgeLaneVertices,
   BridgeLaneProcess,
   BridgeLaneReason,
   BridgeLaneWidth,
   BridgeLaneHeight,
   BridgeLaneSamples,
   BridgeLaneSharedHandle,
   BridgeLaneSharedWidth,
   BridgeLaneSharedHeight,
   BridgeLaneSharedFormat
};


inline std::uint64_t bridge_mask(std::uint64_t key, unsigned lane)
{
   std::uint64_t mixed = key + static_cast<std::uint64_t>(lane) * 0x9E3779B97F4A7C15ULL;
   mixed ^= mixed >> 31;
   return mixed;
}


inline std::uint64_t bridge_field(std::uint64_t value, std::uint64_t key, unsigned lane)
{
   return value ^ bridge_mask(key, lane);
}


inline std::uint32_t bridge_field32(std::uint32_t value, std::uint64_t key, unsigned lane)
{
   return static_cast<std::uint32_t>(value ^ bridge_mask(key, lane));
}
constexpr std::size_t BridgePageBytes = 20 * 1024 * 1024;
using DepthPacket = std::array<std::uint8_t, DepthHeaderSize>;
DepthPacket encode_depth(const DepthHeader &header);
bool decode_depth(const DepthPacket &packet, DepthHeader &header);
std::uint32_t depth_payload_bytes(const DepthHeader &header);
const char *depth_reason(DepthReason reason);
bool scene_dimensions_match(std::uint32_t depthWidth, std::uint32_t depthHeight,
   std::uint32_t colorWidth, std::uint32_t colorHeight);
std::uint8_t depth_to_gray(float depth, bool invert);

}
