# Borrowing the macOS UI - what maps, what goes, what to consider

Written 2026-11-22, updated the same day after the theme was ported: the rail, the
status pill, the greeting and the card shapes now come from the reference, in
`launcher/src/theme.css`. Updated 2026-12-14: the launcher web UI was rewritten with
BLOWOUT Material 3 HCT dark schemes, local Jua + Roboto fonts and unified tokens, and
the in-game shell was restyled using a friend's standalone PrismShade menu
(`PrismShade-GUI-X11-Windows`) as the visual reference. What follows is the mapping
onto the Windows build, the wording to use in both, and the list of things the
reference has that we do not - kept separate so nothing gets silently dropped or
silently promised.

Sources: `ui/MSOverlay.mm` in the macOS tree (pages, labels, rail), the
`material-3-reference` pack (screens, `PROMPT-ios-agent.md`, the ADR), and this
repo's `windows/addon`.

## The design language, stated once

- **Material 3**, HCT role tokens, dark and light. The launcher ships five dark HCT
  schemes driven by accent seeds: blue `#6496F0` (default), violet `#8b7cf6`, teal
  `#689794`, rose `#e86ca8` and amber `#f2a32e`; the accent replaces the seed.
  The in-game menu keeps its four-theme combo (Light, Charcoal, Midnight, Black;
  Charcoal default) and an accent colour.
- **Jua** for headings and **Roboto** for body text. The launcher ships Jua and
  Roboto locally (Roboto under `launcher/src/assets/fonts`, Apache-2.0); Jua is
  single-weight, Latin only. The in-game menu uses ReShade's font atlas with Jua
  (`windows/assets/fonts/Jua-Latin.ttf`, configured in `ReShade.ini`) and a
  Segoe UI fallback; no Roboto or Material Icons font files are added there.
- **Material Symbols / Icons Outlined** — not adopted. The launcher uses Remix Icon;
  the in-game menu uses ReShade's Fork Awesome glyphs plus vector icons drawn by
  the shell.
- Pills for buttons, 12 dp cards and sheets, 8 dp fields, state layers at 8/10/16%.
- Left navigation rail; the iOS brief turns it into a bottom bar, but the Windows
  menu is a desktop window and keeps the rail.

## Pages, macOS → Windows

| macOS | Windows today | Decision |
| --- | --- | --- |
| Home | Home | same name, same purpose |
| Effects (tabs under "Built-in effects") | Effects | keep the page, drop the "Built-in effects" section header |
| Statistics | Performance | **rename to Statistics** — it is what the page is, and the reference label is shorter |
| Settings (inside Home on macOS) | Settings | ours is its own page; keep that, it is the Windows shape |
| About | About | same |

Rail order in the reference: Home, Effects, Statistics, About. Ours becomes
Home, Effects, Statistics, Settings, About. Current surfaces: the launcher has Home,
Effects, DLSS 5, Post processing, Diagnostics, Settings (plus onboarding); the
in-game menu keeps its existing pages — the Home/Effects page, Statistics, Settings,
About — and shows DLSS 5 only while its feeder is installed.

## Windows launcher web UI (2026-12-14 rewrite)

- Rewritten around BLOWOUT Material 3 geometry and HCT dark schemes for the five
  accent seeds, with local Jua + Roboto fonts (Roboto under
  `launcher/src/assets/fonts`, Apache-2.0) and unified tokens in
  `launcher/src/styles.css`.
- M3 switches, segmented controls, pills, navigation and checkboxes; tonal cards,
  empty and loading states; Settings dropdown clipping fixed; undefined chip-turn
  animation fixed; snow overlay updated.
- Pages polished: Home, Effects (Shaders), DLSS 5, Post processing (Captures),
  Diagnostics, Settings, Onboarding; responsive layout down to 320 px without
  overflow.
- Checks: `npm test` 25 passed, typecheck passes (`devPreview` snow default fixed),
  `vite build` passes. No light mode was added: the launcher has no brightness
  contract.

## In-game menu (2026-12-14 restyle)

- Restyled using the friend's standalone `PrismShade-GUI-X11-Windows` as reference:
  Material tonal backdrop and accent flare, logo mark and brand block, rail vector
  icons with the two-line status chip, tonal cards, vector chevrons/checks/sliders/
  swatches, preset-bar layout fix, stat tiles with history graph, About and DLSS
  cards, light-theme fixes, and empty/loading states.
- Kept every existing page (Home/Effects, Statistics, Settings, About; DLSS 5 only
  when installed) and all performance fixes (list clipper, caches, async duplicate
  scan, on-demand library load).
- Remaining gaps from the reference: Material Symbols not adopted (no Roboto or
  Material Icons font files added; ReShade font atlas with Jua/Fork Awesome plus
  shell vector icons); first-run walkthrough and background-image support not
  ported; four-theme combo (Light/Charcoal/Midnight/Black) kept with no
  system-following switch; custom accent is still fixed swatches plus the custom
  color picker, not a seed-derived full scheme.

## Wording to use in both surfaces

| concept | words | never |
| --- | --- | --- |
| the frame rate the display receives | **Presented** | "shown", "output" |
| the game's frame rate as we receive it | **Roblox** | "captured" |
| our own draw rate | **Overlay** | "presented" |
| depth from the client | **Scene depth** | "external depth", "shared depth" |
| the effect chain running | **Effects** | "engine", "chain" |
| the switch that stops effects | **Effects** | "Run the effect chain" |

The last row is the macOS wording — "Run the effect chain" — and it is the one
label worth *not* copying: on Windows the switch is on the Effects page and is
what people already call it.

## Windows-only — ours, not on macOS

- **Boot Roblox with Start.** macOS assumes the game is already up. On Windows a
  session begins with a client that usually is not, and people start it through
  Bloxstrap, Fishstrap, Froststrap or Voidstrap so their version and settings come
  up. Start with this on boots the detected bootstrapper first, waits for the client
  (up to three minutes, which covers an update), then opens the overlay. Off by
  default: with it off, Start waits for a client opened by hand.

## What we remove, because Windows does not have it

- **Built-in effects** section header and its folder note. Our effect library is
  the ReShade install beside the kit; there is no second source to separate.
- **The camera probe readouts.** macOS obtains the camera transform from its own
  pipeline; the Windows capture path has no camera data, so nothing in the UI may
  imply otherwise.
- **The Metal-specific diagnostics** (render scale tiers per machine, camera
  publish status).
- **The bottom pane status card** (`PrismShade / Engine on`) — already removed,
  the accent mark took its place.

## Consider adding — macOS has it, we do not

Ordered by what it would cost, cheapest first.

1. **Material Symbols.** Jua now ships in the fresh asset
   (`windows/assets/fonts/Jua-Latin.ttf`) and `Font=.\fonts\Jua-Latin.ttf` loads in the
   in-game menu; when the asset or font config is absent, Segoe UI remains the
   fallback default. Material Symbols are still open: the in-game menu uses ReShade's
   Fork Awesome glyphs plus shell-drawn vector icons. Adopting the icon set would
   finish making the surfaces look like one product.
2. **Theme selection.** The in-game menu has a four-theme combo (Light, Charcoal,
   Midnight, Black) but no automatic system-following switch; the launcher has dark
   schemes only.
3. **Seed colour picker.** The launcher derives a full dark HCT scheme from five accent
   seeds; the in-game menu still uses fixed swatches plus a custom color picker rather
   than deriving its whole scheme from one seed.
4. **Statistics page parity.** Frame-history graphs and stat tiles are now present;
   per-effect cost is still absent. Worth measuring before promising.
5. **Preset tools.** The reference has rename/duplicate/reorder as a group; ours
   has a picker and an import.
6. **Log page.** A read-only view of the active log inside the menu, instead of
   asking people to find the folder.
7. **Walkthrough.** A first-run tour of the rail, the effects list and the preset
   picker.
8. **Compact mode.** A narrow layout for small windows — `shell_wide()` already
   chooses between two layouts, so this is mostly a third breakpoint.
9. **Typed slider values.** Tap the number, type an exact value.
10. **Ellipsis discipline.** Every label in the reference ends in an ellipsis when
    it does not fit. Ours clips in a few places.

## What to do next, in order

1. Adopt Material Symbols in the add-on (or keep vector icons and drop the reference
   icon set from the gap list).
2. Decide whether in-game themes should follow the system/launcher brightness; the
   launcher itself has no light mode yet.
3. Consider a seed-driven in-game accent scheme to match the launcher's HCT tokens.
4. Then pick from the list above with the cost known.
