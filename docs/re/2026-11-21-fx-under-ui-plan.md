# FX under UI — the plan

Written 2026-11-21. Nothing here is built yet; this is the route and the work.

## What the feature is

PrismShade draws the game's frame, then effects, then its own interface. Today
they all end up in one swapchain image, so anything that samples the finished
frame also samples the interface: screen-space reflections mirror the menu, and a
filter applied after presentation changes the interface's colours along with the
picture.

The rule this feature establishes: **effects see the scene, the person sees the
scene plus the interface, and the two are composited last.**

## Where the interface is drawn today

| Piece | Drawn by | When |
| --- | --- | --- |
| Menu, settings, effect list | `PrismShade.addon` through ReShade's ImGui | `reshade_overlay` event, after the effect chain |
| FPS badge | same | same |
| Scene frame | `eurotrucks2.exe`, one fullscreen draw | the overlay's own frame |

ReShade composites ImGui after its effect chain, so on the ReShade path the
interface already sits outside the effects. The problem is everything that runs
*after* that: another full-screen chain, the driver's filters included, samples
the same back buffer and cannot tell interface from scene.

That means the work is not "draw the UI later inside ReShade" — it is "stop the
two from sharing a surface that something post-processes".

## The three routes

### A. A second, layered window for the interface

The menu moves out of the scene back buffer entirely and is drawn into its own
transparent, click-through, always-on-top window aligned to the game window, the
way the overlay window itself is aligned today.

- Effects cannot touch it, because it is not in the surface anything
  post-processes.
- Works identically under ReShade, under the driver's filters, and with neither.
- Cost: one more window and one more present per frame; a second D3D11 swapchain
  on the same adapter.
- Risk: input. The menu needs clicks and typing, and a transparent layered window
  that takes input is the thing the overlay already knows how to do — the overlay
  window swaps between click-through and editing with `Ctrl+Home`. The same
  mechanism moves to the UI window.
- Risk: DWM composition of two layered windows stacked on one game window. The
  overlay already hides and shows on focus changes; the UI window inherits that
  rule.

### B. Render the scene to a texture, apply effects to it, composite UI last

The overlay renders the game frame into an off-screen target instead of the back
buffer, ReShade is pointed at that target, and the overlay presents: effect
output first, its own interface second, in one draw pair.

- Everything is under our control, including under the driver's filters — as long
  as the driver samples the effect output rather than the back buffer, which it
  does not: the driver hooks Present and samples whatever the swapchain holds.
  A filter applied after Present still sees the composite. **This route does not
  actually solve the NVIDIA case**, which is the case that motivated the feature.
- Cost: an off-screen target and one extra full-screen copy per frame.

### C. Hybrid: scene through effects, interface in the layered window

A, with the scene path left exactly as it is today. The ReShade path keeps
drawing its ImGui into the back buffer *only* while no driver filter is active;
when one is, the menu moves to the layered window instead. Two code paths for one
window is the kind of split that rots.

## What the macOS build actually does

`docs/ARCHITECTURE.md` in the macOS tree states the frame order as a contract:

```text
scene target
  -> PrismShade grades the scene          (before Roblox composites its UI)
  -> Roblox composites its UI
  -> PrismShade overlay encodes onto the drawable
  -> present
```

The effects sit **under** the interface in the frame order, and it costs nothing
extra: one command stream, one drawable, one present. Nothing is copied back and
nothing is graded twice. That is why "under UI" is cheaper than "over UI" — the
expensive shape is grading pixels that include the interface, because the
interface is drawn first and the full-screen chain then runs over it.

## What that means on Windows

The macOS build is inside the game's own Metal encoder, so it can cut the frame at
the scene/UI boundary. This build captures Roblox's window from outside its
process instead — `overlay.exe`, no injection on the supported path — so the
game's UI is already inside the image we receive. For Roblox's interface there is
no boundary to cut, and that is a property of the capture path, not of the
layout.

PrismShade's own interface is the part we control, and it already sits on the
right side of the line: the add-on draws it through ReShade's ImGui, which
composites **after** the effect chain. Interface pixels are never graded, and the
draw is part of the present that was going to happen anyway.

So "FX under UI" for this build is a property to keep, not a feature to build:

| Layer | Where it is drawn | Graded by our chain? |
| --- | --- | --- |
| Roblox UI | already inside the captured window | yes — capture path, unavoidable |
| PrismShade menu, badge | ReShade ImGui, after the chain | no |
| Scene | our fullscreen draw | yes, by design |

The one thing that can still put our interface under an effect is a filter that
runs **after** Present — the driver's own module. Nothing in our frame order can
reach past that; only a separate surface could, and that has been ruled out for
the single-window design.

## The work that remains

1. **Keep the invariant.** Any interface this build draws itself must be drawn
   after the scene draw and never into the surface the effect chain reads. Today
   that means "do not move the menu into the overlay's own draw before Present
   without a plan for ordering" — which is the mistake the earlier revision of
   this document recommended.
2. **Verify the ordering** rather than rebuild it: with effects on and the menu
   open, toggle a reflection technique and confirm no interface pixels appear in
   the reflection, and toggle a colour technique and confirm the menu's colours do
   not shift.
3. **One draw, one present.** Confirm the menu costs a draw call into an existing
   present rather than an extra pass or copy — that is the whole performance
   argument for this ordering.

## The latency budget

Unchanged and unaffected: the interface rides the frame that is already being
presented, so it adds **0 frames**. Scene latency is the capture chain's, as
today.


## Work

1. **A UI window that can be seen and not seen.** `MSOverlayWindow` gains a
   second class, `PrismShadeUi`, created lazily when the interface is first
   shown. Same styles as the overlay minus the depth attachment: `WS_EX_LAYERED
   | WS_EX_TOPMOST | WS_EX_TOOLWINDOW`, `WS_EX_TRANSPARENT | WS_EX_NOACTIVATE`
   while the menu is closed.
2. **A second renderer.** A small `OverlayUiRender` with its own swapchain and
   D3D11 device context, drawing a single textured triangle per frame. It does
   not need depth, does not need the pacer, and does not touch the scene path.
3. **Move the add-on's ImGui into it.** ReShade draws its own overlay into the
   scene back buffer and there is no way to redirect it. So the add-on stops
   using `reshade_overlay` for the PrismShade window and the menu becomes our
   ImGui — same widgets, same model, drawn into the UI swapchain. This is the
   largest piece and the one that decides whether the feature is cheap or
   expensive: `MSMenu.cpp` is built against ReShade's ImGui, so the drawing code
   moves to a renderer the overlay owns and the menu model stays untouched.
4. **Focus and input.** `Ctrl+Home` toggles editing on the UI window; the scene
   overlay stays click-through always. The add-on keeps its shortcut handling and
   sends the same `OverlayInputOn/Off` message it sends today.
5. **Position and DPI.** The UI window follows the game's client area exactly as
   the overlay does, with the same DPI awareness, so the two never drift by a
   pixel during a mode switch.
6. **Teardown.** The UI window closes with the overlay, and the add-on's
   `destroy_effect_runtime` releases its ImGui context — both already have
   handlers to extend.

## Verification

- Toggle Reflection or SSR with the menu open: no interface pixels in the
  reflection.
- Enable a driver filter with the menu open: the interface keeps its own colours.
- Move the game window between monitors with different scaling: both windows
  track the client area.
- `Ctrl+Home`, click a control, type in a field, close the menu: focus returns to
  the game and the overlay stays click-through.
- Frame time with the menu open and closed, at 1080p, with and without effects:
  the second window should cost one extra present, not a second effect chain.

## Open questions

1. Does ReShade's ImGui remain usable for the *ReShade* window (its own settings)
   while PrismShade's window is drawn elsewhere? Yes — they are separate windows
   in the same ImGui context; only the drawing target changes.
2. Is a second swapchain on the same adapter cheaper than one window with two
   layers? Measure before assuming; DXGI composition swapchains may allow one
   window with two planes, which would remove the second window entirely.
3. The add-on currently reads the overlay's frame counters through the window
   message. That keeps working; only the drawing target moves.
