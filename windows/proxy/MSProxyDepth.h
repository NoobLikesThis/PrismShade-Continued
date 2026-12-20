#pragma once

// The shared-memory handoff for the proxy path.
//
// The injector's bridge page is what carries a shared handle out of the client
// on the mapped route.  A proxy DLL has no injector and therefore no bridge
// page, so the record travels through a named shared-memory section instead:
// the producer writes one small record and the frame's own bytes behind it,
// and the external depth host maps the same section, copies the frame and
// forwards it on the existing depth pipe.
//
// Bytes, not a handle: a shared GPU texture created on the client's device
// outlives the window that made it, and every session that left one behind
// ended shortly after.  The take is a staging read on the producer's own
// device, so nothing of the client's survives the window.
//
// Same rules as the bridge page: odd/even sequence around a write, plain stores
// only, one writer and any number of readers.

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <d3d11.h>

#include <cstddef>
#include <cstdint>
#include <vector>

namespace prismshade::windows {

struct ProxyDepthRecord {
   volatile std::uint64_t sequence;   // odd while a record is being written
   std::uint64_t handle;               // marker, not a GPU handle: bytes live behind it
   std::uint64_t frame;
   std::uint64_t writtenMilliseconds;
   std::uint32_t width;
   std::uint32_t height;
   std::uint32_t format;               // DXGI_FORMAT
   std::uint32_t pid;                  // producer, so a reader can sanity-check
   std::uint32_t rowBytes;             // width * 4; rows arrive compacted, no pitch
   std::uint32_t payloadBytes;         // rowBytes * height
   std::uint32_t reserved0;
   std::uint32_t reserved1;
};

// The record owns its page and the frame starts on the next one, so a reader
// never shares a cache line with the sequence it orders against.
constexpr std::size_t ProxyDepthPayloadOffset = 4096;
// Forty megabytes covers 4K R32 depth; the pages behind an anonymous section
// commit only where the producer writes.
constexpr std::size_t ProxyDepthPayloadBytes = 40u * 1024u * 1024u;

// Name of the section for a target process, in the local namespace so it never
// crosses a session boundary.
void proxy_depth_section_name(std::uint32_t pid, wchar_t (&name)[96]);

// Written by the render thread just before each risky call.
extern volatile LONG gCaptureStage;

// Producer: copies `depth` into the section with rows compacted and publishes
// the record that describes them.  False on any failure, which leaves the
// previous record untouched.
// Exact swap-chain size, set from the attach path (0 disables the check).  Depth
// is only the scene when it is the size of the frame being drawn: 1024x1024
// shadow cascades pass a 1024 floor and then publish a shadow map as depth.
void proxy_depth_expect(std::uint32_t width, std::uint32_t height);

// One predicate for selection and capture: the record carries four-byte R32
// depth, so only these formats can be published.
bool proxy_depth_format_supported(DXGI_FORMAT format);

bool proxy_depth_capture(ID3D11Device *device, ID3D11DeviceContext *context,
   ID3D11Texture2D *depth, std::uint64_t frame);

// Blocks on the queued staging copy and publishes it; for the sample seam,
// where there is no next Present to drain it.
bool proxy_depth_drain(ID3D11DeviceContext *context);

// Writes one captured frame as header + rows; used to look at the depth directly.
bool proxy_depth_snapshot(ID3D11DeviceContext *context, ID3D11Texture2D *depth,
   const wchar_t *path);

bool proxy_depth_open(std::uint32_t pid);
void proxy_depth_close();
// Non-zero once a frame has been published.  It marks a take, not a GPU surface.
std::uint64_t proxy_depth_handle();
// Copies the newest complete record.  False when nothing was published yet, the
// sequence moved during the copy, or the shape is nonsense.
bool proxy_depth_read(ProxyDepthRecord &record);
// Copies the frame that record names, as compacted R32 floats.  False under the
// same conditions as a read, plus a payload that disagrees with its record.
bool proxy_depth_copy(std::vector<float> &pixels);

// Raw view of the section, for saying why a read was rejected: the sequence alone
// separates "producer has not written yet" from "record was torn mid-copy".
bool proxy_depth_raw(std::uint64_t *sequence, std::uint64_t *handle,
   std::uint32_t *width, std::uint32_t *height);

}
