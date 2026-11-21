# Lossless Scaling's shape — the plan

Written 2026-11-21. Nothing built. Lossless Scaling is worth copying because it
does externally what this build already does externally: capture a window,
process the frame, present it in its own window.

## What Lossless Scaling actually is

A paid utility that does two separable things to any windowed application:

1. **Spatial upscaling.** The window is captured at its own resolution and
   presented larger — LS1, FSR, NIS and friends. One frame in, one frame out,
   no history.
2. **Frame generation.** Two consecutive captured frames are used to synthesise
   one in between, and the presentation rate is doubled. No engine support: it
   estimates motion from the images themselves.

Neither needs anything from the game. That is the whole reason it works on
titles that will never integrate anything — and it is exactly our situation.

## Where we already stand

| piece | ours |
| --- | --- |
| window capture | Windows.Graphics.Capture, already shipping |
| own presenter | `eurotrucks2.exe`, its own swapchain on its own window |
| effects | ReShade inside our process |
| depth | the client's own surface, real, one frame old |
| motion vectors | none — the same missing input DLSS wants |
| pacer | display / match-game / limited, already implemented |

Capture and presentation are done. What is missing is the scaling and the
interpolation, and both are ours to build without a licence gate, because they
work from the captured image rather than from the renderer.

## Part 1 — upscaling

**Inputs we have:** the finished colour frame. **What it needs:** colour only.

- FSR 1 (EASU + RCAS) is MIT, ships source, and is a spatial upscale — the one
  upscaler whose inputs we already hold.
- Cost: one pass. At 1080p → 1440p on this hardware, expect roughly 0.3–1 ms.
- Quality: below LS1's ML upscale, above a bilinear blit. Honest comparison needs
  a side-by-side on text-heavy UI, where spatial upscalers show their seams.

This is small, safe, and independent of everything else in this document.

## Part 2 — frame generation

**What it needs:** two frames and per-pixel motion between them. We have the
frames; the motion has to be estimated, exactly as Lossless Scaling does it.

Three ways, in order of effort:

1. **Duplicate.** Present each captured frame twice. Free, and visibly wrong:
   motion judders and input feels heavier. Not worth shipping.
2. **Block matching / pyramidal optical flow in a shader.** Estimate motion at
   quarter resolution, warp the previous frame, blend at t = 0.5. Self-contained,
   no licence, no SDK. Quality risk is disocclusion: whatever was hidden in the
   previous frame has no data, so it smears. UI in the captured frame is part of
   the image and will smear with everything else — Lossless Scaling has the same
   artefact, which is why its own notes tell people to hide HUDs.
3. **FSR 3 frame generation.** AMD's SDK is MIT but the interpolator expects the
   game's motion vectors and depth. Depth we have. Motion vectors we do not, and
   synthesising them is the same problem as (2) with more machinery.

**Latency, stated plainly:** interpolation needs the *next* frame before it can
present the one in between, so it adds one frame by construction. Lossless
Scaling adds the same frame. It is the opposite of the "one frame maximum" budget
the interface work is held to, and the two cannot both be true in the same
session — this is a mode, not a default.

**Pacing:** presenting twice per captured frame means our present rate must exceed
the game's. The pacer already has a limited mode; frame generation needs the
opposite — a multiplier — and a rule for what happens when the game's frame time
jitters. Uneven source frames produce uneven interpolated frames, which reads
worse than the judder it was meant to fix.

## What it costs, honestly

| piece | effort | risk |
| --- | --- | --- |
| FSR 1 upscale | small: one pass, existing chain | low |
| Frame duplication | trivial | quality unacceptable |
| Custom motion estimation | a research spike, not a ticket | halos, smearing, worse than native on 60 Hz sources |
| FSR 3 FG | blocked on motion vectors | same as above |

Also unavoidable: the game must be windowed or borderless. Exclusive fullscreen
cannot be captured, by us or by Lossless Scaling.

## Recommendation

1. **Build the upscaler first.** FSR 1 behind the effect chain, with a mode that
   presents the overlay at a chosen output resolution. Small, testable in an
   afternoon, and it is the half of Lossless Scaling people actually keep on.
2. **Treat frame generation as a spike with a quality gate**: if the interpolated
   output is not clearly better than the same frame rate without it, it does not
   ship. The gate matters because the artefact is subtle in a screenshot and
   obvious in motion.
3. **Do not promise the pair.** Upscaling costs nothing in latency; frame
   generation costs a frame. They are separate switches and separate claims.
