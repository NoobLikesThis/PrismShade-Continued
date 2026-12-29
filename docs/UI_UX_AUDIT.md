# PrismShade Complete UI/UX & Design-System Consistency Audit

**Branch:** `ui/design-system-overhaul` (branched from `main` @ `9dc6884`)  
**Scope:** Desktop Launcher (`launcher/src/*`, `launcher/src-tauri/src/{settings,lib}.rs`) and In-Game Overlay (`windows/addon/MSMenu*.{h,cpp}`, `windows/addon/MSWidgets.{h,cpp}`)  
**Design Anchor:** Launcher Home visual language (deep obsidian dark glass canvas, floating rounded-pill glass navigation bar, warm Coral/Rose default accent glow, layered subtle hairline cards, and calm falling snow).

---

## 1. Root Causes Discovered

### RC-1: Broken Card Top Borders, Header Collisions & Curved Specular Glints (Shared System Bug)
- **Launcher (`launcher/src/snow.js` + `launcher/src/App.tsx`):**
  - `#snow-canvas` was mounted at `z-index: 110` on top of the entire UI (above cards, text, inputs, and even the `z-index: 100` floating top bar).
  - `snow.js` queried `SURFACE_SELECTORS` (including `.setup`, `.settings__card`, `.device-card`, `.upscale-card`, `.banner`, `.capture-card`, `.fx-collection`, `.log`) and drew white snow accumulation caps (`rgba(232,240,250,0.78)` fill + `1px rgba(255,255,255,0.9)` stroke) rising upward (`-bins[b]`) from each matched element's top edge.
  - This directly caused:
    1. **Diagnostics `Setup` card:** `.setup` (`<ul>` inside `.side-card`) drew disconnected white horizontal line segments where sparse flakes settled.
    2. **Settings `Appearance` heading:** `.settings__card` grew a white frost rim upward into the `Appearance` heading (`margin-bottom: 8px`).
    3. **Upscaling:** `.banner`, `.device-card`, and `.upscale-card` collected faint white horizontal frost edges behind/below the subtitle.
    4. **Text legibility:** Falling white particles (`alpha` up to `0.92`) crossed directly over text, inputs, checkboxes, and dense lists.
- **In-Game Overlay (`windows/addon/MSMenu.cpp` + `windows/addon/MSMenuShell.cpp`):**
  - `card_window_begin()` and `draw_home()` registered every card (`##look_card`, `##keys_card`, `##framegen_card`, `##raytracing_card`, `##effects_box_snow`, `##inspector_box_snow`) via `shell_snow_surface(...)`.
  - `snow_frame_draw()` ran at the *end* of `draw_simple_window()` (on top of all content) and drew bright white curved snow crests (`IM_COL32(255,255,255,230)`) across rounded card corners—flashing across `Appearance`, `Keybinds`, `Frame generation`, `Ray tracing`, and list boxes—plus falling bright flakes (`alpha` up to `220/255`) directly on top of text and controls.
  - Additionally, `card_window_begin()`, `search_input_box()`, `shell_switch_chip()`, and `draw_luminous_pill()` added manual 1px top white `AddLine` strokes that created stray highlight segments on rounded borders.
- **Root-Cause Fix:**
  - Remove per-card rim snow accumulation from BOTH `snow.js` and `MSMenu.cpp`, and remove manual extra top-line `AddLine` border hacks.
  - Standardize on **one clean 1px hairline border** (`rgba(255,255,255,0.08)` dark / `rgba(18,21,30,0.10)` light) on every card across both apps.
  - **Keep falling snow** on both surfaces, softened and layered properly:
    - **Launcher:** `#snow-canvas` sits below topbar/popovers (`z-index: 15`) with soft flakes (`alpha 0.20–0.44`) and `destination-out` attenuation masks over readable cards/text panels so snow falls gracefully across the obsidian canvas, margins, gutters, and Home hero sky without sitting boldly on top of text, inputs, or lists. Respects `Snow`, `Animations: Reduced`, and `Launcher visuals: Low` (50% density + low FPS cap).
    - **Overlay:** Move `snow_frame_draw()` directly *after* `shell_backdrop()` and *before* `draw_two_pane()` / `draw_with_pane()`, with softer flakes (`alpha 38–96`). Every card, panel, text label, slider, and toggle renders cleanly *on top of* the snow.

### RC-2: Overlay Legibility Bleed at `Transparent menu` / `Opacity: 0.72`
- **Root Cause (`windows/addon/MSMenuShell.cpp` + `windows/addon/MSMenu.cpp`):**
  - `shell_surface()` scaled `content`, `pane`, `card`, and `card_high` linearly by `prefs.window_opacity`.
  - Worse, `draw_home()` rendered `##effects` and `##inspector_box` with `ImGuiCol_ChildBg = transparent (0,0,0,0)`—leaving zero card backing behind shader names and parameter sliders. At `0.72`, high-contrast Roblox HUD elements (`Home`, `Charts`, `Avatar`, `Chat`) bled right through every label.
- **Root-Cause Fix:**
  - Introduce tiered glass scrim floors without adding any expensive GPU blur passes:
    - Window canvas stays genuinely translucent (`0.76` effective alpha at `0.72` opacity).
    - Text-bearing cards (`surface.card`, `surface.card_high`, `surface.recess`) and the Home Effect Chain + Inspector containers use a legibility scrim floor `card_alpha = clamp(0.56 + opacity * 0.42, 0.66, 0.98)` (~96% combined contrast over the canvas at `0.72`, while gutters/margins preserve the frosted glass look).
    - Interactive controls (`surface.field`, `surface.button`) stay crisp (`0.94–0.98` alpha).

### RC-3: Launcher ↔ Overlay Accent, Swatch, Theme & Spelling Split
- **Root Causes:**
  - **Accent & Swatch Split:** Launcher defaulted to Blue (while the user's Home design anchor uses warm Coral `#E86878` / `#FF858E` via `"christmas"` with a mismatched diagonal red/green split swatch). Overlay defaulted to `accent_enabled = true` (ignoring `Session.ini`), used 9 unrelated Windows 10 Fluent swatches (causing purple/magenta `#881798` drift), and rendered the custom picker as an unlabeled square (`FrameRounding: 9dp`) beside circles.
  - **Theme Split:** Overlay had 4 themes (`Light`, `Charcoal`, `Midnight`, `Black`); Launcher had no `Theme` control at all and didn't sync `Session.ini` on `save_settings`.
  - **Spelling Split:** Mixed British (`Accent colour`, `In-game customisation`, `colour video`) and American (`Accent color`, `Color grading`, `Cinematic & Color`, `Minimize`, `Maximize`).
- **Root-Cause Fix:**
  - **Unified Curated Palette (6 identical circular swatches, same order & hex seeds across BOTH apps):**
    1. **Coral** (default; seed `#E86878`, launcher key `"christmas"`, UI accent `#FF858E`) — solid clean circle, no diagonal split.
    2. **Rose** (seed `#E996A8`, key `"rose"`, accent `#F4A8B8`)
    3. **Amber** (seed `#E8AE5E`, key `"amber"`, accent `#F2BC6E`)
    4. **Teal** (seed `#3FB9A8`, key `"teal"`, accent `#5FD6C6`)
    5. **Blue** (seed `#6496F0`, key `"blue"`, accent `#7FA6FF`)
    6. **Violet** (seed `#9B7BF0`, key `"violet"`, accent `#B3A1FF`)
  - Overlay adds a matching **circular** Custom color button (never a square!) + a `"Match launcher"` button when overridden; `Prefs::accent_enabled` defaults to `false` so fresh overlays inherit the Launcher's `Session.ini` accent (falling back to Coral `#E86878`).
  - **Theme Parity:** Add `Theme` (`Charcoal`, `Midnight`, `Black`, `Light`; default `Charcoal`) to Launcher Settings (`settings.rs`, `api.ts`, `Settings.tsx`, `styles.css`), write `Session.ini` live on `save_settings`, and sync both apps cleanly.
  - **Spelling Standard:** **American English** across all visible UI copy (`Color`, `Accent color`, `In-game customization`, `color video`, `Minimize`, `Maximize`, `minimized`, `centered`). Internal API/JSON keys stay unchanged for backward compatibility.

### RC-4: Floating FPS Widget & Compiling Pill Inverted to Light Mode
- **Root Cause (`windows/addon/MSMenuShell.cpp:2875` & `MSMenu.cpp:4756`):**
  - `shell_fps_badge()` and `draw_compiling_pill()` intentionally inverted dark themes by painting the card background with `surface.text` (near-white/lavender-grey) and dark text on top—creating a glaring light-grey rectangle over dark games.
- **Root-Cause Fix:**
  - Restyle both `shell_fps_badge()` and `draw_compiling_pill()` as sleek dark translucent obsidian glass pills (`rgba(12, 15, 22, 0.84)` in dark themes with subtle drop shadow, `1px rgba(255,255,255,0.11)` hairline border, dimmer muted labels, crisp bold tabular values; matching light frosted glass in Light theme).

### RC-5: Overlay Effect Parameter Controls Reversed & Cluttered
- **Root Cause (`windows/addon/MSWidgets.cpp`):**
  - `scalar_with_buttons()` drew `[fat recessed box + bottom thin bar] [<] [>] [label]`—the exact opposite of `shell_slider_row()` in Settings (`[label] [thin slider] [value]`).
  - `category_header()` used space-character padding (`%*s`) to fake centered headings with a stranded left disclosure triangle.
- **Root-Cause Fix:**
  - Overhaul `MSWidgets.cpp` to match `shell_slider_row()`'s clean left-to-right grid: **[left-aligned label]** · **[crisp thin slider with centered thumb]** · **[editable right-aligned numeric readout + subtle hover/focus `<` `>` steppers]**. Double-click or click value readout to type exact numbers.
  - Left-align `category_header()` with a crisp vector chevron directly beside the category title.

### RC-6: Runaway Preset Export Naming & Stacked Home Banners
- **Root Cause (`windows/addon/MSMenu.cpp:1138` & `3137`):**
  - `export_preset()` blindly appended `-export.ini` to `current.stem()`, producing `...-export-3-export-3-export-2.ini` on repeated export/import cycles.
  - `draw_home()` stacked duplicate warning, import/export raw-path notices (wrapping `.ini` onto orphan lines), and fast-startup banners simultaneously.
- **Root-Cause Fix:**
  - Strip existing trailing `-export` / `-export-<N>` suffixes before generating the export filename.
  - Consolidate Home notices into a single slim status/toast bar (filename-only export confirmation with full path in tooltip + dismiss button; single active strip priority so banners never pile up).

---

## 2. Design System Tokens

| Role | Charcoal (Default) | Midnight | Black | Light |
| --- | --- | --- | --- | --- |
| Canvas (`--bg`) | `#06070b` | `#04060d` | `#000000` | `#f3f5fa` |
| Surface (`--surface`) | `#11141c` | `#0b0f1b` | `#0b0c10` | `#ffffff` |
| Elevated (`--surface-2`) | `#171b26` | `#121829` | `#12141a` | `#eef1f7` |
| Raised (`--surface-3`) | `#1f2433` | `#192138` | `#191c24` | `#e4e8f2` |
| Hairline (`--line`) | `rgba(255,255,255,0.08)` | `rgba(255,255,255,0.08)` | `rgba(255,255,255,0.085)` | `rgba(18,21,30,0.09)` |
| Hairline Strong | `rgba(255,255,255,0.14)` | `rgba(255,255,255,0.14)` | `rgba(255,255,255,0.15)` | `rgba(18,21,30,0.16)` |
| Primary Text | `#f4f6fc` | `#f4f6fc` | `#f5f6fa` | `#12151e` |
| Secondary Text | `#a8b0c4` | `#a4aec6` | `#a2a8b8` | `#4c5569` |
| Muted Text | `#7e88a0` | `#79849f` | `#7b8294` | `#69738a` |
| Default Accent (Coral) | `#ff858e` (seed `#e86878`) | same | same | `#d64b5c` (seed `#e86878`) |
| Semantic OK / Warn / Danger | `#5fe0a6` / `#f2c25c` / `#ff7d7d` | same | same | `#168352` / `#a36a00` / `#cc3344` |

- **Typography:** Geist / Geist Mono (Launcher) & Segoe UI / Semibold / Bold (Overlay); `tabular-nums` / right-aligned fixed formatting on all FPS, frame times, counts, file sizes, slider readouts, and timestamps.
- **Roundness:** Scales windows, cards, buttons, inputs, combos, pills, and toggles proportionally in the Overlay.
- **Performance Notes:** Zero extra GPU blur targets; Launcher snow uses a single lightweight 2D canvas without per-frame DOM layout thrashing and throttles automatically on `Launcher visuals: Low` and pauses on `Animations: Reduced` or unfocused windows; Overlay snow draws in a single batched draw-list pass behind cards.

---

## 3. Implementation Tracker

| Area | Status | Files |
| --- | --- | --- |
| Shared Tokens, Theme, Accent & Snow (Launcher) | Done | `launcher/src/styles.css`, `launcher/src/theme.css`, `launcher/src/windows.css`, `launcher/src/effects.css`, `launcher/src/snow.js`, `launcher/src/App.tsx`, `launcher/src/appearance.tsx`, `launcher/src/components/controls.tsx`, `launcher/src/api.ts`, `launcher/src-tauri/src/settings.rs`, `launcher/src-tauri/src/lib.rs`, `launcher/src-tauri/src/customization.rs` |
| Launcher Screens (`Home`, `Games`, `Effects`, `Upscaling`, `Captures`, `Diagnostics`, `Settings`, `Onboarding`) | Done | `launcher/src/pages/Home.tsx`, `launcher/src/pages/Games.tsx`, `launcher/src/pages/Shaders.tsx`, `launcher/src/pages/Dlss.tsx`, `launcher/src/pages/Captures.tsx`, `launcher/src/pages/Diagnostics.tsx`, `launcher/src/components/SetupList.tsx`, `launcher/src/status.ts`, `launcher/src/pages/Settings.tsx`, `launcher/src/components/CustomAssets.tsx`, `launcher/src/pages/Onboarding.tsx`, `launcher/src/devPreview.ts` |
| Overlay Theme, Scrim, Borders, Snow & Swatches | Done | `windows/addon/MSMenuPrefs.h`, `windows/addon/MSMenuTheme.cpp`, `windows/addon/MSMenuShell.h`, `windows/addon/MSMenuShell.cpp` |
| Overlay Widgets (Sliders, Categories, Combos, Checks, Search) | Done | `windows/addon/MSWidgets.h`, `windows/addon/MSWidgets.cpp` |
| Overlay Screens (`Home`, `Performance`, `Settings`, `About`), FPS Widget & Compiling Pill | Done | `windows/addon/MSMenu.cpp`, `windows/addon/MSMenuModel.cpp` |
| Build, Tests & Visual Verification | Done | `tsc --noEmit`, Vitest (40/40), `vite build`, `cargo test` (182/182), CMake Release build (`PrismShadeAddon` + tests), CTest (`menu_host_offscreen`, `prismshade_material_color`, `prismshade_menu_model` — 3/3 passed), headless Chromium screenshots of all 7 Launcher screens + Light mode, real D3D11 offscreen screenshots of Wide + Compact + Light Overlay over high-contrast mock HUD at Opacity 0.72 |

---

## 4. Verification Summary

### Automated Builds & Tests
- **Launcher TypeScript check:** `npm run typecheck` (`tsc --noEmit`) — **PASS (0 errors)**
- **Launcher unit tests:** `npm test` (`vitest run`) — **PASS (6 test files, 40/40 passed)**
- **Launcher production bundle:** `npm run build` (`vite build`) — **PASS**
- **Launcher Rust backend tests:** `cargo test` — **PASS (182 passed, 0 failed, 3 ignored)** including new `theme_round_trips_and_defaults_to_charcoal` and `defaults_are_coral_charcoal_without_snow_and_sanitized`
- **Overlay C++ Release build:** `cmake --build out\windows-x64-spoof --config Release --target PrismShadeAddon prismshade_menu_model_tests prismshade_material_color_tests prismshade_menu_host_test --parallel` — **PASS (0 errors, 0 warnings)**
- **Overlay CTest suite:** `ctest --test-dir out\windows-x64-spoof -C Release -R "menu|material"` — **PASS (3/3: `menu_host_offscreen`, `prismshade_material_color`, `prismshade_menu_model`)**

### Visual Verification Performed
- **Launcher (headless Chrome at `1360x860`):** Captured and inspected `Home`, `Games`, `Effects`, `Upscaling`, `Captures`, `Diagnostics`, `Settings` (Charcoal + Coral), and `Settings` (Light theme).
  - Caught & fixed: `devPreview.ts` missing `depth_diagnosis` mock; `Diagnostics.tsx` auto-scrolling past `Setup`/`Depth health` on mount and leaving `.main` scrolled when switching tabs (fixed by resetting `.main.scrollTop = 0` on page change in `App.tsx` and starting `follow.current = false`); duplicate `Fast compile` hint inside `Effects` Quick packs cards.
- **In-Game Overlay (real D3D11 offscreen host at `1280x760` over high-contrast white/blue/magenta mock HUD):** Captured and inspected Wide (`920x660`) and Compact (`430x660`) at `Opacity: 0.72`, `Snow: ON`, `FPS counter: ON`, Charcoal + Coral and Light themes, with live compiled `qUINT_ssr.fx` uniforms and Fork Awesome icons.
  - Caught & fixed: `Transparent menu` hint clipping by 2px at 430px compact width (shortened hint and added automatic overflow tooltip in `shell_toggle_row`); increased prominence of `Record take` / `Record` capture button beside `Run the effect chain` with red-tinted glass fill, red border, and recording dot so it never blends in.
- **Centered Headings, Category Headers & Boxed Controls Pass (re-verified across all Launcher & Overlay captures):**
  - **In-Game Overlay:** Centered `shell_page_title`, line-wrapped `draw_page_description` + Performance GPU subtitle, `shell_section` headings (`Appearance`, `Keybinds`, `Folders`, `Frame rate`, `Frame generation`, `Overlay frame rate`, `System`), collapsible `category_header` (`[chevron + title]` centered together), Effect Inspector header (`SSR qUINT_ssr.fx`), `shell_stat` metric cards, `preset_row` pill (`Choose a preset`), `shell_combo_row` & `combo_with_buttons` values, `shell_key_row` fields (`Home`, `Not set`, `Print Screen`), single-scalar value readouts, and `About` hero / standalone action buttons — each measuring rendered width against available width (`std::max(0.0f, (avail - w) * 0.5f)`) so long labels fall back gracefully to left-aligned clipping without colliding.
  - **Launcher:** Centered `.page-header` (title, subtitle, and action/status strip) across `Games`, `Effects`, `Upscaling`, `Captures`, `Diagnostics`, and `Settings`; centered `.settings__heading`, standalone `.section-head` rows (`.section-head:not(:has(> :nth-child(2)))`), `.builtin-note`, `.fx-lede`, `.device-grid` cells, `.diag__tools`, `.log__section`, and `.dropdown__button` / `.dropdown__value` boxed controls while preserving `.cinema-hero`, Home rails, and split label/control rows cleanly.
- **Not visually tested in this environment:** Live injected Roblox gameplay capture (no Roblox game session running during headless audit) and interactive mouse drag-reordering / live keybind capture strokes (verified via unit tests and static layout checks).

