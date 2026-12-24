# Ray tracing — what is possible, and what is not

Written 2026-11-22. Plan only. The short version: screen-space ray tracing is
already reachable and partly shipped; hardware ray tracing is not reachable from
this architecture at all.

> **Historical plan (2026-11-22).** Statements about shipped effects below are
> superseded: the shipped kit contains 2 `.fx` files plus the default preset
> config, and catalog effects (including `qUINT_ssr.fx`) are user-installed.
> Current state is at the end of this file.

## The three things people mean by "ray tracing"

| meaning | needs | ours |
| --- | --- | --- |
| Hardware RT (DXR / Vulkan RT) | the game's geometry as an acceleration structure, built inside the renderer | impossible — nothing outside the client owns the scene geometry |
| Screen-space ray tracing | colour + depth, both of which we have | **buildable** |
| Offline path tracing | the scene, for minutes per frame | not a real-time feature |

Hardware RT is not a matter of effort. A bottom-level acceleration structure is
built by the renderer from its own vertex buffers, updated per frame, and
submitted with the draw. Roblox exposes none of it, and the capture path never
sees geometry at all — only a finished image and a depth buffer.

So the plan is screen-space, and it is worth doing because the depth we publish
is the client's own surface rather than a guessed reconstruction. That is the
input these techniques are poorest without.

## What we have to trace with

| input | ours |
| --- | --- |
| colour | the client's frame, full resolution |
| depth | the client's own depth, one frame old at most |
| normals | **not provided** — derived from depth by finite differences |
| motion vectors | none |
| materials, roughness, light data | none |
| camera matrices | none |

Everything a screen-space tracer does, it does by marching that depth buffer. The
ceiling is the screen: anything off-screen cannot be reflected, and anything the
camera cannot see cannot light the scene.

## What is achievable, in order of value

1. **Reflections (SSR).** March the depth buffer from each pixel, reflect, and
   sample the colour at the hit. This is what `qUINT_ssr.fx` already does; it is
   a catalog effect the user installs, not part of the shipped kit — it works
   because the depth we bind is real.
   What is worth building is not another SSR shader but a **better depth feed**:
   normals derived at full resolution, a roughness estimate cheap enough for a
   single pass, and a fallback for the pixels whose ray leaves the screen.
2. **Contact shadows.** Ray-march toward the light direction in screen space to
   catch the shadows ambient occlusion cannot: under objects, in corners, on the
   ground plane. One pass, depth only, no colour.
3. **Single-bounce GI.** Gather a few rays per pixel into the colour buffer with
   a large radius and a temporal-ish blur. Expensive, and without motion vectors
   the blur is what keeps it from boiling; treat it as a quality option, not a
   default.
4. **Ray-marched AO.** Replaces the hemispheric approximation with real occlusion
   from the depth buffer. Cheap enough to run alongside 1 and 2.

## What it costs

- Every one of these is a full-resolution pass over the frame. At 1080p, an SSR
  pass with 32 steps plus a thickness test is roughly 0.5–1.5 ms on this class of
  hardware; contact shadows and AO are cheaper; GI is multiples of both.
- They are additive to whatever ReShade already runs, and to the driver's filters
  if those are on. The frame budget rule we settled on — one chain at a time —
  applies here more than anywhere.
- Artefacts are inherent, not bugs: screen-edge fade, reflections of things that
  are not there, disocclusion smear without motion vectors. Every commercial
  implementation has them; ours will too, and the settings should say so.

## The ordering problem, again

Reflections must not reflect the interface. That is the FX-under-UI question, and
the answer there governs this: effects sample the scene, the interface is drawn
after them. On the capture path the game's own UI is inside the image and will be
reflected; that is a property of the route, not of the tracer.

## Milestones

1. **Verify the feed.** With a place loaded, confirm qUINT SSR produces coherent
   reflections and note the failure cases (screen edges, flat surfaces). This
   costs a session, not a build, and decides whether the rest is worth doing.
2. **Normals.** A dedicated pass deriving normals from depth at full resolution,
   published the way depth is published, so effects share one source instead of
   each deriving its own.
3. **Contact shadows.** One pass, depth only, own settings block.
4. **Ray-marched AO.** Replaces the cheap approximation, same inputs.
5. **GI**, only if 1–4 land within the frame budget.

## The honest summary

Screen-space "ray tracing" — reflections, contact shadows, occlusion — is
achievable now and already half-working through the depth we publish. Hardware
ray tracing is not achievable on this path and no amount of work changes that:
the acceleration structure lives in a renderer we do not own.

---

## Current state (2026-12-14 audit fix pass)

- The shipped kit contains **2 `.fx` files plus the default preset config**.
  Catalog effects are user-installed, not bundled.
- `dh_uber_rt.fx` and `RadiantGI.fx` fail pass compile on ReShade
  `6.8.0.2155` (`X3020`); they are logged as warnings.
- There are **no PrismShade RTGI passes**.
- ReShade startup now compiles only preset/active effects (1-8 vs 653) with
  `SkipLoadingDisabledEffects=1`; no error 123, texture-not-found, or font
  errors were logged on build sha256
  `50B8FB37E2BD8161D42C4C8A47CE05A7682C9F7317ABCB91F28B3829DE9C27D2`.

## Hardware ray tracing (2026-12-24)

The client's renderer still owns its real geometry, so DXR cannot be handed the
game's native acceleration structure. Hardware ray tracing now runs anyway on
the D3D12 interop device (`MSRayTracing.*`): each Under-UI scene frame a compute
pre-pass reconstructs a world-space triangle grid from the raw reversed-Z depth
through the measured camera inverse view-projection, builds a BLAS/TLAS, and a
DXR 1.0 pipeline traces reflections, AO and a single diffuse bounce against it
with the colour/depth/motion-vector inputs. The result is temporally accumulated
with the camera motion vectors and copied back to the pre-UI scene before the FX
chain and Roblox's UI.

The existing `PrismShade_RayTracing` technique drives it: when an enabled
technique samples `MOTION` and the overlay's D3D12 adapter reports DXR tier 1.0,
the overlay runs the DXR pass and tells the engine to skip
`PrismShadeRayTracing.fx` for that frame. Without DXR (or without the camera /
motion frame), the screen-space FX technique remains the fallback. Offscreen
controls: `prismshade_hardware_raytracing` (pipeline/readback),
`prismshade_underui_raytracing` (OverlayRender shared-slot end-to-end) and
`fx_raytracing` (engine MOTION binding + fallback skip).
