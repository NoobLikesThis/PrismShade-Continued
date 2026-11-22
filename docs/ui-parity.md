# Borrowing the macOS UI - what maps, what goes, what to consider

Written 2026-11-22, updated the same day after the theme was ported: the rail, the
status pill, the greeting and the card shapes now come from the reference, in
`launcher/src/theme.css`. What follows is the mapping onto the Windows build, the
wording to use in both, and the list of things the reference has that we do not -
kept separate so nothing gets silently dropped or silently promised.

Sources: `ui/MSOverlay.mm` in the macOS tree (pages, labels, rail), the
`material-3-reference` pack (screens, `PROMPT-ios-agent.md`, the ADR), and this
repo's `windows/addon`.

## The design language, stated once

- **Material 3**, one seed colour, dark and light. Default seed `#6496F0`
  (0.392, 0.588, 0.941); the accent replaces the seed.
- **Jua** for type, larger Jua for page titles, **Roboto** fallback for glyphs Jua
  lacks. Jua is single-weight, Latin only.
- **Material Symbols / Icons Outlined** — not Lucide, not SF Symbols.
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
Home, Effects, Statistics, Settings, About.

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

1. **Jua and the Material Symbols icons.** We ship Jua already in the launcher;
   the in-game menu still uses ReShade's default font and Fork Awesome glyphs.
   Adopting both is what makes the two surfaces look like one product.
2. **Light theme.** The menu follows ReShade's dark styling only. The reference
   has both schemes and switches with the system.
3. **Seed colour picker.** Our accent is a fixed set of five; the reference derives
   the whole scheme from one seed. Same maths, wider range, and it would let the
   accent drive the in-game menu too.
4. **Statistics page parity.** They show per-effect cost and frame history; ours
   shows rates and GPU load. Worth measuring before promising.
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

1. Rename Performance → Statistics; align the rail order and icons.
2. Adopt Jua + Material Symbols in the add-on.
3. Light theme, driven by the same tokens the launcher uses.
4. Then pick from the list above with the cost known.
