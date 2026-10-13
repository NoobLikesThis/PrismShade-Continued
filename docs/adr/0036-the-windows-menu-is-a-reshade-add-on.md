# ADR 0036: The Windows menu is a ReShade add-on

Status: accepted for implementation; loaded by ReShade 6.8.0 with full add-on support on
Windows 11 on 2026-10-13 (`Registered add-on "PrismShade"` against API version 20, clean
unregister on exit); the menu's look and behavior in the ReShade window are unverified

Date: 2026-10-13

## Context

The macOS overlay draws its own Dear ImGui interface from the present hook and edits
effects through PrismShade's own FX runtime. On Windows the overlay process hosts the
ReShade the tester installs, which owns effect loading, presets, uniforms and input. A second
ImGui context drawn by `overlay.exe` could show a PrismShade menu, but it would have no way
to switch a ReShade technique, change a uniform or load a preset, and it would compete with
ReShade's own window and input hooks on the same HWND.

ReShade exposes an add-on API (`include/reshade.hpp` at revision `7bf9de8b33bc`, the revision
the macOS runtime already follows): a DLL renamed `.addon` beside the ReShade DLL is loaded by
ReShade, may register a titled overlay that ReShade opens as a docked window beside its own
Home and Settings pages, draws through ReShade's ImGui by way of a function table, and reads
and writes techniques, uniform values, annotations and the current preset through
`reshade::api::effect_runtime`. ReShade's loader only honours `.addon` files in its build with
full add-on support; the regular build logs that it skipped the file.

## Decision

- The Windows menu is `PrismShade.addon`, built from `windows/addon/` against the vendored
  headers in `third_party/reshade-api/` and the matching `imgui.h` in
  `third_party/imgui-docking/`. No ReShade or ImGui source is compiled; the installed ReShade
  provides every implementation at run time.
- The menu is the macOS simple view (ADR 0013 of the macOS repository): the preset picker,
  one switch for every effect, the techniques the preset uses with their settings folded
  under them, and a searchable list to add more. Its listing rule, widget selection and
  interface preferences are portable code in `MSMenuModel` and `MSMenuPrefs`, unit tested on
  every platform the repository builds on, so the two platforms list and edit effects by the
  same rules.
- The widgets are the macOS overlay's translations of ReShade's, with public ImGui calls only.
- Changes made through the menu reach the preset file through `save_current_preset`, a second
  after the last edit or on the Save button, because the add-on API does not save for an
  add-on.
- Interface preferences live in `PrismShade.ini` beside the add-on, keyed on stable names.
- The kit ships the add-on and the two header licenses. The tester installs the ReShade build
  with full add-on support for `overlay.exe`; the add-on in the same folder is loaded on the
  next start and its tab appears when ReShade's overlay opens.

## Consequences

- Effects, presets and parameters are controlled with original code through a documented API;
  nothing is read from or written to ReShade's files directly.
- The menu exists only while ReShade's overlay is open, under ReShade's overlay key, and
  inherits ReShade's input handling, so the game overlay's Ctrl+Home and Home behaviour is
  unchanged.
- Settings that belong to the overlay process (its hotkeys, frame pacing, depth views) are not
  reachable from the add-on and remain a later increment with its own bridge.
- A ReShade release that changes the function table or the API version refuses the add-on at
  registration, which ReShade logs; the vendored headers then need a matching update.
- A dock side preference, which the macOS overlay has, is not offered: ReShade docks every
  add-on window into its own layout.

## Verification

- `prismshade_menu_model` (portable): the effect list follows the macOS tests, widget plans
  follow annotations, formats follow steps, the filter is case-insensitive, preferences
  round-trip, clamp and ignore unknown keys, and preset folders list `.ini` files by name.
- `PrismShade.addon` builds under the same strict warnings as the rest of the tree with the
  vendored headers as system includes.
- Not verified here: registration inside an installed ReShade, the window's look, and
  whether changes reach the preset file. The positive control is ReShade's own log
  (`ReShade.log` beside `overlay.exe`): `Loading add-on from '...PrismShade.addon'` followed by
  the add-on's `PrismShade menu registered` line; the negative control is the regular ReShade
  build, which logs `Skipped loading add-on ... limited add-on functionality`.
