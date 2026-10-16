# ADR 0042: The Windows menu is a compact window in a Fluent or bubbly style

Status: accepted; portable tests, headless draw controls and the Windows cross-build verified
on macOS; the look and input in ReShade on Windows are unverified

Date: 2026-10-16

## Context

[ADR 0041](0041-windows-menu-floats-and-browses-the-installed-effect-library.md) made the
menu a floating window with a glass finish, a title strip with a subtitle, a row of wide
labelled tabs, a page heading with a tagline on every page, tall effect tiles and a card of
master switches under the list. The devs found it spent space on things that need none, so
a preset of a handful of effects already scrolled, and the glass read as tinted plastic
rather than a material. They asked for a bubbly, fun, minimal menu that keeps every
customization and every loaded effect reachable, and scrolls as little as possible, and
then for Windows 11's Fluent look, with the bubbly one kept as a choice.

## Decision

- The window keeps ADR 0041's floating geometry, library loading and depth status; this
  decision replaces its look and layout. The glass finish, the subtitle, the page headings
  and taglines, the switches card and the Add effect popup are gone.
- A **Style** preference chooses the look, Fluent by default. Fluent: neutral Mica-like
  tones with a faint light from the top, 8 px window and 4 px control corners at the default
  roundness, one-pixel strokes around rows, cards, chips and tiles, flat neutral buttons, an
  accent underline for the chosen tab, outlined toggles that fill with the accent, and a
  close square that turns red under the pointer. Bubbly: warm tones, pill tabs in a track,
  pill rows, bubbles and a close bubble. The roundness slider scales both. The layout, the
  pages and every control are the same in both; only shapes, strokes and surfaces change.
- The top strip holds the logo mark, four icon-only tabs (Effects, Activity, Customize,
  About; names in tooltips) and the close control. Dragging the strip moves the window; the
  tabs and the close control win over the strip. The strip is the only chrome.
- Effect rows are single lines: a chevron, the name, the file name dimmed when the row is
  wide enough, and a toggle whose knob stretches as it travels. The name is the last item,
  so drag and drop and the context menu attach to the row. An open row's settings sit in a
  card under it. A **Compact rows** preference tightens rows and gaps.
- The effects page is the preset row, the search field with an **All** chip, and the list.
  The All chip shows every technique ReShade loaded, the preset's first in list order and
  the rest in render order, dimmed until switched on; hidden helpers show dimmed and off.
  Only the preset's rows drag or carry the context menu.
- The footer carries what every page needs: the status light with its short count, a depth
  chip whose tooltip is the full depth notice (green once a host reports validated depth), the
  master effects switch, a bolt chip for performance mode and the Advanced button.
- Customization keeps every preference: six pastel accent bubbles and a rainbow bubble that
  opens the picker, three tone bubbles, opacity, corner roundness and size as label-and-slider
  rows, compact rows, sliders for ranged values, the keybinds, the open mode, the folders, the
  FPS readout and the overlay frame limit. Hints that were lines of text are tooltips.
- Surfaces are the tone color at the chosen opacity, with cards and rows a step lighter. No
  scene sampling, blur or offscreen resources: everything is ImGui draw-list geometry through
  ReShade's function table, which has no draw-list splitter, so the settings bubble is a
  child window.

## Consequences

- At the default size a preset of six effects fits without scrolling; the previous layout
  scrolled at four.
- The add-on no longer needs `shell_header`, the rail, the status chip or the glass pass.
  The headless preview under `out/menu-preview/` composes the four pages from the shell with
  sample data and rasterizes them, which is how the look was checked here.
- The `compact_rows` and `style` keys join `PrismShade.ini`; older files keep the defaults,
  so an existing menu comes up in Fluent. The default roundness returns to 100 percent,
  which is Fluent's 8 px and 4 px; saved files keep their value.

## Verification

The portable tests cover the `compact_rows` and `style` round trips and the All view's
order. A headless ImGui control clicks the tabs and the close control over the drag strip
and the switch, chevron and name of a row. `PrismShadeAddon` cross-builds for Windows under strict warnings.
Rasterized renders of every page in both styles at the default width, at 360 px, in compact
mode, at roundness 0 and 200 percent and in ImGui's 13 px bitmap font were inspected.
Windows devs still need to check the controls in `windows/TESTING.md`.
