# ADR 0041: The Windows menu floats and browses the installed effect library

Status: accepted; portable tests and Windows cross-build verified, live Windows visual and input controls pending

Date: 2026-10-16

Current after 2026-12-14 performance fix pass: the startup part of the `SkipLoadingDisabledEffects=0` decision is superseded. `SkipLoadingDisabledEffects=1` is now the shipped default (`windows/assets/ReShade.ini`, `client/ReShade.ini`, payload config, installer and `verify_distribution.py`), and the add-on no longer forces `0`. The Home page has an explicit "Load installed effect library" control, shown while skip-loading is active, that writes `SkipLoadingDisabledEffects=0` through the runtime config and calls `reload_effect_next_frame(nullptr)`. This cut live startup from compiling 653 effects (74 s) to 1-8 active effects (~1-2 s); the full-library browsing behavior remains available on demand through that control.

## Context

The devs want a draggable, customizable, cozy dark menu with pastel accents, access to
ReShade effects beyond a curated list, and a place for scene depth once acquisition is
implemented. The current renderer captures color without game depth. Its separate hook
path exports an unvalidated diagnostic candidate, not paired scene geometry.

## Decision

- Keep ReShade as the FX runtime and the advanced editor. The simple menu has its own
  warm dark surfaces, pastel swatches, rounded controls and a Cozy pastel appearance preset.
  Saved colors, tone, opacity, roundness and scale remain customizable.
- Supersede ADR 0037's fixed full-height sidebar layout with a floating window. Its top
  strip drags it within the game viewport, its edges resize it, and named interface
  preferences store its position, width and height. Geometry is clamped to the current
  viewport so a resolution change cannot leave the window unreachable.
- Load effects outside the current preset by setting `GENERAL/SkipLoadingDisabledEffects=0`
  through ReShade's configuration API before runtime creation. The Add effect browser
  enumerates all loaded techniques rather than a named collection. Timed techniques remain
  available without changing their timeout semantics. Hidden helper techniques appear as
  disabled entries; ReShade and their effect retain control of them. Depth availability
  never filters the library. Adding an effect does not enable unrelated effects.
- Effects must be installed in ReShade's configured shader paths and compile for the host's
  D3D11 runtime. This is library access, not a claim that every third-party shader is bundled
  or compatible. The advanced editor retains search-path editing and compilation diagnostics.
- Append an `OverlayDepth` query to the existing host message boundary. Its stable numeric
  status distinguishes unknown, unavailable, diagnostic candidate, synthetic preview and
  future validated scene depth. The menu queries the host every present; the old environment
  value remains a fallback for older hosts. The current host never reports validated depth.
  The query carries no resource pointer and does not supply or bind a depth texture.
- Future validated depth must be bound to ReShade's depth input with matching color-frame,
  viewport, reversed-Z and resolve validation before using the validated state. A status
  change alone does not implement depth acquisition or make depth effects correct.

## Verification

Portable controls exercise status transitions, candidate versus validated reporting, geometry
clamping after viewport shrink, invalid saved geometry, and preference round trips. The
Windows add-on and overlay cross-build under strict warnings. The MinGW case-name shim uses
`include_next` so it does not recursively include itself on a case-insensitive cross host.
Windows devs still need to check dragging, resizing, reopening, appearance, effect discovery,
settings persistence, and the synthetic depth preview against the controls in `windows/TESTING.md`.
