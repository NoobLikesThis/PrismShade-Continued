#pragma once
// One layout for the bridge page, shared by every writer and reader.
//
// The page was carved up ad hoc and two features collided twice: the fault
// record's thread id landed on the factory counters, and its register snapshot
// landed on the slot counters and the thunk slot.  Every offset lives here now,
// so a new field is an edit in one place and an overlap is a compile-time
// duplicate instead of a silent zero.

#include <cstddef>
#include <cstdint>

namespace psbridge {

inline constexpr std::uintptr_t kFaultRecord = 0x760;   // code, rip, info0, info1, tid, count
inline constexpr std::uintptr_t kFaultRegisters = 0x7A0; // rax..rdi, r12..r15
inline constexpr std::uintptr_t kFaultStack = 0x800;     // top of the faulting stack
// 0x900..0xA00 is the release-name block written by the host; keep clear.

// Bring-up bisect switches.  The injector raises one from its stop-early mode
// and the stub reads it; they used to live at 0x380/0x390/0x3A0, which are the
// shared-depth record's own fields, so a depth publish flipped routes and the
// park flag overwrote the published format word.
// 0x308..0x330 is the free band between the detour slot and the capture
// request; 0x350/0x358 are the request's own PSSetShader/clear entries.
inline constexpr std::uintptr_t kBisectNoTrampoline = 0x308;   // no-trampoline/breakpoint route retired
inline constexpr std::uintptr_t kBisectInlineOm = 0x310;       // write-patch the OM entry
inline constexpr std::uintptr_t kBisectParkBeforeWrite = 0x318; // stop before flipping the entry
inline constexpr std::uintptr_t kBisectEarlyStop = 0x320;      // stop-early stage (was 0x370)
inline constexpr std::uintptr_t kBisectDecodePark = 0x328;     // decode-only park (was 0x378)

// Page identity.  The stub, the overlay and the runtime are separate binaries
// built at different times, so a reader must be able to tell a page written by
// another layout from its own.  Low 32 bits are a magic, high 32 the layout
// version; zero means a build that predates the word and is accepted as legacy.
inline constexpr std::uintptr_t kBridgeIdentity = 0x370; // u64
inline constexpr std::uint32_t kBridgeMagic = 0x42525350; // "PSRB"
inline constexpr std::uint32_t kBridgeLayoutVersion = 1;
inline constexpr std::uint64_t kBridgeIdentityValue =
   static_cast<std::uint64_t>(kBridgeMagic)
   | (static_cast<std::uint64_t>(kBridgeLayoutVersion) << 32);

// True when the page at `base` was written by a layout this build understands.
// Zero is a page from a build that predates the word and is accepted as legacy;
// any other value must match exactly.
inline bool bridge_identity_ok(std::uintptr_t base, std::size_t size)
{
   if (base == 0 || size < kBridgeIdentity + sizeof(std::uint64_t)) return false;
   const std::uint64_t value =
      *reinterpret_cast<volatile const std::uint64_t *>(base + kBridgeIdentity);
   return value == 0 || value == kBridgeIdentityValue;
}

inline constexpr std::uintptr_t kFactoryCounters = 0xB00; // 4 x u64: tables, hooked, adopted, attempts
inline constexpr std::uintptr_t kFactorySlots = 0xB20;    // 5 x u64: calls on factory slots 9..13
inline constexpr std::uintptr_t kFactoryThunk = 0xB50;    // u64: in-image CreateDXGIFactory1 thunk

// Minimal slot-33 body: how many OM calls entered the detour and the last depth
// view it was handed.  Written on the client's render thread, read by `watch`.
inline constexpr std::uintptr_t kOmRecordCount = 0xB60;   // u64: slot-33 entries
inline constexpr std::uintptr_t kOmRecordDsv = 0xB68;     // u64: last DSV pointer
// The live route, published by the slot-33 body so the offset puller can record
// what the client actually calls instead of guessing from the module image:
//   kOmOriginal  the entry the host replaced (the forward target)
//   kOmTable     the client's context table (a heap copy, launch-specific)
//   kOmClear     table[53], d3d11's clear entry, the anchor the table was found by
inline constexpr std::uintptr_t kOmOriginal = 0xB70;      // u64: forward target
inline constexpr std::uintptr_t kOmTable = 0xB78;         // u64: live table address
inline constexpr std::uintptr_t kOmClear = 0xB80;         // u64: table[53] (clear)

// Depth thumbnail: the recorded view copied to a staging texture and reduced to
// a 32x18 grid of depth values, so the host can prove the pointer is a live
// depth target rather than a stale address.  Header: width, height, format,
// tick, sample count.  Grid: 32x18 float32, row-major, at 0xC00 (page is 0x2000).
inline constexpr std::uintptr_t kDepthThumbHeader = 0xB88; // 5 x u64
inline constexpr std::uintptr_t kDepthThumb = 0xC00;      // 32 x 18 float32
inline constexpr std::uintptr_t kDepthThumbWidth = 32;
inline constexpr std::uintptr_t kDepthThumbHeight = 18;

// The live-route words end where the thumbnail header begins.  Each is one u64
// and the five are contiguous, so a widened or moved field is a compile error
// instead of a silent overwrite of the thumbnail's width.
static_assert(kOmRecordCount + sizeof(std::uint64_t) <= kOmRecordDsv,
   "the OM record count overlaps the last-DSV word");
static_assert(kOmRecordDsv + sizeof(std::uint64_t) <= kOmOriginal,
   "the last-DSV word overlaps the forward target");
static_assert(kOmOriginal + sizeof(std::uint64_t) <= kOmTable,
   "the forward target overlaps the live table");
static_assert(kOmTable + sizeof(std::uint64_t) <= kOmClear,
   "the live table overlaps the clear entry");
static_assert(kOmClear + sizeof(std::uint64_t) <= kDepthThumbHeader,
   "the clear entry overlaps the depth thumbnail header");

// Every distinct depth view the client binds, with the shape it has and a score
// that guesses whether it is the frame's depth or a shadow atlas.  Six words per
// entry: pointer, width, height, format, entries, score.  The thumbnail above is
// taken from the best-scoring entry, so the pixels prove the rated view.
inline constexpr std::uintptr_t kDsvTable = 0x1500;       // 8 x 6 x u64
inline constexpr std::uintptr_t kDsvTableCount = 0x1680;  // u64: entries in use

// Per-frame probe: a 24x16 centre box of the rated depth view, copied and read
// every 16 ms, so the host can measure the capture rate rather than assume it.
// Header: width, height, format, tick, frames, box width, box height.  Values at
// 0x1700 as float32 (1536 bytes, page is 0x2000).
// Why a multisampled (graphics 9 and 10) depth was or was not published:
// marker, format, samples, width<<32|height, stage.
inline constexpr std::uintptr_t kMsaaNote = 0x1D80;         // 5 x u64
inline constexpr std::uintptr_t kDepthProbeHeader = 0x1688; // 7 x u64
inline constexpr std::uintptr_t kDepthProbe = 0x1700;       // 24 x 16 float32
inline constexpr std::uintptr_t kDepthProbeWidth = 24;
inline constexpr std::uintptr_t kDepthProbeHeight = 16;

// GPU handoff for the host route: the rated depth copied into a shared texture
// on the GPU and published by NT handle, with no CPU readback per frame.  Mode
// 0 = count only (baseline for the frame-rate measurement), 1 = GPU copy,
// 2 = GPU copy plus the CPU readback.  The 2 Hz thumbnail always runs.
inline constexpr std::uintptr_t kGpuHandle = 0x16D0;   // u64: NT shared handle
inline constexpr std::uintptr_t kGpuWidth = 0x16D8;    // u64
inline constexpr std::uintptr_t kGpuHeight = 0x16E0;   // u64
inline constexpr std::uintptr_t kGpuFrame = 0x16E8;    // u64: binds counted
inline constexpr std::uintptr_t kGpuMode = 0x16F0;     // u64: 0/1/2

// Client colour, published beside the depth handoff: the frame's bound colour
// target copied into a keyed-mutex shared surface by the client, read here by
// handle.  Same five words the depth block uses, one surface over.  The words
// sit below the sampler block and above the page end.
inline constexpr std::uintptr_t kColourHandle = 0x1DC0; // u64: shared handle
inline constexpr std::uintptr_t kColourWidth = 0x1DC8;  // u64
inline constexpr std::uintptr_t kColourHeight = 0x1DD0; // u64
inline constexpr std::uintptr_t kColourFrame = 0x1DD8;  // u64: copies counted
inline constexpr std::uintptr_t kColourFormat = 0x1DE0; // u64: DXGI_FORMAT
// Why the copy took the path it did, written last in its pair so a torn read is
// visible.  Stage: 1 deferred context, 2 no base, 3 no target, 4 format/shape
// refused, 5 surface create failed, 6 key wait timed out, 7 copied.  Seen packs
// the last refused or considered target as width << 32 | height.
inline constexpr std::uintptr_t kColourSeen = 0x1DE8;    // u64
inline constexpr std::uintptr_t kColourStage = 0x1DF0;   // u64
// The depth handoff's frame counter at the instant the colour copy ran.  Read
// beside the colour frame, it makes the pair self-proving: equal numbers mean
// both surfaces are one client frame, with no reader-side skew.
inline constexpr std::uintptr_t kColourDepthFrame = 0x1DF8; // u64
// Live pair for the rate check: the depth frame count and the colour frame count
// as of the end of the last bind that published both.  Read once a second, their
// slopes are the two delivery rates.
inline constexpr std::uintptr_t kColourSync = 0x1E00;   // 2 x u64: depth, colour
// The viewport the client rendered the 3D scene into, in pixels: left, top,
// right, bottom.  Under Dynamic Resolution Scaling the scene occupies a
// top-left sub-rect of the full-size colour and depth textures and is upscaled
// when compositing; a consumer that samples depth 1:1 against the drawable sees
// the sub-rect in the corner instead of the scene.  Full size means no scaling.
inline constexpr std::uintptr_t kSceneViewport = 0x1E10; // 4 x u64
// Which producer wrote the colour block last: 1 = the composited target (OM
// path), 2 = the presented frame (Present hook).  A session that shows 1 has
// not armed Present and is therefore the soft, tonemapped composite.
inline constexpr std::uintptr_t kColourSource = 0x1E30;  // u64
// A ring shape the presented frame needs, packed like kColourSeen (width,
// height, format, samples).  The Present body writes it when the ring does not
// match - after a resize or a fullscreen toggle - because it may not create
// surfaces itself; the OM path reads it, rebuilds the ring there and clears it.
inline constexpr std::uintptr_t kColourWant = 0x1E38;    // u64
inline constexpr std::uintptr_t kColourDepthHandle = 0x1E40; // u64: depth ring handle paired with the published colour slot
// Diagnostic: which colour pairing the last pair used (0 = previous presented,
// 1 = just-presented, 2 = just-presented with the depth saved from the previous
// pair) and how often the depth view alternated between pairs.
inline constexpr std::uintptr_t kPairDebug = 0x1E48;      // 2 x u64

// Under-UI switch, written by the overlay into the client's bridge page and
// read by the client stub at the scene/UI boundary.  0 = off (default: the
// overlay grades the composited frame as before), 1 = the stub grades the 3D
// scene before Roblox draws its UI and the overlay only draws its own menu.
inline constexpr std::uintptr_t kUnderUi = 0x1E58;       // u64: 0 = off, 1 = on
// Written by the stub: 1 once its scene grade has run successfully, 0 when
// off or unsupported.  The overlay only skips its own chain on this ack, so an
// old or failing stub never leaves the picture ungraded.
inline constexpr std::uintptr_t kUnderUiAck = 0x1E60;    // u64: 0/1
// Overlay heartbeat in GetTickCount64() milliseconds while under-UI is on;
// the stub stops grading when it goes stale (overlay killed or crashed).
inline constexpr std::uintptr_t kUnderUiHeartbeat = 0x1E68; // u64: ms
// The active PrismShadeColor look, written by the overlay from its saved preset
// and read by the stub's under-UI pass: saturation, contrast, exposure,
// sharpness, vignette (5 x f32).
inline constexpr std::uintptr_t kUnderUiParams = 0x1E70; // 5 x f32
// In-client scene effect module API published by PrismShadeSceneFx.dll into
// this bridge page: [0] magic 0x50534658, [1] set_device, [2] grade,
// [3] release, [4] shutdown, [5] uses_depth, [6] ready (0 loading, 1 ready,
// 2 failed), [7] status, [8..15] reserved.
// 0x1E90, not 0x1E80: the five under-UI params end at 0x1E84 and used to share
// their last four bytes with this block's magic word.
inline constexpr std::uintptr_t kSceneFxApi = 0x1E90; // 16 x u64
inline constexpr std::uintptr_t kScenePresetPath = 0x20000; // wchar_t[520]
inline constexpr std::uintptr_t kSceneFxError = 0x21000;    // char[512]
inline constexpr std::size_t kScenePresetPathChars = 520;
inline constexpr std::size_t kSceneFxErrorChars = 512;
// Cross-process under-UI scene service: the client stub resolves its 3D scene
// colour and depth into shared textures and asks the overlay's engine to grade
// them before Roblox composites its UI. 8 x u64:
// [0] request frame (client writes, increments per request)
// [1] done frame (overlay writes after the engine render)
// [2] shared colour handle, [3] shared depth handle
// [4] width, [5] height, [6] colour DXGI format
// [7] ready (overlay writes 1 when its engine is loaded and under-UI is on)
// 0x1FA8: the free tail of the first page after the camera block.  It sat at
// 0x1F00, which the scene-FX block now needs for its full sixteen words.
inline constexpr std::uintptr_t kUnderUiScene = 0x1FA8; // 8 x u64
// Client RVA of the global VisualEngine pointer and the view-matrix offset
// inside the VisualEngine object, written by the injector from the offsets dump
// so the stub's measured-camera read follows the build.
inline constexpr std::uintptr_t kVisualEngineRva = 0x1FE8; // u64
inline constexpr std::uintptr_t kVisualEngineViewMatrix = 0x1FF0; // u64
// Measured game camera published by the client stub for FX camera following and
// steady-effects reprojection. 17 x f32 at kCamera: worldToView row-major 3x4
// (12 floats), then projectionX, projectionY, nearPlane, verticalFovRadians,
// aspect. Valid/tick/sequence are written after the floats so a reader that
// checks the sequence around them never sees a torn camera. The overlay writes
// kCameraWanted = 1 while a camera consumer is active.
// worldToView is in the column-vector convention (view * world): rows are the
// camera's right, up and back axes and the fourth column holds the view
// translation. Projection terms are positive, fov is vertical and in radians,
// aspect is width/height, and nearPlane is published only when exactly one depth
// convention yields a plausible value - otherwise the block stays invalid.
inline constexpr std::uintptr_t kCamera = 0x1F40;       // 17 x f32 = 68 bytes
inline constexpr std::uintptr_t kCameraValid = 0x1F88;  // u64: 0/1
inline constexpr std::uintptr_t kCameraTick = 0x1F90;   // u64: GetTickCount64 ms
inline constexpr std::uintptr_t kCameraSequence = 0x1F98; // u64: odd while writing, even after
inline constexpr std::uintptr_t kCameraWanted = 0x1FA0; // u64: overlay request (0/1)
static_assert(kPairDebug + 2 * sizeof(std::uint64_t) <= kUnderUi,
   "the pair debug words overlap the under-UI switch");
static_assert(kUnderUi + sizeof(std::uint64_t) <= kUnderUiAck,
   "the under-UI switch overlaps its ack");
static_assert(kUnderUiAck + sizeof(std::uint64_t) <= kUnderUiHeartbeat,
   "the under-UI ack overlaps the heartbeat");
static_assert(kUnderUiHeartbeat + sizeof(std::uint64_t) <= kUnderUiParams,
   "the under-UI heartbeat overlaps the params");
static_assert(kUnderUiParams + 5 * sizeof(float) <= kSceneFxApi,
   "the under-UI params overlap the scene module API");
static_assert(kSceneFxApi + 16 * sizeof(std::uint64_t) <= kCamera,
   "the scene module API overlaps the camera block");
static_assert(kBisectNoTrampoline + sizeof(std::uint64_t) <= kBisectInlineOm,
   "the bisect switches overlap each other");
static_assert(kBisectInlineOm + sizeof(std::uint64_t) <= kBisectParkBeforeWrite,
   "the bisect switches overlap each other");
static_assert(kBisectParkBeforeWrite + sizeof(std::uint64_t) <= kBisectEarlyStop,
   "the bisect switches overlap each other");
static_assert(kBisectEarlyStop + sizeof(std::uint64_t) <= kBisectDecodePark,
   "the bisect switches overlap each other");
// 0x330 is BridgeCaptureOffset (MSDepthPacket.h), the start of the capture
// request; this header does not include that one, so the bound is literal.
static_assert(kBisectDecodePark + sizeof(std::uint64_t) <= 0x330,
   "the bisect switches overlap the capture request");
static_assert(kBisectParkBeforeWrite + sizeof(std::uint64_t) <= kBridgeIdentity,
   "a bisect switch overlaps the page identity");
static_assert(kBridgeIdentity + sizeof(std::uint64_t) <= 0x380,
   "the page identity overlaps the shared-depth record");
static_assert(kCamera + 17 * sizeof(float) <= kCameraValid,
   "the camera floats overlap the camera flags");
static_assert(kCameraValid + sizeof(std::uint64_t) <= kCameraTick,
   "the camera valid flag overlaps its tick");
static_assert(kCameraTick + sizeof(std::uint64_t) <= kCameraSequence,
   "the camera tick overlaps its sequence");
static_assert(kCameraSequence + sizeof(std::uint64_t) <= kCameraWanted,
   "the camera sequence overlaps the wanted flag");
static_assert(kCameraWanted + sizeof(std::uint64_t) <= kUnderUiScene,
   "the camera block overlaps the under-UI scene handshake");
static_assert(kUnderUiScene + 8 * sizeof(std::uint64_t) <= kVisualEngineRva,
   "the under-UI scene handshake overlaps the VisualEngine RVA");
static_assert(kVisualEngineRva + sizeof(std::uint64_t) <= kVisualEngineViewMatrix,
   "the VisualEngine RVA overlaps its view-matrix offset");
static_assert(kVisualEngineViewMatrix + sizeof(std::uint64_t) <= 0x2000,
   "the VisualEngine view-matrix offset runs past the bridge page");

// Read-only sampler: host publishes a DSV vtable anchor and object candidates;
// the payload validates them and copies depth on its own timer.
inline constexpr std::uintptr_t kDsvAnchor = 0xA00;       // u64: ID3D11DepthStencilView vtable (remote)
inline constexpr std::uintptr_t kDsvCandidates = 0xA08;   // 8 x u64: object candidates
inline constexpr std::uintptr_t kDsvCount = 0xA50;        // u64: candidate count
inline constexpr std::uintptr_t kSamplerMode = 0xA58;     // u64: 2 = armed

} // namespace psbridge
