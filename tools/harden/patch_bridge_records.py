"""Mask the depth records the runtime leaves in the client's memory.

The bridge page is the only place a mapped PrismShade image writes to in the
target.  Until now it stored a plain BridgeFrame -- frame number, capture time,
vertex count, size -- which is a readable record of exactly what the capture
does.  This patch gives the injector a per-session key, stores it in the page
itself, and XORs every frame field through a lane-mixed mask on both sides, so
a memory scan of the client sees noise where the record used to be.

XOR is an involution: encode and decode are the same call.
"""

import pathlib

NL = b"<NL>"


def patch(relative, edits):
    path = pathlib.Path(relative)
    data = path.read_bytes()
    newline = b"\r\n" if b"\r\n" in data[:4000] else b"\n"
    for old, new in edits:
        old_bytes = old.replace(NL, newline)
        new_bytes = new.replace(NL, newline)
        if new_bytes in data and old_bytes not in data:
            continue
        if old_bytes not in data:
            raise SystemExit(f"{relative}: anchor not found: {old[:70]!r}")
        data = data.replace(old_bytes, new_bytes, 1)
    path.write_bytes(data)
    print(f"patched {relative}")


# ── 1. transport: key slot, lane ids, mask ───────────────────────────────────
patch(
    "windows/transport/MSDepthPacket.h",
    [
        (
            b"constexpr std::size_t BridgeMarkerOffset = 0x3F8;",
            b"""constexpr std::size_t BridgeMarkerOffset = 0x3F8;
<NL>
// Per-session key slot.  The injector writes a fresh 64-bit key here when it
// commits the page; the runtime and the reader both take it from there.
constexpr std::size_t BridgeKeyOffset = 0x3F0;
<NL>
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
   BridgeLaneSamples
};
<NL>
inline std::uint64_t bridge_mask(std::uint64_t key, unsigned lane)
{
   std::uint64_t mixed = key + static_cast<std::uint64_t>(lane) * 0x9E3779B97F4A7C15ULL;
   mixed ^= mixed >> 31;
   return mixed;
}
<NL>
inline std::uint64_t bridge_field(std::uint64_t value, std::uint64_t key, unsigned lane)
{
   return value ^ bridge_mask(key, lane);
}
<NL>
inline std::uint32_t bridge_field32(std::uint32_t value, std::uint64_t key, unsigned lane)
{
   return static_cast<std::uint32_t>(value ^ bridge_mask(key, lane));
}""",
        )
    ],
)

# ── 2. loader: mint the session key into the page ───────────────────────────
patch(
    "windows/loaders/MSManualMap.cpp",
    [
        (
            b"         argument.bridgeSize = kBridgeBytes;",
            b"""         argument.bridgeSize = kBridgeBytes;
<NL>
         // The record mask key lives in the page itself, written once here
         // before the runtime reads it in publisher_set_bridge.
         const std::uint64_t bridgeKey = (GetTickCount64()
            ^ (static_cast<std::uint64_t>(targetPid) << 32)
            ^ reinterpret_cast<std::uint64_t>(bridge)) | 1;
         if (!write_remote(process, bridge + 0x3F0, &bridgeKey, sizeof(bridgeKey)))
            log("MANUALMAP bridge-key-write-failed\\n");""",
        )
    ],
)

# ── 3. runtime publisher: read the key, encode every field ──────────────────
patch(
    "windows/bridge/MSDepthPublisher.cpp",
    [
        (
            b"static unsigned long long bridgeBase = 0;",
            b"""static unsigned long long bridgeBase = 0;
static unsigned long long bridgeKey = 0;""",
        ),
        (
            b"   bridgeBase = usable ? base : 0;",
            b"""   bridgeBase = usable ? base : 0;
   bridgeKey = usable
      ? *reinterpret_cast<volatile std::uint64_t *>(static_cast<std::uintptr_t>(base) + BridgeKeyOffset)
      : 0;""",
        ),
        (
            b"   frame->headerBytes = static_cast<std::uint32_t>(DepthHeaderSize);",
            b"""   frame->headerBytes = bridge_field32(static_cast<std::uint32_t>(DepthHeaderSize), bridgeKey,
      BridgeLaneHeaderBytes);""",
        ),
        (
            b"   frame->payloadBytes = fits ? static_cast<std::uint32_t>(bytes) : 0;",
            b"""   frame->payloadBytes = bridge_field32(fits ? static_cast<std::uint32_t>(bytes) : 0, bridgeKey,
      BridgeLanePayloadBytes);""",
        ),
        (
            b"   frame->frame = header.frame;",
            b"   frame->frame = bridge_field(header.frame, bridgeKey, BridgeLaneFrame);",
        ),
        (
            b"   frame->capturedMilliseconds = header.capturedMilliseconds;",
            b"""   frame->capturedMilliseconds = bridge_field(header.capturedMilliseconds, bridgeKey,
      BridgeLaneMilliseconds);""",
        ),
        (
            b"   frame->drawVertices = header.drawVertices;",
            b"   frame->drawVertices = bridge_field(header.drawVertices, bridgeKey, BridgeLaneVertices);",
        ),
        (
            b"   frame->process = header.process;",
            b"   frame->process = bridge_field32(header.process, bridgeKey, BridgeLaneProcess);",
        ),
        (
            b"   frame->reason = static_cast<std::uint32_t>(fits ? header.reason : DepthReason::UnsupportedFormat);",
            b"""   frame->reason = bridge_field32(
      static_cast<std::uint32_t>(fits ? header.reason : DepthReason::UnsupportedFormat), bridgeKey,
      BridgeLaneReason);""",
        ),
        (
            b"   frame->width = header.width;",
            b"   frame->width = bridge_field32(header.width, bridgeKey, BridgeLaneWidth);",
        ),
        (
            b"   frame->height = header.height;",
            b"   frame->height = bridge_field32(header.height, bridgeKey, BridgeLaneHeight);",
        ),
        (
            b"   frame->samples = header.samples;",
            b"   frame->samples = bridge_field32(header.samples, bridgeKey, BridgeLaneSamples);",
        ),
    ],
)

# ── 4. controller: read the key, decode before anything reads a field ───────
patch(
    "windows/controller/MSWindowsController.cpp",
    [
        (
            b"         std::uint64_t lastSequence = 0;",
            b"""         std::uint64_t bridgeKey = 0;
         ReadProcessMemory(reader.get(), reinterpret_cast<LPCVOID>(bridgeAddress
               + prismshade::windows::BridgeKeyOffset), &bridgeKey, sizeof(bridgeKey), nullptr);
         std::uint64_t lastSequence = 0;""",
        ),
        (
            b"                   &frame, sizeof(frame), &got) || got != sizeof(frame)) break;",
            b"""                   &frame, sizeof(frame), &got) || got != sizeof(frame)) break;
            frame.headerBytes = bridge_field32(frame.headerBytes, bridgeKey, BridgeLaneHeaderBytes);
            frame.payloadBytes = bridge_field32(frame.payloadBytes, bridgeKey, BridgeLanePayloadBytes);
            frame.frame = bridge_field(frame.frame, bridgeKey, BridgeLaneFrame);
            frame.capturedMilliseconds = bridge_field(frame.capturedMilliseconds, bridgeKey,
               BridgeLaneMilliseconds);
            frame.drawVertices = bridge_field(frame.drawVertices, bridgeKey, BridgeLaneVertices);
            frame.process = bridge_field32(frame.process, bridgeKey, BridgeLaneProcess);
            frame.reason = bridge_field32(frame.reason, bridgeKey, BridgeLaneReason);
            frame.width = bridge_field32(frame.width, bridgeKey, BridgeLaneWidth);
            frame.height = bridge_field32(frame.height, bridgeKey, BridgeLaneHeight);
            frame.samples = bridge_field32(frame.samples, bridgeKey, BridgeLaneSamples);""",
        ),
    ],
)

print("bridge records are masked under a per-session key")
