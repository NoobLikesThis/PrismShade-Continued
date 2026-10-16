# ADR 0043: The Windows menu follows the light and dark Fluent reference

Status: accepted; portable tests and Windows cross-build verified, Windows runtime validation pending

Date: 2026-10-16

## Context

The devs rejected ADR 0042's custom icons and supplied the original Fluent and Groove
references: a light navigation pane, a plain content area, text navigation and square
controls. They then requested both light and dark themes. The effect library, parameter
editing, floating geometry and customization must remain available.

## Decision

- Supersede ADR 0042's icon strip and Fluent/Bubbly choice with the reference layout:
  a title strip, text navigation in a left pane when wide, and text pivots when narrow.
  The effects page keeps the preset controls, search, All effects checkbox and plain rows.
  Master effects and performance mode controls sit below the scrolling effect list.
- Use the existing Fork Awesome glyphs provided by ReShade for small action buttons.
  No custom-drawn navigation or action icons are introduced. The standalone prototype
  merges the upstream Fork Awesome font so its controls have the same glyphs.
- Light is the default. The theme selector also offers Charcoal, Midnight and Black.
  Append Light as tone value 3; values 0, 1 and 2 retain their previous meanings and saved
  configurations continue to select their existing dark tones. Colors, text contrast,
  fields, popups, hover states and status colors follow the selected theme.
- Keep accent selection, arbitrary colors, opacity, scale, compact rows, keybinds, folders,
  frame-rate controls and the generic effect settings. The old roundness key remains
  readable and serializable for compatibility; this reference style uses square corners.
- Keep the existing ReShade runtime, effect loading and live depth-status boundary.
  All effects shows installed techniques that ReShade loaded, including depth and timed
  effects; hidden helper techniques remain controlled by their effect.
- The translucent pane is a tint, not a scene blur. It adds no scene copies, blur passes
  or render targets. Prototype sample data does not establish game depth or shader output.

## Verification

Portable tests cover the new Light value, legacy dark values and preference round trips.
The Windows add-on cross-builds with strict warnings. The native prototype exercises the
same shell through Metal with sample data, including narrow navigation, search and the
All effects view. The Windows controls in `windows/TESTING.md` remain required before
claiming live ReShade appearance, parameter persistence or game-depth correctness.
