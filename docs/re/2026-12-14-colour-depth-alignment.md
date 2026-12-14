# Colour / depth pairing — the fix (2026-12-14)

`ALIGN colour-frame=N depth-frame=N delta=0` was never an alignment proof. Both
records are stamped with `present_colour_count()` in the same OM call, so the
check reads equal whatever pixels the records actually carry. The 120/60 Hz
offset was visible on the rim light: HUD boxes sat a few frames off the models.

## What was wrong (two things, same function)

`windows/stub/MSDepthStub.cpp`, `copy_presented_colour` (runs on the OM export
at the first bind after Present):

1. **Colour was copied from the wrong back buffer.** After `Present` returns,
   `IDXGISwapChain3::GetCurrentBackBufferIndex()` names the *next* back buffer
   (the one the client will render into), whose contents are an older frame.
   The buffer that was actually presented is the one Present was called on.
2. **Colour was published one boundary late.** The `pendingPublish` block
   published the slot filled at the previous boundary. Combined with the live
   shared depth (overwritten every boundary), the overlay drew the current
   depth against a frame-old colour.

## The fix

- `hook_present_colour` records `GetCurrentBackBufferIndex()` **before**
  forwarding to the real Present (`gPresentedColourIndex`).
- `copy_presented_colour` copies `gPreviousPresentedTexture` — the buffer that
  was presented at the previous Present — not the one just flipped: measured live
  2026-12-14, the depth bound at the first OM bind after Present N is the
  finished frame N-1's. Both go into ring slot N of matching rings:
  `gColourShared[5]` (keyed-mutex, lock held only for the copy) and
  `gGpuShared[5]` (plain shared). `publish_gpu_handoff` and
  `publish_colour_handoff` name both handles for the same slot.
- **Do not use a cross-process key gate.** A first attempt at a single
  keyed-mutex gate on a 4x4 shared texture (held across the copy + publish, and
  by the overlay across the draw) dropped the client to 13-15 fps. This is the
  same lesson as `2026-12-02-client-colour.md`: a shared key handoff throttles
  the producer; plain key-0 locks held only for the copy keep it at the client's
  frame rate.
- The overlay `ColorFrame` carries `pairedDepthHandle` (bridge offset
  `kColourDepthHandle`, 0x1E40). `OverlayRender::import_color` opens the depth
  handle beside the colour slot and `draw` samples that paired depth instead of
  the live shared-depth surface, so the colour slot and depth surface are always
  the same client frame (both one frame behind, together).
- `publish_gpu_handoff` sets `gGpuFrames = handle[3]`, and `gColourFrames`
  increments on each colour publish, so `SYNC depth/colour` rates are real again
  and `colour[7]` carries the depth's frame id.
- `DxCachePresentHook` (the dxgi table slot the loader patches, reached through
  the copied table) now **forwards only** — it no longer calls
  `copy_presented_colour`. It was a second copy inside Present, so the slot it
  filled (frame N's colour) was what the pending publish carried at the OM
  bind, while the depth copied there is frame N-1's: colour came out one frame
  ahead of depth even with the delayed publish. One copy per frame, at the OM
  bind, and no GPU work inside Present.

## Rules

- Colour and depth are copied and published in the **same OM call**; the frame
  id is the present count for both.
- Copy the buffer Present was called on (index recorded in the Present slot),
  never `GetCurrentBackBufferIndex()` read after Present.
- The checks that matter are `SYNC … src=present`, the per-frame `DEPTH status`
  and the **visual** check on a moving rim light. `ALIGN … delta=0` alone is
  not evidence.
- Diagnostics must not do file I/O from inside the client's OM hook
  (`depth_diag` is gated behind `PRISMSHADE_DEPTH_DIAG=1` for that reason).

Code: `windows/stub/MSDepthStub.cpp` — `publish_gpu_handoff`,
`hook_present_colour`, `copy_presented_colour`.
