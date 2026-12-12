# Under-UI effects on Windows — handoff

Date: 2026-12-12. Everything below is measured on this machine, not inferred.

## What ships right now

`main` = `c4d2db1`. Kit: `stub=1878A852 overlay=B27F401D injector=CD3754A6 addon=DB3EF1B1`.

- client colour comes from the client's own presented buffer (not WGC), `src=present`
- depth comes from the client's own scene depth at the OM bind, shared keyed surface
- both records carry the present count as frame id; measured `ALIGN ... delta=0`
  every second at 60 Hz, and aligned at 120 Hz on the user's client
- effects themselves are ReShade's, so they composite **over** the UI

## Why under-UI needs new work

On macOS PrismShade owns the Metal encoder, so the effect chain can be encoded
between the scene pass and the UI pass. On Windows the chain is ReShade's, and
ReShade's model is a fullscreen pass immediately before Present — after the UI is
composited. Nothing in ReShade exposes "run effects here".

So under-UI requires one small in-process pass in the mapped image, at the point
the client switches from the scene target to the UI composite. The stub already
has the device, the immediate context, both textures and the copy path.

## Where the hook points are

`windows/stub/MSDepthStub.cpp`, `DxCacheOmRecord` (the one export that runs on
this client; the loader patches it into the context's OM slot):

- **scene pass**: a bind that carries a colour target **and** a depth view
  (`count != 0 && targets[0] != nullptr && depth != nullptr`). The depth copy and
  the colour copy both happen here, once per frame.
- **composite boundary**: the first bind with `depth == nullptr` after a
  scene bind. That is where the UI starts drawing. A pass encoded here lands
  under the UI and above the graded scene.
- the presentation hook (`hook_present_colour`) is only a counter; do not put GPU
  work inside Present — measured 118 fps -> 22-28 fps.

## What to build, in order

1. **Prove the boundary.** Log, once per transition, `has-depth, format, size` for
   the scene bind and the following depthless bind. One run answers: does the
   boundary exist, what is the scene target's format, and is the UI drawn into the
   backbuffer or into another texture.
2. **Capture the scene target** at the boundary into a texture the stub owns (same
   ring pattern as the colour copy). No colour-space conversion, no resolve unless
   the target is multisampled.
3. **The pass**: fullscreen quad at the boundary, sampling captured scene colour +
   our shared depth, writing into whatever target the UI bind is about to draw
   into. HLSL, one pipeline state, no constant buffer needed at first.
4. Keep the ReShade chain as-is for the over-UI path; a preset switch decides
   which of the two is active.

## Rules learned the hard way (do not repeat)

- no writes into a live swapchain vtable, no code patches, no MinHook on this
  client — all three killed it
- MV's install is the only one that survives: copy the chain's method table, point
  Present at our body, flip the object to the copy (`attach_swapchain`)
- never do GPU work inside Present
- never copy depth on every bind: once per frame, at the colour boundary, or the
  pair is a frame apart (that was the whole alignment bug)
- `patchom` must patch the OM slot **before** it scans for the swapchain; a
  failing scan otherwise costs the session its depth as well as its colour

## Diagnostics already in place

- `ALIGN colour-frame=<id> depth-frame=<id> delta=<n>` once a second in the
  overlay log — use it for every alignment claim
- `COLOUR source=client|window capture`, `CAPTURE released`, `DEPTH status=7 ...
  shared=1 validated=1`
- `PrismShade-LogView.exe --decrypt <overlay-*.plog> <out.txt>`
- test kit at `%LOCALAPPDATA%\PrismShade\kit-test` so experiments never touch the
  user's kit
