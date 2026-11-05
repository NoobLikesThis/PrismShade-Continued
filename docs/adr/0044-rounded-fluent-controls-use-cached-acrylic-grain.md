# ADR 0044: Rounded Fluent controls use cached acrylic grain

Status: accepted; native prototype and Windows cross-build checked, Windows GPU timing and runtime validation pending

Date: 2026-10-16

## Context

After ADR 0043 the devs requested rounder shapes, grain and more animation, then clarified
that grain belongs in the Microsoft-style acrylic material rather than across the page.
Both light and dark themes, compact effect access and customization remain required.

## Decision

- Supersede ADR 0043's square-only appearance. The existing roundness preference controls
  window, field, popup and navigation-highlight corners. Zero retains square corners.
- Keep content, effect settings and the scene backdrop clean. Only the translucent
  navigation pane receives fine static grain. This is an acrylic-inspired tint and texture,
  not a claim of native Windows Acrylic or scene blur.
- Generate one deterministic 64 by 64 RGBA noise tile and upload it once for each D3D11
  effect runtime. Reuse its shader resource view for pane quads in the existing ImGui pass.
  The 16 KiB texture is released with its owning runtime, including during add-on shutdown.
  Failed creation logs a warning and leaves the menu usable without grain.
- Use ReShade's documented device/resource interfaces and its renderer's resource-view
  texture-ID contract. No game capture copy, scene blur, per-frame texture creation,
  temporal noise or additional render target is introduced.
- Animate toggle position and navigation/list hover or selection highlights using the
  existing ImGui state storage and frame delta. The Animations preference disables easing
  immediately. Do not animate the grain itself: moving noise would shimmer and distract.
- Persist grain strength and animation enablement alongside roundness and theme choices.
  Customization offers Roundness, Acrylic grain and Animations without changing effect
  parameters, rendering order or the depth-status contract.

## Verification

Portable controls cover deterministic noise, opaque alpha, balanced luminance, preference
round trips and grain clamping. The native Metal prototype uses the same tile and shell,
with sample effects. Windows strict cross-build checks API usage and add-on event wiring.
Windows devs still need to validate texture lifetime through runtime destruction/recreation,
actual GPU cost, and appearance over bright and dark game content before release claims.
