# ADR 0047: Windows Material menu and offline starter effects

Status: accepted

Date: 2026-11-05

## Context

The devs confirmed that the ABI replacement renders, but reported the old Fluent
menu, a shortcut that only worked with the on-screen keyboard, a manual renderer
launch, and an empty effect list. The launcher ZIP carried no effect files. Its
ReShade configuration omitted search paths, and the menu showed only techniques
already listed in the active preset. The shared PrismShade overlay had already
moved to Material 3.

## Decision

- Port the shared `MSMaterialColor` HCT implementation and baseline tests into
  the Windows menu model. Material surface roles, rail navigation, 52 by 32 dp
  switches, rounded buttons and the licensed Jua face replace the Fluent shell.
  Use public ImGui operations through the existing ReShade ABI adapter. The
  shared widgets that depend on private ImGui internals cannot be copied into
  the add-on. The legacy ReShade editor remains an explicit action; each launch
  starts with the PrismShade view.
- Give the launcher the same generated Material roles, Jua headings and rail.
  Home presents the session action and the in-game shortcut. Setup details are
  expandable; the Effects page leads with bundled color effects. Catalog entries
  use repository and filename identity, with exact duplicates removed.
- Ship a self-contained FX file with Color grading, Sharpen and Vignette,
  explicit recursive search paths, a preset and the font plus its license.
  Show all loaded effects by default. Reloading queues the runtime's next-frame
  effect reload. Extra installations leave saved presets untouched.
- Start the ordinary renderer once when the controller has a unique ready
  session. Retain its existing handshake, process identity and duplicate-renderer
  checks. After a crash, leave manual retry available rather than restarting in
  a loop. Fixture and observation modes retain their existing launch controls.
- Observe only the configured shortcut's physical held state as well as
  `WM_HOTKEY`. A shared press latch suppresses duplicate delivery and repeats.
  Input activation still checks visibility and foreground ownership. The poll
  uses the high bit of `GetAsyncKeyState`, with a maximum 10 ms frame-loop wait.

## Validation

Portable controls cover HCT reference colors, shortcut press/release and duplicate
delivery, menu state, session selection and distribution assets/configuration.
Rust checks nested shader discovery and preset preservation. The bundled FX file
passes ReShade 6.8's parser and HLSL generation for all three techniques. The
Material shell is rendered with the pinned ImGui 1.92.5 implementation for visual
inspection, separately from the launcher's browser preview. Existing optimized
capture and packaged machine-code ABI controls remain required.

These checks do not establish physical keyboard behavior, automatic startup,
D3D11 presentation or visible effect output on the tester's Windows machine.
Those need a new run. Window capture continues to provide color without scene
depth; the new menu and starter effects do not change that contract.
