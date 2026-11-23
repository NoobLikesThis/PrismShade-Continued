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
   // The frame's own bytes, carried in the proxy section and uploaded on the
   // overlay's own texture.  The client's surface never leaves the client.
   SharedDepth = 7,
   DepthBytes = 8,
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
   // The client's own colour, published on the same Present hook as the depth.
   // Zero means the client is not publishing it and the overlay keeps capturing.
   std::uint64_t colorHandle = 0;
   std::uint64_t colorAdapter = 0;
   std::uint64_t colorFrame = 0;
   std::uint32_t colorWidth = 0;
   std::uint32_t colorHeight = 0;
   std::uint32_t colorFormat = 0;   // TextureFormat, not DXGI_FORMAT
   std::uint32_t colorReserved = 0;   // reason | dxgi format << 8 | samples << 24, when colorHandle is zero
};

constexpr std::size_t DepthHeaderSize = 96;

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
// Where the runtime publishes the address of its Present entry so the host can
// write the dispatch table itself, from outside the process.  Nothing in the
// client's memory is allocated or protected to make that happen.
constexpr std::size_t BridgeDetourOffset = 0x300;

// Capture request: {contextObject, hookEntry, armed}.  The runtime resolves the
// immediate context once, publishes it here with the entry that captures a bound
// depth view, and arms the flag.  The host clones that object's method table and
// writes slot 33 from outside, so the client's own table is never written by the
// image.  The view then arrives as an argument to OMSetRenderTargets instead of
// being asked of the context, which is the call that ended every sampler hand.
constexpr std::size_t BridgeCaptureOffset = 0x330;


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
   // The colour lane's last branch, written by the same record so a consumer that
   // already reads depth cannot miss it. 255 means the lane never ran at all.
   std::uint32_t colourReason;
   std::uint32_t colourReserved;
};

// The client's backbuffer, copied on the same Present call that publishes depth.
// Same shape as the depth record, one more field for the adapter LUID so the
// overlay opens it on the device that made it.
struct BridgeSharedColor {
   volatile std::uint64_t sequence;
   std::uint64_t handle;
   std::uint64_t frame;
   std::uint64_t adapter;
   std::uint32_t width;
   std::uint32_t height;
   std::uint32_t format;
   std::uint32_t reserved;
};
constexpr std::size_t BridgeSharedOffset = 0x380;
constexpr std::size_t BridgeSharedColorOffset = 0x1DC0;

// Why the colour lane published or refused this frame.  The client's Present
// thread cannot log (the mapped image runs without CRT), so the branch that
// returns early leaves its number here instead.  0 means published; see
// ColorStatusReason for the rest.
struct BridgeColorStatus {
   volatile std::uint64_t sequence;
   std::uint32_t reason;
   std::uint32_t dxgiFormat;
   std::uint32_t samples;
   std::uint32_t width;
   std::uint32_t height;
   std::uint32_t reserved;
};
constexpr std::size_t BridgeColorStatusOffset = 0x1E00;

// One number per branch that can stop the colour lane, so the overlay log names
// the refusal instead of showing an empty record.
constexpr std::uint32_t ColorReasonPublished = 0;
constexpr std::uint32_t ColorReasonFormat = 1;
constexpr std::uint32_t ColorReasonMultisample = 2;
constexpr std::uint32_t ColorReasonCreate = 3;
constexpr std::uint32_t ColorReasonSharedHandle = 4;
constexpr std::uint32_t ColorReasonAcquire = 5;
constexpr std::uint32_t ColorReasonRelease = 6;

// Trampoline handoff.  The runtime resolves the entry, reads its prologue and
// publishes what it decoded; the host copies the bytes, rebases the RIP-relative
// operands, writes the image into the page it allocated, promotes it and flips
// the entry.  No page of the client's is written by injected code and nothing is
// relocated in-process.  Every live run that reached the copy/relocate step died
// with the entry never patched, and the run parked immediately before it stayed
// up for three seconds, so the whole patch is built on the outside.
struct BridgeRelayImage {
   volatile std::uint64_t sequence;   // odd while the record is being written
   std::uint64_t trampoline;          // page the host allocated for this
   std::uint64_t entry;               // entry the runtime resolved
   std::uint64_t detour;              // absolute jump target for the entry
   std::uint32_t bytes;               // bytes stolen from the entry
   std::uint32_t steps;               // decoded instructions, in order
};
// One decoded instruction of the stolen prologue.  The host needs the length and
// the immediate size to find a RIP-relative displacement, and nothing else.
struct BridgeRelayStep {
   std::uint32_t offset;
   std::uint8_t length;
   std::uint8_t immediateBytes;
   std::uint8_t ripRelative;
   std::uint8_t reserved;
};
constexpr std::size_t BridgeRelayOffset = 0x400;
constexpr std::size_t BridgeRelayStepsOffset = 0x440;
constexpr std::size_t BridgeRelaySteps = 8;
// Host acknowledgement: the even sequence it completed, so the runtime can log
// that the entry is live rather than guess from a stage word.
constexpr std::size_t BridgeRelayAckOffset = 0x4C0;
// Second relay slot: the mid-frame entry (the context's OMSetRenderTargets) needs
// its own record, steps and acknowledgement, because the Present record is
// completed and acknowledged by the time the depth view exists.
constexpr std::size_t BridgeRelay2Offset = 0x4C8;
constexpr std::size_t BridgeRelay2StepsOffset = 0x508;
constexpr std::size_t BridgeRelay2AckOffset = 0x548;
// Third slot: ClearDepthStencilView, which is the call this client hands a depth
// view to.  Record and steps live in the band below the first record.
constexpr std::size_t BridgeClearOffset = 0x200;
constexpr std::size_t BridgeClearStepsOffset = 0x240;
constexpr std::size_t BridgeClearAckOffset = 0x2C0;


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
   BridgeLaneSharedFormat,
   BridgeLaneColorHandle,
   BridgeLaneColorFrame,
   BridgeLaneColorWidth,
   BridgeLaneColorHeight,
   BridgeLaneColorFormat,
   BridgeLaneColorAdapter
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
