# Windows frame transport contract

> **Current note (2026-12-20).** The PSWF/PSDP named-pipe contract below is the legacy
> transport still used by `PrismShadeRuntime.dll` and the capture fallback. The client stub
> does not use it: it publishes 8-slot colour/depth rings, the under-UI block and the
> measured camera through the bridge page (`windows/bridge/MSBridgeLayout.h`). PSWF version
> 1 carries no camera; the bridge page does (`kCamera`).

Status: metadata/raw-depth codecs and named-pipe I/O implemented. The automatic overlay
opens shared color; shared depth resources and authoritative camera state remain future work.

`MSWindowsFrame.{h,cpp}` serializes a fixed 128-byte protocol-v1 packet in little-endian
order. It never sends pointers, native structure padding, depth pixels, guessed camera
values or raw DXGI format numbers. The packet describes color and depth from one producer
frame. A complete packet is passed to `Receiver::accept_packet`; failed decoding and failed
validation invalidate its current lease. Byte-stream I/O must assemble exactly 128 bytes
before calling it and reset the receiver on disconnect or reconnection.

## Wire layout

| Byte offset | Bytes | Field |
| --- | --- | --- |
| 0 | 4 | Magic: ASCII `PSWF` |
| 4 | 4 | Version: 1 |
| 8 | 4 | Packet size: 128 |
| 12 | 4 | Flags |
| 16 | 8 | Session identifier, nonzero |
| 24 | 8 | Frame index |
| 32 | 8 | Resource generation, nonzero |
| 40 | 8 | Adapter LUID bits |
| 48 | 8 | Color shared-resource handle token |
| 56 | 8 | Depth shared-resource handle token |
| 64 | 16 | Color width/height, depth width/height; four uint32 values |
| 80 | 8 | Color/depth `TextureFormat`; two uint32 values |
| 88 | 4 | Original depth sample count |
| 92 | 16 | Color viewport x/y/width/height; four uint32 values |
| 108 | 8 | Consumer acquire key |
| 116 | 8 | Consumer release key |
| 124 | 4 | Reserved: zero |

Flags are color-valid, depth-valid, viewport-valid, depth-direction-known, reversed-Z,
depth-resolved and keyed-mutex, in bits 0 through 6. The format enum is independent of
DXGI: unknown=0, RGBA8=1, BGRA8=2, RGB10A2=3, RGBA16Float=4, R32Float=5. Exported resources
are single-sample; depth's original sample count is 1, 2, 4 or 8, and a multisample source
requires the depth-resolved flag. Depth is exported as raw R32Float, with its direction
explicitly known. Source formats and resolve validation belong to the bridge.

An absent resource has zero dimensions and handle and an unknown format. Unknown depth
direction makes depth unavailable; omit its validity and related flags. Color can remain
valid without depth. With neither resource available, publish a zero-resource packet with
session/frame/generation identity to clear the old frame.

## Producer and consumer requirements

The codec checks metadata consistency; it cannot prove a handle opens, a texture's contents
match its descriptor, or the selected depth belongs to the scene. The bridge must
validate those facts before setting validity flags. The current color consumer opens on
the advertised adapter and compares actual texture descriptors before copying anything.
Shared depth opening remains future work.

Version 1 requires keyed-mutex resources with different consumer acquire/release keys.
The proposed first adapter uses legacy DXGI shared handle tokens, which are passed to
`OpenSharedResource` and are not handles to close with `CloseHandle`. NT handles need a
different version or an explicit handle-kind extension; never reinterpret one as the other.
Producer ownership starts at key 0, publishes to consumer key 1 and flushes the producer
context. Consumer acquisition is bounded, copies both resources into its own reusable
textures, completes that work and releases key 0. A partial acquisition failure releases
anything already acquired and bypasses the frame. Pipe notification alone is not a GPU
fence. This ownership scheme still needs the synthetic Windows GPU gate before adoption.

`AcquireSync` succeeds only at `S_OK`; `WAIT_TIMEOUT` and `WAIT_ABANDONED` must be handled
explicitly even though `SUCCEEDED` would accept them. Abandonment invalidates and rebuilds
the shared surface. The API constraints and handle-lifetime references are recorded in
[REFERENCES.md](../../docs/REFERENCES.md).

Session identifiers remain fixed per connection. Frame indexes strictly increase; reset
on reconnect before accepting another session. Resource generations increase when handles,
dimensions, viewport, formats, depth availability/direction, adapter or ownership keys
change. Receiver validation rejects changed resources in the same generation and rejects
older generations. A new generation also invalidates downstream temporal history.

`Receiver::fresh` uses consumer-local monotonic receive time and an explicit maximum age;
the caller must check it before use. It is only a resource lease check, not a synchronization
or producer-latency measurement. The caller must keep pipe backlog bounded and consume the
newest complete packet; old queued packets must not become apparently fresh just because
they arrived late. Producer lifetime and generation retirement require acknowledgement
or a bounded resource ring before integration. A receipt is not a producer release signal.

Camera state is unavailable in version 1. No projection, clip planes or camera pose is
invented. Geometry reconstruction and camera-aware temporal effects remain disabled until
a separately validated camera contract is available.

## Diagnostic raw-depth protocol

`MSDepthPacket.{h,cpp}` defines a separate 64-byte little-endian header with magic `PSDP`,
version 1, header size, status, PID, width, height, sample count, frame index, capture time
from GetTickCount64, draw vertices and eight reserved zero bytes. A candidate frame follows
with width times height float32 raw depth samples, row-major with no padding. Other statuses
have no pixel payload. Dimensions are bounded to 4096, at most 64 MiB; candidate samples
must equal one. Camera and depth direction are intentionally not inferred.

`MSWindowsPipe.cpp` assembles partial byte transfers with overlapped I/O, bounded waits
and cancellation that completes before temporary OVERLAPPED storage is released. The pipe
name is `PrismShadeDepth-<PID>` under the local named-pipe namespace; the server rejects
remote clients and permits one local viewer. The latest-frame publisher keeps pipe waits
outside graphics callbacks. The viewer rejects stale or out-of-order capture frames.

This CPU diagnostic packet is independent of the future `PSWF` GPU-sharing protocol.
It requires no adapter-LUID or shared-resource ownership claims. Pixel availability does
not prove scene classification, viewport matching, camera validity or effect compatibility.

## Automatic GPU color transport

`MSColorPacket.h` wraps the fixed 128-byte PSWF color-only metadata with an eight-byte
little-endian GetTickCount64 capture time, giving a fixed 136-byte record on the separate
`PrismShadeColor-<PID>` local pipe. The metadata codec's version/size/layout remain unchanged.
The wrapper requires color validity and rejects depth validity; raw depth remains on PSDP.
Freshness uses the producer capture time, not delayed receive time. The receiver also checks
session/frame/generation order with the existing Receiver.

The current bridge exports a single pooled keyed-mutex RGBA8/BGRA8 texture. Its producer
key is 0 and consumer key is 1. A descriptor or connection change advances generation.
The consumer checks the actual handle descriptor, copies into private storage on the
advertised adapter and releases producer key 0. A broken connection resets the receiver;
a new connection resets producer resources. Windows lifetime/synchronization/resize gates
still require execution. Shader geometry is not sourced from this color metadata.

## Session control protocol

PSC1 version 1 uses a separate account/session-local pipe and fixed 72-byte little-endian
packets. It carries discovery, renderer registration, state reports and duplicate activation,
with target/renderer/controller PID and creation identities, stage, error and bounded flags.
Magic, version, length, operation, stage and reserved bytes are validated. The registry
holds at most 16 targets. An account-only protected DACL rejects remote clients; both ends
validate actual peer identities and kit executable paths. Reporting runs on a worker and
does not change PSWF color or PSDP depth semantics. See
[ADR 0035](../../docs/adr/0035-windows-capture-and-manual-overlay-have-separate-lifecycles.md).
