# SSR in our engine — the port plan

Written 2026-11-22. Reference implementation is the macOS engine's
`engine/shader/MSSSR.metal`, which solves the exact symptom reported here: the
reflection fading out as the camera pitches up. Plan only.

## Why the engine and not a ReShade effect

ReShade runs inside our process already — `prismshade-reshade.dll` is loaded by
the overlay, and the menu is its add-on — so "our engine" includes it. The
constraint is narrower than that sounds: **a `.fx` effect cannot hold a history
target.** It samples the current frame and its own uniforms, nothing that
survives a frame, which is why the macOS version solved this by owning the pass
chain and the history texture. The SSR chain therefore belongs to the overlay's
own draw, beside ReShade rather than inside it.

Ordering matters and is in our favour: the overlay draws the scene, then presents;
ReShade's hook runs its chain on that present. So a reflection pass in the
overlay's draw runs **before** ReShade, and the effects grade a frame that already
has reflections. The reverse — asking ReShade to produce them — is what has no
history.

So: the overlay grows an SSR chain, and ReShade keeps the effects that do not
need history.

## What the macOS implementation does, in its own order

| stage | function | what it establishes |
| --- | --- | --- |
| trace | `msshade_ssr_trace` | ray march in screen space against a depth pyramid, thickness scaled by slope, outputs radiance in alpha |
| blur H / V | `msshade_ssr_blur_h` / `_v` | roughness-driven spatial blur, variance-guided when temporal is on |
| resolve | `msshade_ssr_resolve` | neighbourhood-clamped history blend with depth, normal and hit-depth rejection |
| composite | `MSComposite.metal` | Fresnel, final blend, debug views |

The resolve is the part that matters for our symptom, and it is worth quoting
what it does *not* do: it never reprojects. Every sample is at the same uv. It
rejects history instead of moving it — depth gap, normal gap, hit-depth gap, and
a luminance-based reactivity term, all feeding a clamped YCoCg neighbourhood box.
That matters because it means **the resolve does not need camera matrices**, and
camera matrices are the one thing the Windows capture path cannot obtain.

## What we have, and what we do not

| input | macOS engine | ours |
| --- | --- | --- |
| colour | in-process target | the client's frame, full resolution |
| depth | in-process depth | the client's own depth, shared surface, one frame old |
| camera transform | read from buffer index 1, per frame | **none** |
| normals | derived | derive from depth, same way |
| history | owned | we will own it |
| projection info | known | unknown — depth is reversed-Z, need to confirm range empirically |

The plan therefore ports everything except `MSCameraProbe.mm`. Nothing downstream
of the trace depends on the camera.

## The chain we would build

1. **Prep.** A pass that reads the shared depth and writes a half-resolution
   depth pyramid plus normals packed the way the reference packs them (octahedral
   in two channels, hit depth in the third). One target, half res, R16G16B16A16.
2. **Trace.** Full-res march using the pyramid, `steps x (refines + 1)` bounded
   exactly as the reference bounds it, thickness from `ssrThickness` with slope
   scaling. Output radiance + alpha.
3. **Blur H, blur V.** Roughness-driven, two passes, kernel size quality-scaled.
4. **Resolve.** Neighbourhood-clamped history blend: 8-tap YCoCg box, depth gap
   rejection, normal gap rejection, hit-depth rejection, reactivity from luma.
   Ping-pong two history targets.
5. **Composite.** Fresnel, confidence from alpha, blend into the frame before
   ReShade runs — so downstream effects see a frame that already has reflections.

The **sky fallback** belongs in step 2 and is the direct answer to "it fades when
I look up": when a ray leaves the screen or hits far depth, resolve against a
constant environment colour estimated per frame from the upper band of the frame,
rather than returning zero confidence. The reference handles this with a mask;
ours should handle it with a resolved fallback, because our shots are outdoor
Roblox scenes with a large sky.

## Cost, honestly

At 1080p: prep and blur are cheap; the march dominates. The macOS numbers on an
M2 Pro at ~5.2 MP put the four-pass chain at ~50 ms with the pristine 80-iteration
budget, dropping to ~12 iterations on their Low tier. Our card is faster and our
resolution lower, but the shape of that curve is the warning: this is the most
expensive thing on the list, and it must ship with tiers.

## Milestones

1. **Depth conventions first.** A debug pass that prints the depth distribution of
   a live place: near/far values, whether it is reversed-Z, the scale. Everything
   downstream is wrong if this is guessed. One session.
2. **Prep + trace, no temporal.** Verify marching works and that reflections
   appear where geometry is on screen. Quality is expected to be poor; the gate is
   "does the ray find the surface".
3. **Blur + composite.** Now it looks like a reflection effect.
4. **History + resolve.** This is the milestone that fixes the fade. Two history
   targets, the clamped box, the three rejections.
5. **Sky fallback.** The remaining fade when looking up, resolved against an
   environment estimate.
6. **Tiers and settings**, matching the quality slider shape the macOS build uses.

## What we are not porting

- `MSCameraProbe.mm`, and every parameter that exists only to feed it.
- Any world-space reconstruction. Everything stays in screen space, which is what
  the reference does anyway.
- The debug views, until there is something worth debugging.
