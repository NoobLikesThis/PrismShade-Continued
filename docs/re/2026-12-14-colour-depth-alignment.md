# Colour / depth pairing — the fix (2026-12-14)

Status: **fixed and confirmed visually on the rim light** (2026-12-14, commit
`9c12a3d`, ship `DEEF2F80…FF6E`).

Goal: the client's colour and its scene depth must arrive at the overlay as the
same client frame, be drawn together, and be resampled together when the output
is upscaled — never colour N against depth N-1.

The working trade, accepted by the reviewer: **both may sit one frame behind**
(the previous finished frame), as long as they are the *same* frame and stay
together through the overlay's final pass.

---

## 1. Why the old checks lied

`ALIGN colour-frame=N depth-frame=N delta=0` is not evidence. Both records were
stamped with `present_colour_count()` in the same OM call, so the numbers were
equal no matter which pixels the surfaces actually carried. `SYNC` rates only
prove both streams are publishing at the same rate, not that they are the same
frame.

What matters:

- `SYNC … src=present` and the `DEPTH status` line prove the producers are live;
- the **visual check on a moving rim light** proves the pixels are paired;
- `ALIGN` is a bookkeeping line, nothing more.

---

## 2. The actual timing (measured live, 2026-12-14)

The stub runs once per frame on the OM export (`DxCacheOmRecord`, the first
`OMSetRenderTargetsAndUnorderedAccessViews` bind after a Present):

- **Present N** flips buffer A (frame N colour) and returns.
- **The first OM bind of frame N+1** binds the scene depth DSV. Before the
  engine clears it, its content is the **finished frame N-1's depth**, not
  frame N's.
- **Colour copied here from the presented buffer** is frame N's colour.

So copying the just-presented colour beside the depth at the same boundary
produced **colour N + depth N-1**: depth one frame behind colour. That was the
offset seen on the rim light across every earlier build, including builds that
tried to fix it by delaying only the publish (`pendingPublish`), which made it
worse: the colour record was delayed one frame while the *single live* depth
surface kept being overwritten, so the overlay drew an even older colour against
the newest depth.

Second bug in the same area: `DxCachePresentHook` (the dxgi slot the loader
patches) also called `copy_presented_colour` before forwarding, producing a
second colour copy inside Present whose slot was the one later published. That
put colour one full frame ahead of the depth copied at the OM bind. It now
**forwards only**; there is exactly one colour copy per frame, at the OM bind.

---

## 3. What fixed it

Three changes together. None of them introduces a cross-process wait on the
client's render thread.

### 3.1 Copy the previous frame's colour beside the previous frame's depth

- `hook_present_colour` records the presented buffer texture (via
  `GetCurrentBackBufferIndex()` read **before** forwarding Present, then
  `GetBuffer`) into `gPresentedTexture`.
- On the next Present it rotates the prior texture into
  `gPreviousPresentedTexture`.
- At the OM bind, `copy_presented_colour` copies **`gPreviousPresentedTexture`**
  (frame N-1 colour, still intact in the flip-model buffer until the client
  renders into it next) into the slot.
- `gpu_copy_depth` copies the depth bound at that same OM bind (frame N-1 depth)
  into the **same slot index** of the depth ring.

Both are frame N-1, copied in the same OM call. The trade: one frame behind,
together.

### 3.2 Matching 5-slot rings, both handles published as one record

- Colour: `gColourShared[5]`, `D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX`,
  **key 0 acquired and released inside the copy** (plain lock, producer never
  waits on the overlay). This is the shape documented in
  `docs/re/2026-12-02-client-colour.md`.
- Depth: `gGpuShared[5]`, `D3D11_RESOURCE_MISC_SHARED` (plain shared, no
  mutex; a depth-format texture refuses `MISC_SHARED_KEYEDMUTEX` anyway).
- Slot index `s` means "colour slot `s` and depth slot `s` are one client
  frame". `copy_presented_colour` scans for a free colour slot and returns `s`;
  `gpu_copy_depth(context, depth, s)` writes the matching depth slot.
- `publish_gpu_handoff` writes `kGpuHandle[0] = gGpuToken[s]`, width, height,
  present count, and also `kColourDepthHandle = gGpuToken[s]`.
  `publish_colour_handoff(page, s)` writes the colour handle for the same `s`.
  The overlay reads the colour block and the paired depth handle together.
- Global frame id: `gGpuFrames` is set by `publish_gpu_handoff` and carried in
  `colour[7]`; `gColourFrames` increments once per published pair, so `SYNC`
  rates are real.

New bridge field: `windows/bridge/MSBridgeLayout.h`

```cpp
inline constexpr std::uintptr_t kColourDepthHandle = 0x1E40; // u64: depth ring handle paired with the published colour slot
```

### 3.3 The overlay samples the paired depth, not the live shared depth

Previously the overlay kept one opened live depth surface (`sharedDepthSrv_`)
and drew whatever content it had at GPU draw time — the client could overwrite
it between the colour publish and the overlay's draw, which is how the pair
drifted even when the records matched.

Now:

- `ColorFrame` (`windows/transport/MSColorPacket.h`) carries
  `pairedDepthHandle`.
- `MSOverlayFeed::receive_bridge` reads `kColourDepthHandle` with the same
  double-read stability check as the colour block and fills
  `fresh.pairedDepthHandle`.
- `OverlayRender::ColourSlot` gains `depthHandle`, `depthShared`, `depthView`.
  `import_color` opens the paired depth handle on the overlay device once per
  handle (SRV format `R32_FLOAT` for typeless/D32) and sets
  `pairedDepthTexture_` / `pairedDepthSrv_`.
- `draw` picks
  `depthInput = (clientColour_ && pairedDepthSrv_) ? pairedDepthSrv_ : sharedDepthSrv_`
  and the existing full-screen final pass samples colour and paired depth at the
  same output UVs, writing `SV_Depth` into `outputDepth_` (the surface ReShade
  and the add-on read via `depth_shader_view()` / `PrismShadeOverlayDepthView`).
  Colour and depth are therefore resampled together in the final pass, which is
  also what keeps them aligned under output scaling.
- `delayDepth` is now `!directColour_ && !clientColour_`: the capture path's
  one-frame hold-back no longer applies to client colour, because client colour
  already arrives as a matched pair.
- The stub's composite fallback (`gpu_copy_colour`) still exists for the
  pre-Present window and stands down once the Present pair path publishes
  (`gPresentColourLive`).

---

## 4. The failed attempt (do not repeat): a cross-process pair gate

First fix tried: one 4x4 `MISC_SHARED_KEYEDMUTEX` texture as a pair gate shared
between client and overlay; the stub held it across depth copy + colour copy +
publish, the overlay held it across its draw. It did guarantee pairing — and it
dropped the client to **13–15 fps** and colour publish to ~25/s.

Why: a keyed-mutex `AcquireSync` across two devices/processes waits on the
other side's GPU work. Holding one shared key across the producer's copy and
the consumer's draw serializes the two processes. This is the same measured
lesson as `docs/re/2026-12-02-client-colour.md` ("one shared surface with a key
handoff ... depth 357/s, colour 34/s").

Rule: **no key handoff across processes on the client's render thread.** Plain
key-0 locks held only for the producer's copy, ring slots scanned for a free
one, and the overlay never holding a surface the producer is about to write.
The matching-ring-slot design gives pairing without any cross-process wait.

---

## 5. Changes by file

- `windows/stub/MSDepthStub.cpp`
  - `gPreviousPresentedTexture`; `hook_present_colour` rotates the captured
    buffer; `copy_presented_colour` copies the previous presented texture into a
    free colour slot, releases the slot key, returns slot + seen, publishes
    nothing itself.
  - `gGpuShared[5]` / `gGpuToken[5]` depth ring; `gpu_copy_depth(context, depth, slot)`
    returns bool, copies into the given slot; `gGpuPublishedSlot`.
  - `publish_gpu_handoff` / `publish_colour_handoff` publish both handles for
    the same slot, plus `kColourDepthHandle`; `kColourSlots == kGpuDepthSlots`
    static_assert.
  - `DxCacheOmRecord` paired block: colour copy → depth copy into same slot →
    publish both; `DxCachePresentHook` forwards only; no `pendingPublish`, no
    gate mutex.
- `windows/bridge/MSBridgeLayout.h`: `kColourDepthHandle = 0x1E40`.
- `windows/transport/MSColorPacket.h`: `ColorFrame::pairedDepthHandle`.
- `windows/overlay/MSOverlayFeed.h/.cpp`: read `kColourDepthHandle` with the
  colour record; fill `ColorFrame::pairedDepthHandle`.
- `windows/overlay/MSOverlayRender.h/.cpp`: `ColourSlot` depth fields;
  `import_color` opens paired depth per handle; `pairedDepthTexture_/Srv_`;
  `draw` samples paired depth for client colour; `delayDepth` excludes client
  colour.
- `windows/overlay/MSWindowsOverlay.cpp`: unchanged call flow (unused
  pair-gate/re-check experiment removed).

---

## 6. Live evidence (ship `DEEF2F80…FF6E`, 2026-12-14 19:19)

Roblox `32840`, launcher `57768`, overlay `22220`, `Session.ini`:
`outputHeight=0 frameGeneration=0 captureFps=30 accent=E9A0A0 snow=1`.

```
COLOUR source=client
CAPTURE released: client colour live
COLOUR SOURCE present
DEPTH status=7 reason=Scene depth available frame=2132 colour-frame=2650 size=1920x1080 uploaded=1 validated=0 shared=1 age=0ms
ALIGN colour-frame=2579 depth-frame=2579 delta=0
SYNC depth=2579 colour=2579 depth-rate=119/s colour-rate=119/s seen=119/s lag-binds=0 src=present
FRAME swap=1920x1080 draw=0.87-0.89ms present=101-105fps capture=101-105fps frame-gen=0 depth-bands=1 depth-copy=0
IMPORT calls=2590 ok=2590 busy=0
```

- fps restored to the client's rate (105 fps overlay present, no gate stall);
- colour and depth publish at identical rates (119/s each) with matched pairs;
- `IMPORT ok == calls`, `busy=0`;
- Roblox, launcher, injector and overlay all alive after the run;
- user confirmed visually: alignment fixed.

---

## 7. Rules for whoever touches this next

1. **Colour and depth are copied in the same OM call and published with the
   same frame id.** The colour record carries the depth ring handle
   (`kColourDepthHandle`); the slot index is the pair.
2. **Copy `gPreviousPresentedTexture`, not the buffer just flipped.** The depth
   bound at the first OM bind after Present N is frame N-1's; colour N beside it
   is always one frame ahead.
3. **Never use one shared keyed mutex as a cross-process gate.** No `AcquireSync`
   held across copy+publish or across the consumer's draw. Key 0 in, key 0 out,
   held only for the copy; scan ring slots for a free one.
4. **No GPU work and no resource creation inside Present.** `DxCachePresentHook`
   forwards only; `hook_present_colour` records the chain and the buffer
   texture; all copies run on the OM export.
5. **Overlay samples the paired depth (`pairedDepthSrv_`), not the live
   `sharedDepthSrv_`,** for client colour. The final pass resamples colour and
   depth together at output UVs; effects read `outputDepthSrv_` written by that
   pass, not the live shared surface.
6. **Verify by eye on a moving rim light**, plus `SYNC … src=present`,
   `DEPTH status=7 … shared=1`, `FRAME` fps and `IMPORT ok==calls`.
   `ALIGN delta=0` alone proves nothing.
7. Diagnostics inside the client's OM hook must not do file I/O (`depth_diag`
   gated behind `PRISMSHADE_DEPTH_DIAG=1`).

---

## 8. Still to do after this

- Re-enable output upscaling (`outputScale: p1440` → `Session.ini outputHeight=1440`)
  and frame generation on top of the paired path, and confirm visually that the
  2560×1440 output and the two presented frames stay paired with depth.
- Known separate issue: depth with the game's own upscaler ON
  (`docs/re/2026-12-13-handoff-current-state.md` §1).
- Frame generation remains a 0.5 cross-fade, capped 2× (`docs/open-issues.md` §6).

Fixed in commit `9c12a3d` on `main`; shipped in kit `DEEF2F80…FF6E`
(`C:\Users\Kai\Downloads\PrismShade-ship`).
