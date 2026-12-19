# Colour/depth pair measurement — 2026-12-19 (live session, commit 2d1deb0)

> **Follow-up (commit `3fe34be`, same day).** This document measures the pre-fix
> `2d1deb0` pair (colour N with depth N+1). The immediate fix in `50c402c`/fgfix7 delayed
> the published depth slot one pair and was live-checked on the 0.751 client
> (`pair=presented`, `paired=1`, `depth-sampled=1`). Commit `3fe34be` replaces that with
> rotating-wrapper parked-depth pairing (`pair=delayed`) using a reused-buffer detector,
> ring-epoch and consecutive-present guards, and fail-closed handling; the delayed path
> was mock-validated during development but has no automated CTest coverage, and no
> live `pair-align` measurement is recorded for `3fe34be` in this repository. See
> [docs/ARCHITECTURE-2026-12-19-new-engine.md](../ARCHITECTURE-2026-12-19-new-engine.md)
> for the current pairing code and limits.

Scope: read-only measurement of the live PrismShade stack on Roblox 0.751
(`launcher 13228`, `injector 67148`, `overlay 7720`, `Roblox 52708`). No live
process was changed, restarted, or injected into further. Worktree
`agent-diag` at `2d1deb0`.

Tool: `tools/diag/pair-align.cpp` (see `tools/diag/README.md`).

## Verdict

**The bridge pair publishes colour frame N with depth of frame N+1.** The paired
depth content is one frame **ahead** of the colour content. Stub pairing offset —
not spatial mapping, the overlay raw pass, the own-engine chain, or framegen
crossfade — is the root cause of the SSR / RimLight / MXAO misalignment.

The overlay raw pass samples both surfaces in one draw and copies depth into
`outputDepth_` for the engine (`MSOverlayRender.cpp:1658-1674`); the engine binds
that same surface directly as `DEPTH` (`MSEffectRuntime.cpp:1951-2067`,
`1361-1363`). Once the pair is one frame off, every depth-reading effect is one
frame off against the colour it composites over.

## Live bridge state

From `%TEMP%\prismshade-bridge-52708.txt`, base `0x21465fe0000`:

- `SYNC ... pair=presented changes=0` for the whole run.
- FRAME: `present=240.0fps capture=120.0fps frame-gen=1 ... paired=1 depth-sampled=1`.
- Bridge fields read consistently: `kColourDepthHandle (0x1E40)` == `kGpuHandle
  (0x16D0)`, `kGpuFrame == kColourFrame`, `kColourDepthFrame == kColourFrame`,
  scene viewport `0,0,1920,1080`.
- `pair-align` over 120 consecutive pairs (`keyTimeouts=0`, `openFailures=0`):
  `pairChoice=1 pairChanges=0 samePair=1`, colour slot cycle and paired depth
  handle cycle locked one-to-one across the 5-slot ring.

Colour surface: 1920x1080, `DXGI_FORMAT_R8G8B8A8_UNORM` (28), 1 sample.
Paired depth surface: 1920x1080, `R32_TYPELESS` (39) read as `R32_FLOAT`.
Depth values `min=0.00000 max=0.01677 mean=0.00572`, `cleared=0.000`,
`zero=0.285` — valid reversed-Z scene depth (sky 0, near geometry near/z).

## Spatial mapping is clean

`pair-align --frames 4 --full 1 --radius 4`:

```
SPATIAL frame=143742 radius=4 best=(0,0) score=0.19821 score@0,0=0.19821
```

An RGB edge overlay (`--dump`) of the same-frame pair showed depth edges tracing
the avatar silhouette (hat, hair, arms, torso, legs) and block edges directly on
the colour edges. No pixel shift, scale mismatch, viewport mismatch, or format
problem. `--full 1` at 1920x1080 also showed full-resolution colour and depth
shapes identical.

## Temporal measurement: depth leads colour by one frame

The live screen was the static avatar/studio scene, so whole-frame edge cosine
was dominated by static edges (`LAG +0` ≈ `LAG +1` ≈ 0.302). The character idle
animation still changes a small number of silhouette pixels per frame. Matching
the **frame-to-frame change maps** (depth change vs colour change) removes the
static background:

```
DIFFMOTION depthChangeEnergy=0.0000001 samples=119
DIFFLAG -2 score=0.01481 n=117
DIFFLAG -1 score=0.01654 n=118
DIFFLAG +0 score=0.02313 n=119
DIFFLAG +1 score=0.17842 n=118
DIFFLAG +2 score=0.01834 n=117
VERDICT: DEPTH IS 1 FRAME(S) AHEAD OF COLOUR (depth[i] matches colour[i+1], change-map score 0.178415)
```

Repeat runs gave the same peak (`+1`: 0.2080/78 samples and 0.2068/1 sample).

Concrete pixel trace on dumped full-resolution frames (stride-4 numbers; frames
115076 → 115077 → 115078):

- At `115077`, 84 pixels changed in depth (e.g. `(830,348)` D: 0.01081 → 0.00159).
  At those same pixels colour change `115076→115077` was **0.00192** mean (no
  change; C76 == C77 exactly at those pixels), while colour change
  `115077→115078` was **0.05808** mean, with 60 pixels changing > 0.02.
- Strong colour-change pixels `115077→115078` (246 px) had depth change
  `115076→115077` mean **0.000662**, but `115077→115078` mean **0.000001**.

So pair frame N carries the depth pose that colour only reaches at pair N+1.

## Why the stub produces this

`windows/stub/MSDepthStub.cpp`:

- `copy_presented_colour` (`:4537`) copies depth from the DSV passed to the first
  `OMSetRenderTargets` bind after Present and copies colour from
  `gPresentedTexture` (`:4578-4585`, chosen because `depthChanged == false` when
  the client reuses one depth resource; live `changes=0`).
- Both are copied into the same ring slot (`:4658-4681`) and published as one
  pair by `DxCacheOmRecord` (`:4434-4444` → `publish_gpu_handoff`, `:3313-3335`,
  sets `kColourDepthHandle = gGpuToken[gGpuPublishedSlot]`, and
  `publish_colour_handoff`, `:3721-3735`).

The old assumption ("same depth resource means the depth at that bind is the
same frame as the just-presented colour") does not hold on this client. On the
live 0.751 client the depth bound at that boundary already contains the next
frame's scene depth, so pairing it with the just-presented colour yields colour
N + depth N+1. Pairing with the previous presented colour (the pre-2d1deb0
behaviour) would be N-1 + N+1, two frames apart. fgfix6 reduced the offset from
two frames to one but did not remove it.

The `depthChanged` heuristic only sees resource identity; it cannot detect that
the reused resource's content is already one frame ahead.

## Single best fix

**Delay the paired depth handle by one pair in the stub.** Keep copying the
current depth into the current ring slot each pair, but publish the depth slot
written on the previous pair with this pair's colour slot:

- In `copy_presented_colour` (`windows/stub/MSDepthStub.cpp:4537`), track
  `static unsigned gPrevDepthSlot = 0; static bool gHavePrevDepth = false;`
  and return the paired depth slot separately from the colour slot:
  `pairedDepthSlot = gHavePrevDepth ? gPrevDepthSlot : slot; gPrevDepthSlot = slot; gHavePrevDepth = true;`
  (or skip publishing on the very first pair so no startup frame uses the
  1-frame case).
- In `DxCacheOmRecord` (`:4434-4444`), set `gGpuPublishedSlot = pairedDepthSlot`
  before `publish_gpu_handoff(page)`, and keep
  `publish_colour_handoff(page, colourSlot)` for the colour slot. Do not change
  the colour copy or the overlay: `ColorFrame::pairedDepthHandle` already
  decouples the depth handle from the colour slot index, and steady state maps
  colour slot `s` to depth slot `s-1`, which is stable per colour handle.

Prediction after this change: pair frame N holds colour pose N with depth pose N
(the depth slot from pair N-1 held pose N). `pair-align --frames 120 --full 0`
should show `DIFFLAG +0` as the peak and
`VERDICT: paired surfaces are same-frame`.

## Ruled out / secondary

- **Overlay raw pass / engine chain:** raw pass samples `ringView_` and
  `pairedDepthSrv_` in the same fullscreen draw (`MSOverlayRender.cpp:1658-1664`),
  point-loads both at the same pixel because `fullDepthPoint` is true (1920x1080
  paired depth, full viewport), and the engine receives `outputDepth_`
  (`:1672-1674`) directly with no intermediate resample
  (`MSEffectRuntime.cpp:1975-1998` binds the SRV on `outputDepth_`).
- **Spatial mismatch / dynamic resolution:** bridge viewport full 1920x1080;
  spatial scan peak `(0,0)`; 1:1 point path active.
- **Framegen crossfade:** the manual post-FX path blends two already-processed
  frames (`MSOverlayRender.cpp:1710-1720`), which can add 50/50 double-edge
  ghosting at 240 fps, but it cannot produce a one-frame depth-vs-colour content
  offset inside each processed frame. The bridge pixel evidence shows the offset
  exists before the overlay touches either surface.
