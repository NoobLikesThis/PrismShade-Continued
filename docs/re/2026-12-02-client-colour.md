# Client colour, delivered beside depth (2026-12-02)

Live on Roblox `version-a6be0dc9d0dd480e` (749, PE stamp `d9a40754`), overlay
`bad87e4`-era menu code, colour hooks added on top.

## The producer

The depth stub already runs on the client's render thread from the host's
slot-33 write (`DxCacheOmRecord`).  The same call that publishes the frame's
depth carries the frame's **first render target**, so the colour copy is taken
there, after the depth handoff, on the same client frame:

- the target is this build's `R10G10B10A2_UNORM`, 4x multisampled, 1920x1080;
- `ResolveSubresource` lands it in a single-sample shared surface of the same
  format (a plain `CopyResource` would be refused for MSAA);
- the copy starts two seconds after the first frame bind, so start-up
  deserialisation is never inside it;
- only the immediate context carries the copy: the keyed-mutex pair around a
  deferred command list would release the key before the copy executed.

## Two slots, key 0 in and out

One shared surface with a key handoff (producer releases 1, consumer takes 1 and
returns 0) is throttled by the consumer: the producer cannot start the next copy
until the overlay has taken the previous one.  Measured: depth 357/s, colour
34/s.

Two alternating shared surfaces, both using **key 0 for acquire and release**,
behave as a plain lock:

- the producer locks the free slot, resolves into it, unlocks it, publishes
  `handle + frame`, then switches;
- the overlay locks whichever handle the client just published, copies it into
  its own texture, unlocks, and never holds the slot the producer is writing.

Result on the same session: `depth-rate=358/s colour-rate=358/s`, then
360/360, 363/363 — every client frame carries a colour copy.  A rare `stage=6`
is one frame skipped because the overlay still held that slot; the next frame
continues in lockstep.

## Frame identity and the proof line

The colour handoff publishes `gGpuFrames`, the same counter the depth handoff
wrote a moment earlier in the same bind, so **colour frame == depth frame by
construction**.  `ALIGN`/`SYNC` is logged once a second:

```
SYNC depth=2424 colour=1706 depth-rate=358/s colour-rate=358/s
SYNC depth=2790 colour=2072 depth-rate=360/s colour-rate=360/s
```

The absolute counters differ because colour started later (two-second arm); the
slopes are the two delivery rates and they match.

## Consumer

- `MSOverlayFeed::receive_bridge` reads the colour block beside the depth
  handoff (handle, width, height, frame, format, seen, stage, depth-at-copy,
  sync pair), logs a stage change, and publishes a `ColorFrame`.
- `OverlayRender::import_color` keeps two opened shared surfaces and locks the
  published one; key 0 both ways, `validate` accepts equal keys as a lock.
- The overlay prefers client colour over window capture; when it goes stale for
  a second the capture restarts on its own (`startable` refuses while fresh).

## Where it lives

```
windows/bridge/MSBridgeLayout.h        colour block at 0x1DC0..0x1E10
windows/stub/MSDepthStub.cpp           gpu_copy_colour, two slots, stage notes
windows/overlay/MSOverlayFeed.cpp      bridge read, ColorFrame, SYNC line
windows/overlay/MSOverlayRender.cpp    two-slot import, R10G10B10A2 support
windows/transport/MSWindowsFrame.cpp   equal-key lock accepted
```

Formats accepted by the producer: `R8G8B8A8_UNORM`, `B8G8R8A8_UNORM`,
`R10G10B10A2_UNORM`.  Anything else (HDR float, SRGB swapchain) is refused with
`stage=4` and the session stays on window capture.
