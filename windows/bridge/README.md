# Windows bridge and client handoff

This directory holds the bridge page layout and the older publisher/diagnostic
sources. On the current `new-engine` path (`060cb4e`, 2026-12-20) the client
producer is `windows/stub/MSDepthStub.cpp` (built as `graphics_cache.dll`). See
[docs/ARCHITECTURE-2026-12-19-new-engine.md](../../docs/ARCHITECTURE-2026-12-19-new-engine.md)
for the end-to-end flow.

## Current path: shared colour and paired depth rings

`MSBridgeLayout.h` is the single bridge-page offset map shared by the stub, the
overlay and diagnostics. The page is 1 MiB (`kBridgeBytes` in
`windows/loaders/MSManualMap.cpp`); the page identity is at `0x370` (magic
`PSRB`, layout version 1, zero accepted as a legacy page). Bring-up bisect
switches sit at `0x308`..`0x328`, below the identity word, because `0x380`.. are
shared-depth record fields.

- `MSDepthStub.cpp` is mapped by `prismshade-injector.exe mapdisguised` and its
  hooks are seeded/installed from outside by `patchom` (or by the stub's
  `DxCacheStartThread` entry point during bring-up). The stub writes into a
  host-allocated bridge page; `%TEMP%\prismshade-bridge-<pid>.txt` holds
  `bridgeBase bridgeSize swapchainObject` so the overlay and `pair-align` can
  find it without touching the client.
- **Colour ring:** 8 slots of `D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX` textures.
  The stub acquires/releases key 0 only around its copy (zero timeout when
  scanning for a free slot); the overlay acquires key 0 with a bounded 6 ms wait
  and holds it until its draw has queued its sample, then releases it. Key 0 is
  a plain lock, not a cross-process handoff, so neither side waits on the other.
- **Depth ring:** 8 plain `D3D11_RESOURCE_MISC_SHARED` single-sample textures,
  matching the colour ring slot count. Single-sample depth is copied with
  `CopyResource`; multisampled depth is resolved by a deferred-context pixel
  shader pass into the shared slot (`resolve_msaa_depth`). The overlay opens the
  paired depth handle as an `R32_FLOAT` shader resource view.
- **Pairing:** `publish_gpu_handoff` writes the depth frame id, then the paired
  depth handle (`kColourDepthHandle`, `0x1E40`), then the depth handle; the
  colour block (`kColourHandle`, `0x1DC0`) follows with the same present-count
  frame id. On a non-reused back-buffer chain the depth copy and colour copy go
  into the same-index slot and both cells are published together (fail closed if
  either copy fails). On a rotating single back-buffer wrapper (the current
  0.751 flip-discard client, detected when consecutive Presents return the same
  buffer pointer), the newest depth is parked for one pair and the previous
  pair's parked depth slot is published beside this colour slot; epoch,
  consecutive-present and shape checks guard the partner, and mismatch fails
  closed (`kPairDebug` reports choice 2 / `pair=delayed`). The measurement and
  fix history is in
  [docs/re/2026-12-19-pair-measurement.md](../../docs/re/2026-12-19-pair-measurement.md).
- **Scene viewport:** `DxCacheRsSetViewports` records the viewport per bound DSV
  and the pair publishes `kSceneViewport` (`0x1E10`); the overlay applies the
  sub-rect in its depth sampling. `kColourWant` (`0x1E38`) lets Present request
  a ring rebuild for a new shape; the OM path performs the creation.
- **Under-UI and scene service:** `kUnderUi` (`0x1E58`) switch, `kUnderUiAck`
  (`0x1E60`), `kUnderUiHeartbeat` (`0x1E68`, ms; older than 500 ms is stale), five
  look floats (`0x1E70`), the scene-FX API (`0x1E90`, 16 words), the camera block
  (`0x1F40`..`0x1FA0`) and the 8-word scene handshake (`0x1FA8`: request, done,
  colour handle, depth handle, width, height, format, ready). The scene's shared
  depth is `R32_TYPELESS` filled by `CopyResource`; a single-sample source is never
  resolved.

The overlay's bridge reader (`windows/overlay/MSOverlayFeed.cpp`) double-reads
the colour identity words, GPU handoff words, paired depth handle and colour
frame id before accepting a frame. Accepted frames are queued (4 deep) and
logged as `COLOUR`, `ALIGN` and `SYNC ... pair=...` lines.

## Older diagnostic path (historical, still compiled for `PrismShadeRuntime.dll`)

The rest of this directory belongs to the earlier in-process runtime and pipe
diagnostic route and is not the current launcher path:

- `MSDepthCapture.cpp` observes immediate-context draws and Present via MinHook,
  records candidate depth attachments and performs diagnostic staging readbacks
  at most every 100 ms (no GPU completion wait or pipe I/O inside hooks). MSAA
  depth is unavailable on that route.
- `MSDepthPublisher.cpp` owns a latest-frame mailbox and a local single-client
  named pipe, with bounded overlapped writes.
- `MSColorPublisher.cpp` exports single-sample RGBA8/BGRA8 presented colour via
  a keyed-mutex shared texture and a metadata pipe (HDR and multisample colour
  are not exported).
- `MSSharedDepth.cpp` is the shared-depth reader used by the capture fallback.
- `MSRingLayout.h` and `MSColourRingProtocol.h` describe the host-owned
  three-slot colour ring experiment and Present-completion helpers retained for
  tests and old paths, not the stub's eight-slot bridge rings.

The old pipe/thumbnail path exported raw candidate pixels through
`MSDepthPacket`, not validated geometry or GPU handles; that limitation text is
kept in git history and the dated `docs/re/` notes. Current build/test steps are
in [../TESTING.md](../TESTING.md).
