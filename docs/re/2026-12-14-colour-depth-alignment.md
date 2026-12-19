# Colour / depth pairing — the fix (2026-12-14)

> **Historical / superseded for the current client (2026-12-19, `3fe34be`).**
> This write-up describes the old distinct-buffer pairing rule: at the first OM bind
> after Present, copy `gPreviousPresentedTexture` (and the depth bound there) so
> colour and depth are both the previous finished frame. The live 2026-12-19 client
> exposes a rotating single back-buffer wrapper (consecutive Presents return the same
> texture pointer; after Present that texture holds the previous colour while the
> OM-bound depth already holds the new frame). The 2026-12-19 measurement
> (`docs/re/2026-12-19-pair-measurement.md`, commit `2d1deb0`) found the old pair had
> colour N with depth N+1; commit `3fe34be` parks the newest depth for one pair and
> publishes the previous pair's parked depth slot with this colour slot
> (`pair=delayed`, guarded by ring epoch, consecutive-present and shape checks). The
> "copy `gPreviousPresentedTexture`" rule in §7.2 still applies only to the
> non-reused/alternating path in `copy_presented_colour`; do not apply it blindly to
> the current client. See
> [docs/ARCHITECTURE-2026-12-19-new-engine.md](../ARCHITECTURE-2026-12-19-new-engine.md).
> Everything below is kept as the 2026-12-14 history.

Status at the time: **fixed and confirmed visually on the rim light** (2026-12-14,
commit `9c12a3d`, ship `DEEF2F80…FF6E`). §1–§8 are the original pairing write-up;
§9 records the later 2026-12-14 audit fix pass on build sha256
`50B8FB37E2BD8161D42C4C8A47CE05A7682C9F7317ABCB91F28B3829DE9C27D2`.

Goal: the client's colour and its scene depth must arrive at the overlay as the
same client frame, be drawn together, and be resampled together when the output
is resized or scaled — never colour N against depth N-1.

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
  Correction from the audit pass: the colour block (`0x1DC0`) and the paired
  handle (`0x1E40`) are separate RPM reads per block, not one combined read.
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
- `draw` picked
  `depthInput = (clientColour_ && pairedDepthSrv_) ? pairedDepthSrv_ : sharedDepthSrv_`
  in this build. **Superseded by the audit pass (§9):** client colour now uses
  only `pairedDepthSrv_`, never falls back to the live `sharedDepthSrv_`, and
  `pairedDepthHandle == 0` clears the paired depth pointers. The existing
  full-screen final pass samples colour and paired depth at the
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
   `sharedDepthSrv_`,** for client colour. This became true for client colour
   only after the audit fix pass (§9); before that a missing paired handle fell
   back to `sharedDepthSrv_`. The final pass resamples colour and depth together
   at output UVs; `depth_shader_view()` returns `outputDepthSrv_` for client
   colour, which is what effects read.
6. **Verify by eye on a moving rim light**, plus `SYNC … src=present`,
   `DEPTH status=7 … shared=1`, `FRAME` fps and `IMPORT ok==calls`.
   `ALIGN delta=0` alone proves nothing.
7. Diagnostics inside the client's OM hook must not do file I/O (`depth_diag`
   gated behind `PRISMSHADE_DEPTH_DIAG=1`). Limitation: the env gate is not
   active on the `patchom` route, so `depth_diag` is unavailable there.

---

## 8. Still to do after this

- Output scaling is now sharpen-only at the game window's resolution (2026-12-14
  optimisation): `MSOverlayRender::resize` keeps the swapchain/window at the client
  size and enables the 5-tap sharpen pass when requested `outputHeight` exceeds the
  is non-zero (`p1080` or `p1440` both enable the 5-tap sharpen at the window's native
  resolution; off/0 disables it). It no longer renders at 2560×1440 or
  stretches through Present; colour and depth stay resampled together at the same
  output UVs into `outputDepth_` (same size as colour / ReShade DEPTH), and recording
  `read_frame` depth dimensions match colour under output height. Frame generation is
  independent (selecting output scale in the launcher no longer forces it on). Live
  measurement of both output scaling and frame generation is still not done
  (`Session.ini outputHeight=0 frameGeneration=0` in the checked runs).
- Known separate issue: depth with the game's own upscaler ON
  (`docs/re/2026-12-13-handoff-current-state.md` §1).
- Frame generation remains a 0.5 cross-fade, capped 2× (`docs/open-issues.md` §6).

Fixed in commit `9c12a3d` on `main`; shipped in kit `DEEF2F80…FF6E`
(`C:\Users\Kai\Downloads\PrismShade-ship`).

---

## 9. Audit fix pass (2026-12-14) — current state

Live-tested on build sha256
`50B8FB37E2BD8161D42C4C8A47CE05A7682C9F7317ABCB91F28B3829DE9C27D2`. Later
2026-12-14 changes (sharpen-only output scaling, capture exclusion/screenshot path,
UI restyle/launcher rewrite, review fixes) are folded in below; output scaling and
frame generation remain live-unmeasured.

### Stub (`windows/stub/MSDepthStub.cpp`)

- Pair attempt is **once per presented frame**, marked by `attemptedPresents`.
  A failed depth copy no longer retries the colour copy on every later OM bind
  of the same present. `DxCacheOmRecord` still runs on every OM call; the
  original frame-depth predicate order (`is_frame_depth`/`is_best_view`) is
  unchanged (the published-view short-circuit was reverted for resize/alternating
  view correctness).
- `copy_presented_colour` chooses and locks a free colour slot **first**, then
  copies depth into that same slot via `gpu_copy_depth`; colour is copied only
  if depth succeeded. Failure is stage 14, success stage 13; on failure the key
  is released, `gColourSlot` is not advanced, and nothing is published
  (fail-closed). Depth in the same slot is therefore the authority for a pair.
- `gpu_copy_colour` returns early on the live fast path unless `kColourWant` is
  pending.
- MSAA resolve caches SRV/RTV by source/target identity (released on device
  change and `DxCacheEnd`) instead of creating them per frame;
  `gGpuResolved` is released safely.
- Pairing note: `adopt_shared_depth`'s first-seen handle pinning is unchanged
  legacy behaviour; client colour depth no longer samples that surface.
- Rules from §7 are unchanged: colour + depth copied in the same OM call into
  the same slot, paired depth handle carried in the colour record, Present
  forwards only, no GPU work in Present, no cross-process key wait.

### Overlay (`MSOverlayRender.cpp/.h`, `MSOverlayFeed.cpp`, `MSWindowsOverlay.cpp`)

- Client colour depth uses only `pairedDepthSrv_`; it never falls back to the
  live `sharedDepthSrv_`. `pairedDepthHandle == 0` clears the paired depth
  pointers, and stale paired pointers are reset on generation/session change and
  on a key-busy import. `depth_shader_view()` returns `outputDepthSrv_` for
  client colour. In `draw`, `depthBinding` uses `pairedDepthSrv_` for client
  colour regardless of legacy shared-depth readiness, and `keepDepth` masks the
  `SV_Depth` write when no binding is present.
- No-depth draws use `depthKeepState_` so `SV_Depth=0` from an unbound SRV does
  not overwrite the cleared far plane. The first interpolated present also uses
  `depthKeepState_` (depth write masked so previous depth stays), and
  `presented_` increments only on a successful Present.
- Capture fallback: the `sharedDepth_` block runs only when `!clientColour_`;
  plain-shared depth is treated as held without a key wait, with the bounded
  key wait kept for keyed surfaces.
- Frame generation: `previousColor_` is created/copied/bound only when
  `frameGeneration_` is true (reset when disabled, width/height/format
  validated, lazy `ensure_previous_color`; it does not clobber `lastResult_`).
- Output scaling is sharpen-only at the game window's resolution: `resize` keeps
  the swapchain and window at the client size and turns on the existing 5-tap
  sharpening pass when requested `outputHeight` exceeds window height
  (`sharpenOutput_`; p1080 or p1440 enables it at the window's native resolution;
  off/0 disables it). This removes the 1.78× ReShade effect pixel
  cost, oversize overlay composition, 2560×1440 → 1080p Present stretch and menu
  UI rescale. `set_source_size` is recomputed at the end of `resize`, fixing
  stale scale flags. `PRISMSHADE_UI_SCALE` is derived from the renderer's actual
  `present_size` and normally cleared (the add-on falls back to 1.0). Colour and
  depth are resampled together at the same UVs into `outputDepth_` (same size as
  colour / ReShade DEPTH); recording `read_frame` copies depth with colour's
  dimensions under output height. Sharpen/box branches are mutually exclusive and
  downscale/upscale flags are exclusive: downscale is 4-tap box only, upscale is
  5-tap unsharp only.
- Unconditional `ClearRenderTargetView` removed; the fullscreen triangle
  overwrites every pixel.
- `drawRegardless` includes `editing`/`menuOpen`; overlay display refresh
  interval is set for all colour paths.
- Bridge reader waits on a high-resolution waitable timer against
  `{stopped event, timer}`. `BRIDGE` gpu handle and `DEPTH status`/source logs
  are rate-limited (state changes immediate, steady repeats <= 1 Hz; all fields
  and transitions kept). Thumbnail RPM reads are skipped while GPU shared depth
  is live.
- Win32/env churn cached: `PRISMSHADE_UI_SCALE` re-read only on change,
  alignment only when needed or invalidated by window messages, target window
  poll cached ~200 ms, hotkey poll ~60 Hz, log-only `GetClientRect`/DPI moved
  into the 1 Hz block.
- Capture/screenshot: overlay startup no longer sets `WDA_EXCLUDEFROMCAPTURE`;
  exclusion applies only while our own capture (window/desktop fallback) is
  active (`set_capture_exclusion(capture.active())`, logged
  `CAPTURE overlay-excluded=0/1`), and `DesktopCapture` saves/restores the
  previous affinity instead of forcing `WDA_NONE`. Normal sessions stay
  capturable so Snipping Tool/PrintScreen/display capture/screenshare show the
  shader output and menu; window/game capture of the Roblox window still sees
  raw game because the overlay is a separate top-level window (full-screen/
  display capture and direct overlay-window capture, if listed, show shaders).
  ReShade's screenshot path is fixed to `[SCREENSHOT] SavePath` (not the ignored
  `ScreenshotPath`); default screenshot key is PrintScreen.

### Live evidence (this build)

```
SYNC depth-rate=120/s colour-rate=120/s seen=120/s lag-binds=0 src=present
FRAME present=119-120fps draw=0.40-0.48ms present=0.33-0.39ms
```

- `SYNC` rates are handoff copy/publish rates per second; `FRAME present` is the
  overlay's own present rate.
- Overlay log lines reduced to ~state changes plus 1 Hz.
- ReShade startup compiles only preset/active effects (1-8 vs 653) with
  `SkipLoadingDisabledEffects=1`; no error 123, texture-not-found, or font
  errors.
- Launcher log sealing is incremental: `ReShade.plog` stayed ~10 KB, not
  hundreds of MB. `LogSealer` tracks file creation identity and offset, startup
  append-seals, and only closed plaintext logs are deleted (an open writer's log
  is left sealed in place).
- Loader: `PATCHOM swapchain reused=1`, private table scan 473 MB vs multi-GB
  full scan, `patchom` 1328 ms.
- Stub predicate order was kept (the published-view short-circuit was reverted
  so alternating views keep the original downsize-counter semantics).
- Frame generation and sharpen-only output scaling code was fixed but **not
  live-measured** in this run (`Session.ini outputHeight=0 frameGeneration=0`).
- Limitation: the `PRISMSHADE_DEPTH_DIAG` env gate is not active on the
  `patchom` route.

### Documentation corrections applied

- `2026-12-02-client-colour.md`: early composite route, two-slot ring, and
  Present-copy sections marked historical/superseded; overlay swapchain note
  corrected to bitblt `DISCARD`/2 (flip was tried and reverted).
- Pair contract: paired depth per colour slot is authoritative; failed depth
  copy publishes nothing.
