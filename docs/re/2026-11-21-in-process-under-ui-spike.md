# In-process under-UI — the spike

Written 2026-11-21. Observation first; no hook is installed until a seam is
proven from a capture.

## What we are trying to prove

That Roblox's Windows client has a boundary we can reach, between the scene being
finished and its interface being composited, at which a grade can be applied. If
it has one, effects run **under** Roblox's UI and the capture path keeps its
"nothing in the client" guarantee only for the users who do not opt into this.

If it has none — if the interface is drawn straight into the back buffer after the
scene with no separable pass — the feature is not buildable on this client and the
spike stops there.

## Do we already have a vantage point?

Yes — and it is the one the repo measured as survivable. The mapped stub already
patches the client's immediate-context slots, not Present:

| slot | call | state |
| --- | --- | --- |
| 8 | `Present` | **not** patched — this is the one that killed sessions |
| 32 | `OMSetRenderTargets` | patched, forwards |
| 33 | `OMSetRenderTargetsAndUnorderedAccessViews` | patched, forwards; 55 500 calls and 185 heartbeats in one menu session, 41 700 in a place |
| 52 | `ClearDepthStencilView` | patched; the call the client hands its depth view to |

`windows/stub/MSDepthStub.cpp` holds those constants and the detours already
forward without changing behaviour. So the frame's *pass order* is observable
from inside the client today, on the route that survives, with no new hook and no
Present detour.

`OMSetRenderTargets` is exactly the right vantage point: a UI pass is a render
target bind, and a separate UI target is a bind to a texture the scene never
touched.

## The observation run

1. Boot a place with the current depth route armed, so the frame is real and the
   client is in the state we would be grading.
2. Extend the stub with an opt-in sequence log (environment flag, off by
   default): for each `OMSetRenderTargets` and `ClearDepthStencilView`, a line
   with the present counter, the target count, each target's format and size, and
   the draw count since the last present.
3. Capture once with the interface visible and once with it hidden. The UI binds
   are the difference between the two sequences.

That diff is the deliverable: either it names a boundary or it shows there is
none.

No rendering changes in this step: the detours keep forwarding exactly as they do
now, and the log is gated behind a flag that is off unless a session sets it.

## What we are looking for

One of these, in order of preference:

1. **A separate UI target.** The client renders its interface into its own
   render target and composites it last. Then the seam is "just before that
   composite", and the grade goes on the scene target.
2. **A UI pass on the back buffer with a clear marker.** Same command list, but
   a distinguishable pass boundary — a target change, a viewport change, a
   pipeline state that only the UI sets.
3. **Nothing.** Interface drawn interleaved with the scene. Not buildable here.

The macOS build answers this question with a descriptor it waits for —
`fmt=80 UI/FX composite boundary`. The Windows equivalent will be a render-target
format, a target change or a draw order fact, and the capture has to show it.

## The observation run

No new code in the client. From the existing kit:

1. Boot a place with the current depth route armed, so the frame is real and the
   client is in the state we would be grading.
2. Capture the frame's draw sequence with the external mapper — render target
   changes, formats, sizes, and the draw count between presents.
3. Capture a second frame with the interface hidden (no menu, no chat, HUD off if
   the place allows) and diff the two sequences. The UI draws are exactly the
   difference.

That diff is the deliverable: either it names a boundary or it shows there is
none.

## If a seam exists

Then, and only then:

- The grade runs in the in-process proxy (`dxgi.dll` in the renamed-build kit),
  at the seam, against the scene target.
- Present is left alone. The depth route keeps working: it already maps a stub
  and writes one slot, which is the shape §12h.16 measured surviving.
- The capture path stays the default; this is a second delivery mode, opt-in, and
  the kit's README says what it costs.

## Kill criteria

- No separable boundary in two different places, at two graphics levels.
- The client dies within one session once anything is touched, measured twice.
- The seam exists but only at a point that costs a full-frame copy — that is the
  "over UI" cost again with extra steps.

## What I need from a live session

One capture from `refs/` tooling on a client that is:
- in a place, not the home screen,
- menu closed, HUD in its default state,
- graphics level 8 (the level the depth route is proven at).

With that, the diff answers the question and we either build the grade or stop.
