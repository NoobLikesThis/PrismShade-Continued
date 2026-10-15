# ADR 0037: The simple view is the add-on's own window

Status: accepted; drawn by ReShade 6.8.0 on Windows 11 on 2026-10-13 (rail, pages, cards,
switches, look card and Segoe UI, with an effect toggled and edited from it); the way back
from ReShade's window and the look in game are unverified

Date: 2026-10-13

## Context

[ADR 0036](0036-the-windows-menu-is-a-reshade-add-on.md) made the Windows menu a ReShade
add-on and, for its first increment, registered it as a titled overlay, which ReShade docks
as a tab in its own window. On 2026-10-13 ReShade 6.8.0 loaded it and the tab drove effects,
uniforms and presets. It also looked like ReShade: ReShade owned the window, its docking, its
tab strip, its style and its font.

The macOS overlay's simple view (ADR 0013, and the sidebar shell on the
`cross-game-watchdog-2026-10-10` branch of `quality-star-prototype`) is a different thing: a
window of its own with a rail (logo, Home, Settings, About, the engine's status, an Advanced
view button), a titled page beside it, cards, pill switches, accent swatches, three tones and
a window opacity. The devs asked for that look on Windows.

ReShade's add-on API offers what that needs. The `reshade_overlay` event runs every frame
while any add-on handles it, whether or not ReShade's window is open, and an add-on may draw
its own ImGui windows there through ReShade's function table, including the draw-list calls
the shell is built from. The `reshade_open_overlay` event fires before ReShade opens or closes
its window on the overlay key, and returning true keeps that window as it is.
`effect_runtime::open_overlay` opens or closes ReShade's window from the add-on. ReShade loads
its font and the tutorial's progress from its configuration when the effect runtime starts,
which is after the add-on's `AddonInit`, and `reshade::set_config_value` writes that
configuration.

## Decision

- The simple view is a window the add-on draws itself from the `reshade_overlay` event:
  pinned to the left edge at full height, its width a preference, with the macOS shell
  (rail, header, cards, switches, look card) ported to `windows/addon/MSMenuShell.cpp` and
  the macOS theme (ReShade's default style with the accent on every highlight, the tone
  surfaces) to `windows/addon/MSMenuTheme.cpp`, pushed over ReShade's style for the window's
  span. ReShade's own window is the advanced view.
- While the simple view is the chosen view, the overlay key opens and closes the simple
  window: the add-on answers `reshade_open_overlay` with true and toggles its own window.
  Escape closes it when no control is active. The Advanced view button makes ReShade's
  window the chosen view and opens it; the add-on's `Simple view` tab in that window, the
  only overlay it still registers, makes the simple view the chosen view and opens it. The
  choice is `simple_view` in `PrismShade.ini`, and a reset of the window's settings returns
  to the simple view.
- The simple view's Home is the macOS Home: previous and next preset, the preset picker,
  Reload, a search over the preset's effects beside Add effect, the effects card with each
  effect's settings folded under it, and the switches card. Effects over UI has no Windows
  counterpart, since the overlay draws after Roblox's UI, and is not shown. Performance mode
  is shown as ReShade's configuration has it and is changed in the advanced view: ReShade
  reads it when it starts and on its own Reload, which no add-on call runs.
- Settings holds the look card (accent swatches and picker, Charcoal, Midnight and Black
  tones, window opacity), a controls card (size, drag values as sliders), a keys card that
  names ReShade's overlay, effects, reload and preset keys from its configuration, and a
  folders card that opens the kit, presets and logs folders. Key bindings are changed on
  ReShade's Settings page, for the same reason as Performance mode.
- At `AddonInit`, when `ReShade.ini` names no font, the add-on sets Segoe UI at 15, the
  Windows face of the system font the macOS overlay draws with; ReShade's English default
  is ImGui's bitmap font, which scales as blurred pixels. When it records no tutorial
  progress, the add-on marks the tutorial done, since ReShade otherwise keeps a banner on
  screen naming the overlay key as the way to start it. A value the tester set stays.

## Consequences

- ReShade builds an ImGui frame every present while the add-on is loaded, as it does for
  any add-on that handles `reshade_overlay`.
- The simple window shows no ImGui cursor of its own; the system cursor is visible over
  the overlay process in both the preview and the game.
- Record, hotkeys for the overlay process, frame pacing, scaling and depth views remain
  outside the add-on until the bridge to `overlay.exe` exists.
- ADR 0036's registered overlay is now the `Simple view` tab only; its decision that the menu
  is an add-on, compiled against the vendored headers and needing the build with full add-on
  support, stands.
