#pragma once

// The shared-surface handoff for the proxy path.
//
// The injector's bridge page is what carries a shared handle out of the client
// on the mapped route.  A proxy DLL has no injector and therefore no bridge
// page, so the record travels through a named shared-memory section instead:
// the producer writes one small struct, the external depth host maps the same
// section and forwards the handle on the existing depth pipe.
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

namespace prismshade::windows {

struct ProxyDepthRecord {
   volatile std::uint64_t sequence;   // odd while a record is being written
   std::uint64_t handle;              // shared handle of the depth texture
   std::uint64_t frame;
   std::uint64_t writtenMilliseconds;
   std::uint32_t width;
   std::uint32_t height;
   std::uint32_t format;              // DXGI_FORMAT
   std::uint32_t pid;                 // producer, so a reader can sanity-check
};

// Name of the section for a target process, in the local namespace so it never
// crosses a session boundary.
void proxy_depth_section_name(std::uint32_t pid, wchar_t (&name)[96]);

// Producer: copies `depth` into a shared texture owned by `device` and writes a
// record naming it.  The texture is created on first use and again whenever the
// surface's shape changes.  Returns false on any failure, which leaves the
// previous record untouched.
extern volatile LONG gCaptureStage;

bool proxy_depth_capture(ID3D11Device *device, ID3D11DeviceContext *context,
   ID3D11Texture2D *depth, std::uint64_t frame);

// Reader: maps the section for a target process.  False until the producer
// exists, which is normal traffic before the first sampled frame.
// Writes one captured frame as header + rows; used to look at the depth directly.
bool proxy_depth_snapshot(ID3D11DeviceContext *context, ID3D11Texture2D *depth,
   const wchar_t *path);

bool proxy_depth_open(std::uint32_t pid);
void proxy_depth_close();
// The handle of the surface currently published, so a caller that already
// captured this frame can also record it somewhere else.  Zero before the first
// capture.
std::uint64_t proxy_depth_handle();
// Copies the newest complete record.  False when nothing was published yet, the
// sequence moved during the copy, or the shape is nonsense.
bool proxy_depth_read(ProxyDepthRecord &record);

// Raw view of the section, for saying why a read was rejected: the sequence alone
// separates "producer has not written yet" from "record was torn mid-copy".
bool proxy_depth_raw(std::uint64_t *sequence, std::uint64_t *handle,
   std::uint32_t *width, std::uint32_t *height);

}

