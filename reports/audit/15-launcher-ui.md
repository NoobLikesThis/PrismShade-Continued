# Audit 15 — Launcher UI: output scale, DLSS page, Effects page, Rust state sync

Read-only audit. Nothing was edited, built, or run.

## Scope

| Item | Path |
|---|---|
| Settings page (output scale, enhancer, kit folder, capture rows) | `launcher/src/pages/Settings.tsx` |
| DLSS page | `launcher/src/pages/Dlss.tsx` |
| Effects page + helpers | `launcher/src/pages/Shaders.tsx`, `launcher/src/effects.ts`, `launcher/src/effects.css` |
| Shell, settings state, polling | `launcher/src/App.tsx`, `launcher/src/api.ts`, `launcher/src/appearance.tsx` |
| Onboarding (kit selection path) | `launcher/src/pages/Onboarding.tsx` |
| Home/status copy | `launcher/src/status.ts`, `launcher/src/components/Sidebar.tsx` |
| Rust counterpart, settings | `launcher/src-tauri/src/settings.rs`, `lib.rs`, `control.rs` |
| Rust counterpart, DLSS | `launcher/src-tauri/src/dlss5.rs` |
| Rust counterpart, effects | `launcher/src-tauri/src/shaders.rs` |
| Behaviour behind output scale | `windows/overlay/MSOverlayRender.cpp:189-206`, `windows/overlay/MSWindowsOverlay.cpp:350-361`, `686`, `897`, `1299-1315` |
| Tests present | `launcher/src/pages/Shaders.test.ts`, `status.test.ts`, `Diagnostics.test.ts`, `colour.test.ts` |

Method: full read of every file above; targeted greps for `outputScale`, `outputHeight`,
`PRISMSHADE_OUTPUT`, `kitDir`, `setKitDir`, `saveSettings`, `shader_state`, `effectPath`,
`installed_path`, `list_installed`, `mode`, `feederVersion`, `series50`, `vendor_of`.
Not done: no `npm run typecheck`, no `npm test`, no browser preview, no packaged build, no live
DLSS download or install. Everything below is code-derived; the two claims that would benefit from
a live run are marked.

---

## Severity summary

| # | Finding | Severity |
|---|---|---|
| 1.1 | Choosing a kit folder is wiped by the next settings save (onboarding and Settings page) | **High** |
| 2.1 | "1080p/1440p/4K" are target heights, not multipliers; both helper texts give the exact opposite advice | **Medium** |
| 4.1 | Installed-effect pills never match after a remount: two path dialects for the same file | **Medium** |
| 4.2 | Same-basename dedupe silently drops 474 of 2,049 selectable entries; they stay selected forever with no failure | **Medium** |
| 3.1 | Green "DLSS 4.5 is supported" on a GTX card (vendor check only, no RTX check) | **Medium** |
| 4.3 | Unvalidated catalog JSON + no error boundary: one bad URL blanks the window | **Medium** |
| 2.2 | "Costs one extra draw" understates 4x pixel cost at 2160; no VRAM/perf note | **Medium** |
| 2.3 | Output scale / frame generation / capture FPS changes apply only on the next overlay start; UI never says so | **Medium** |
| 4.4 | Settings "Effects" folder opens `kit/reshade-shaders`; community effects live in `%LOCALAPPDATA%\PrismShade\user-effects` | **Medium** |
| 1.2 | `saveSettings` rejection is unhandled; UI keeps an unsaved setting with no error | **Medium** |
| 3.2 | "RTX 50 only — DLSS 5 warning" shown even in DLSS 4.5 mode, under a green supported banner | **Medium** |
| 2.4 | Picking any output scale force-enables frame generation; turning the enhancer off destroys the chosen scale | **Low-Med** |
| 3.3 | Download sizes 130 MB / 139 MB hardcoded | **Low** |
| 3.4 | "Feeder 2.0.0 downloaded" is a constant; presence-only check, no upgrade path | **Low** |
| 3.5 | DLSS mode radio is ephemeral and not persisted | **Low** |
| 3.6 | "Turn DLSS 5 off/on" and "DLSS 5 off." shown in DLSS 4.5 mode; duplicate Remove controls | **Low** |
| 3.7 | Picking runtime DLLs while another action runs silently discards them | **Low** |
| 3.8 | "Still missing" / neural-download controls are computed for the stored mode, not the radio selection | **Low** |
| 3.9 | Status failure leaves the page with an error and no retry | **Low** |
| 4.5 | "1,575 effects" selector selects 2,049 entries; the counter reads entries | **Low** |
| 4.6 | Catalog is parsed twice (fetched JS copy vs `include_str!` copy) with different validation | **Low** |
| 5.1 | `invoke<T>` is unchecked everywhere; `DlssStatus.mode` is a union over a Rust `String` | **Low** |
| 5.2 | Catalog JSON is cast, not validated; `parts[3]` in `effectPath` is unsound under the current tsconfig | **Low** |
| 5.3 | `CustomEvent` cast and `next as T` casts in controls | **Low** |
| 6.1 | ReShade instructions name `overlay.exe` while the merged kit's overlay is `PrismShadeRuntime.exe` | **Medium** |
| 6.2 | `feederVersion`, download sizes, 4K advice are volatile copy held in code | **Low** |
| 1.3 | No save ordering guard; whole-record saves every toggle | **Low** |
| 1.4 | `save_settings` returns the pre-stamp revision while the file holds the stamped one | **Low** |
| 6.3 | "Start with the launcher" starts the whole session (boots Roblox, opens the overlay), not just the watcher | **Low** |

---

## 1. State sync with Rust

### 1.1 High — choosing a kit folder is wiped by the next settings save

Three facts compose into a data-loss bug:

1. `setKitDir` writes the folder in Rust and returns only `KitStatus`
   (`launcher/src-tauri/src/lib.rs:154-173`). It does not emit `SETTINGS_CHANGED` and the
   front-end never re-reads `getSettings` (`api.ts:136-138`).
2. `App` holds the whole `Settings` object in React state and every change saves that entire
   object (`App.tsx:85`, `128-131`).
3. Onboarding and the Settings page both change the kit via `setKitDir` while leaving
   `settings.kitDir` at its mount-time value (`Onboarding.tsx:42-53`, `Settings.tsx:92-105`).

So this sequence is reachable on a first run:

1. Fresh non-bundled install; `Settings.json` has no `kitDir`; `App` loads `kitDir: null`.
2. Onboarding calls `setKitDir(folder)`. Rust writes the path. `App` still has `null`.
3. "Let's go" calls `change({ ...settings, onboarded: true })` (`App.tsx:203-206`).
4. `save_settings` receives `kitDir: null`, `sanitized()` keeps it null, and the file is
   overwritten (`lib.rs:132-139`, `settings.rs:128-142`).
5. The next `kit_status` poll reads `settings.kit_dir` and returns `dir: null`
   (`lib.rs:141-152`), so Home drops back to "Setup needed".

The same happens from Settings: change the kit folder, then flip any switch, and the stored folder
reverts to whatever was loaded at mount (normally the previous folder, or null). Restarting
onboarding from Settings has the same effect (`App.tsx:189`).

The reason it is not caught by type checking is that both values are `string | null`; only the
Rust file on disk knows which one is current.

Fix shape, smallest first: have `set_kit_dir` return the stored `Settings` (or emit
`SETTINGS_CHANGED` with it) and adopt it in `App`. Better: stop sending `kitDir` from the UI at all
— make settings saves a patch of the fields the page actually edited. The whole-record save is the
general hazard; this is its first casualty.

Note for a self-contained build: `load_settings` overrides `kit_dir` from `PRISMSHADE_BUNDLED_KIT`
(`lib.rs:44-55`), and the folder step is skipped, so the shipped EXE does not hit this. Any build
where "Choose the kit folder" exists does.

### 1.2 Medium — failed saves are invisible

`change` optimistically sets state before the write and attaches only `.then` (`App.tsx:128-131`):

```ts
setSettings(next);
void saveSettings(next).then(setSettings);
```

A rejected `save_settings` (read-only profile, disk full, settings folder removed) becomes an
unhandled rejection. The switch stays flipped in the UI while the file still holds the old value;
the next poll or restart silently reverts it. No banner is ever shown. `Settings.tsx` has a
`problem` state for kit/place failures but nothing for the save path.

### 1.3 Low — no ordering guard; a full record is written per toggle

Two toggles in quick succession start two `invoke` calls. The command itself is synchronous, so in
practice the replies are usually ordered, but nothing in the UI enforces it: whichever promise
resolves last wins the state, and every payload is the full 14-field record including
`settingsRevision`. If the transport ever interleaves, a stale response reverts the newer setting
on screen while the newer write is already on disk. A sequence number compared before
`setSettings`, or serialising saves through one in-flight promise, removes the class. No debounce
also means one atomic temp-file rename per switch click (`settings.rs:171-182`); harmless, just
worth knowing.

### 1.4 Low — `save_settings` reports a different revision from the one it wrote

`settings.save()` stamps `settings_revision.max(SETTINGS_REVISION)` into the file
(`settings.rs:176`), but `save_settings` returns `clean`, the pre-stamp value
(`lib.rs:133-138`). The UI never reads the revision, so nothing breaks today; the returned object
is simply not the object on disk, which is exactly the shape that bites the next migration.

### 1.5 What is correct

- Every `Settings` field maps one-to-one, and the enum strings match exactly:
  `OutputScale::P2160` → `"p2160"`, `CaptureFps::OneTwenty` → `"oneTwenty"`, `Animations`,
  `Quality`, `Accent` all camelCase on both sides (`settings.rs:6-51`, `api.ts:5-25`).
- Load tolerates partial files, defaults the rest, drops a missing or relative kit folder, and
  migrates the revision-2 watcher default correctly (`settings.rs:144-169`, with tests).
- Save is atomic temp + rename (`settings.rs:171-182`).

---

## 2. Settings — output scale, including 4K

### 2.1 Medium — the labels are target heights; both helper texts are inverted

`OutputScale::height()` returns 0 / 1080 / 1440 / 2160 (`settings.rs:63-72`), and the overlay grows
its swap chain only when the requested height is **greater than the game window's height**
(`MSOverlayRender.cpp:198-203`; the same comparison gates the UI-scale env at
`MSWindowsOverlay.cpp:897` and `1299`). The window itself never grows, so a larger swap chain is
presented down into the game-sized window — the core mechanism in the Settings copy is accurate.

But that means the useful mapping is "one step above your window", not "your display":

| Game window height | 1080p | 1440p | 4K |
|---|---|---|---|
| 720 | 1.5x supersample | 2x | 3x |
| 1080 | no-op | 1.33x | 2x |
| 1440 | no-op | no-op | 1.5x |
| 2160 (fullscreen 4K) | no-op | no-op | **no-op** |

The two helper paragraphs say the reverse:

- `Settings.tsx:274-279`: "4K supersampling is only worth it on a 1440p or 4K display… On a 1080p
  screen the frame is rendered at 4K and then thrown away by the downscale, so it costs GPU time
  and buys nothing." A 1080p screen is exactly where 4K does supersample (2x2 pixels), and a
  fullscreen 4K window is exactly where it does nothing. The downscale is not "throwing it away";
  it is the downsample that produces the antialiasing.
- `Settings.tsx:280-285`: "Best on a 1440p display." A 1440p display with a 1440-tall window takes
  the no-op branch (`2160 > 1440` is true for 4K, but the 1440p option itself is equal). The 1440p
  option is only meaningful on a 1080p or smaller window.

There is no 4K-specific code path: `p2160` is the height 2160, and width is derived from the game
aspect (`MSOverlayRender.cpp:200-202`). On a 21:9 window that is 5040x2160, which is fine but not
"4K" in the 3840 sense. Worth one sentence of copy rather than a code change.

### 2.2 Medium — "costs one extra draw" understates the cost, and nothing warns at 2160

`Settings.tsx:259`: "Costs one extra draw, nothing in the client." The overlay's own full-screen
pass is one draw at either size, but every effect, the sharpen pass, the depth-composite and the
present stretch run over 4x the pixels at 2160 from a 1080 window. The swap chain alone is two
BGRA buffers at 3840x2160 (33 MB each) plus the D32 depth target and two previous-frame resources
held by the renderer (`MSOverlayRender.cpp:189-231`). There is no VRAM or frame-time note anywhere
in the row or in the 4K paragraph.

Two related pieces of copy are correct but easy to misread together:

- Capture resolution is the game window's, not the supersampled present surface; output scale does
  not raise capture detail.
- The capture-FPS row's "120 fps at 1080p can run past 1 GB a minute"
  (`Settings.tsx:295`) scales with the *captured* size, so a 4K game window is 4x that. The row
  does not say so, and the 4K helper does not mention disk at all.

### 2.3 Medium — changes apply at the next overlay start, silently

Output height, frame generation and capture FPS are read by Rust once, when it writes `Session.ini`
and starts the overlay (`lib.rs:253-265`, `339-350`; env at `control.rs:40-68`). The overlay reads
`PRISMSHADE_OUTPUT` and `PRISMSHADE_FRAMEGEN` once at startup
(`MSWindowsOverlay.cpp:353-361`, `686-689`). `start_session` with a watcher already running calls
`open_overlay_soon`, which returns immediately if an overlay exists
(`lib.rs:352-391`). So changing output scale mid-session changes nothing until Stop then Start, and
pressing Start again while running does not apply it either. No row in the Settings page says
"applies on the next session".

### 2.4 Low-Medium — the enhancer switch overwrites independent choices

The comment above the switch says the pair is "asked for together" and each keeps its own control
(`Settings.tsx:237-239`). The handlers do not:

- Turning the enhancer on sets `outputScale: "p1080"` when it was off, and forces
  `frameGeneration: true` (`249-252`). A user who had 4K before turning it off gets 1080p back.
- Turning it off sets both to off (`253-255`), so the previous scale choice is not remembered.
- Selecting *any* non-off scale forces `frameGeneration: true` (`269-271`). There is no way to
  enable supersampling alone from that row without then going to the frame-generation row and
  turning it back off, and the Output scale row does not disclose the coupling.

`qualityEnhancer` itself is a faithful OR of the two (`90`), so the switch's displayed state stays
consistent; it is the write-back that is lossy.

### 2.5 Low — a native-4K window cannot be supersampled at all

Because growth requires `outputHeight > window_height` and the maximum offered is 2160, a game at
2160 has no supersample option. If "4K" is the ceiling by design, fine; the copy should not imply
that a 4K display benefits.

---

## 3. DLSS page

### 3.1 Medium — green "DLSS 4.5 Super Resolution is supported" on a non-RTX NVIDIA card

Rust sets a warning when the adapter name is empty, when the vendor is not NVIDIA, or when DLSS 5
mode is selected on a non-50-series card (`dlss5.rs:734-749`). `vendor_of` returns `"NVIDIA"` for
any name containing `nvidia`, `geforce`, `rtx` or `quadro` (`172-183`). A GTX 1650 or an MX450
therefore has `warning: null` in DLSS 4.5 mode, and the page renders the green banner
"Dell GeForce GTX 1650 — DLSS 4.5 Super Resolution is supported." (`Dlss.tsx:112-121`). DLSS
requires RT cores. The page should either check for `RTX`/`GeForce RTX` explicitly or render the
4.5 banner as "NVIDIA card detected; DLSS needs an RTX card" when the name is not RTX.

Same root cause in the pipeline paragraph: "runs the 310.9.1 runtime for DLAA on any RTX card"
(`Dlss.tsx:138`) is true, but the page never establishes that the card *is* an RTX.

### 3.2 Medium — "RTX 50 only — DLSS 5 warning" in DLSS 4.5 mode

The Graphics card table always renders `status.series50 ? "RTX 50 — supported" : "RTX 50 only —
DLSS 5 warning"` (`Dlss.tsx:130-131`). On a 40-series card in DLSS 4.5 mode — a supported
configuration, green banner directly above — the table still says "warning". The text is about the
DLSS 5 pipeline, but it sits in a table about the adapter and reads as a warning about the current
mode. Make it `status.mode === "dlss45" ? "Not required for DLSS 4.5" : ...`.

Related default: `read_mode` returns `"dlss5"` when no state file exists (`dlss5.rs:558-580`), so a
first visit on a 30/40-series card opens with the red neural-model warning and a radio preselected
on the mode that card cannot run. Defaulting to 4.5 when `series50` is false would match the
warning's own advice ("choose it above").

### 3.3 Low — hardcoded download sizes

"Downloading 130 MB…" and "Downloading 139 MB…" (`Dlss.tsx:235`, `252`) are literals. Rust never
reports a content length and the archives are pinned releases; a version bump changes the real size
and leaves both labels lying. Either drop the number or return a `Content-Length`/known size in
`DlssStatus`.

### 3.4 Low — the feeder version is a constant, and presence is not version

`feederVersion` is `FEEDER_VERSION` (currently `2.0.0`, `dlss5.rs:25`, `809`), while
`feederDownloaded` only checks that two files exist (`752`). After a release bump, a user with the
old feeder still sees "Feeder 2.0.0 downloaded", and because the download button is hidden once
`feederDownloaded` is true (`Dlss.tsx:171-181`) there is no in-page way to fetch the new one. The
page is stale in the direction that matters. Check the version from the add-on/zip name, or always
offer "Re-download feeder".

### 3.5 Low — the mode radio is ephemeral

`mode` is local state seeded from `status.mode` (`Dlss.tsx:34`, `46-48`) and never saved. Selecting
DLSS 4.5 and navigating away resets to the stored mode; the primary button's label ("Switch to
DLSS 4.5") is the only hint that a choice is pending. If the radio is meant as a setting, persist
it; if it is meant as a one-shot install choice, label it as part of the install action.

### 3.6 Low — DLSS 5 copy in DLSS 4.5 mode, and two Remove controls

`run("Changing", ...)` announces "DLSS 5 off." / "DLSS 5 on." and the buttons read "Turn DLSS 5
off/on" regardless of `status.mode` (`Dlss.tsx:202-206`). In 4.5 mode the thing being toggled is
DLSS 4.5. Also, the page offers three destructive-looking controls for two operations: the top
"Turn off DLSS and remove it from the kit" (`95-105`), "Turn DLSS 5 off" (technique only, `202`),
and "Remove" (`207`). The top button duplicates Remove; drop one.

### 3.7 Low — picked runtime files are discarded while busy

`addFiles` opens the file dialog before `run` checks `busy` (`Dlss.tsx:50-53`, `65-70`). If another
action is in flight, the dialog succeeds, the selection is thrown away by the early return, and
nothing is said. Guard the click, or queue the paths.

### 3.8 Low — mode-dependent status rows do not follow the radio

`status.missing` and the runtime table are computed by Rust for the *stored* mode
(`dlss5.rs:789-800`), not the radio selection. Picking DLSS 5 while 4.5 is stored shows "Still
missing" for the wrong mode until an install runs. The neural-runtime download block is shown in
4.5 mode too (`Dlss.tsx:224-280`), which is unnecessary 130 MB.

### 3.9 Low — no retry after a failed status read

If `dlss5Status` rejects, `status` stays null and the page shows the error string with no control
to try again (`Dlss.tsx:36-44`, `72-79`). Navigating away and back is the only recovery.

### 3.10 Verified correct on this page

- `DlssStatus` camelCase fields match the Rust struct exactly, including `series50`, `feederVersion`,
  `neuralDownloaded` (`dlss5.rs:63-81`, `api.ts:255-269`).
- The install button is correctly gated on the feeder for **both** modes, because `install()`
  returns "download DLSS 5 first" without it (`dlss5.rs:613-619`); the page's gate is not stricter
  than the backend.
- DLSS 4.5 correctly drops a neural consumer a previous 5 install left behind and writes
  `Enabled=false`; DLSS 5 writes the two keys the neural pass needs (`dlss5.rs:630-663`).
- Download verification is pinned by SHA-256 in Rust, and the copy saying nothing is bundled is
  accurate (`dlss5.rs:42-53`, `Dlss.tsx:164-168`).
- The in-game page visibility claim matches the add-on (`windows/addon/MSMenu.cpp:3955-3963`).

---

## 4. Effects page

### 4.1 Medium — the "installed" pill can never match after a remount

Two functions build the same logical path and disagree by one prefix:

| Producer | Value |
|---|---|
| Rust `Source::installed_path` (returned by `install_shaders`) | `Community/owner/repo/branch/Shaders/File.fx` |
| TS `effectPath` (used to test `installed.has(...)`) | `Community/owner/repo/branch/Shaders/File.fx` |
| Rust `list_installed` (returned by `shader_state`) | `Shaders/Community/owner/repo/branch/Shaders/File.fx` |

`write_package` writes under `effects_root/Shaders/Community/...`
(`shaders.rs:354-362`), and `list_installed` strips `effects_root` itself, leaving the leading
`Shaders/` in the key (`shaders.rs:370-392`). `effectPath` omits it (`effects.ts:44-47`). So:

- Immediately after an install, the pill appears, because `setInstalled` is fed
  `response.installed`, which uses the other dialect (`Shaders.tsx:87-88`).
- After leaving the page or restarting, `shader_state` returns the `Shaders/...` form and no
  catalog entry matches; every installed effect loses its pill and the page offers to install it
  again.
- `devPreview.ts:126-134` returns `effectPath` values from `shader_state`, so the browser preview
  looks correct and hides the mismatch.

Fix: one path builder on both sides. Either strip the root-relative prefix for the user-effects
root in `list_installed`, or have `install_shaders`/`shader_state` return a stable id (the catalog
`(name, url)` pair is already the identity) and let the UI key on that.

### 4.2 Medium — same-basename dedupe silently drops 474 entries and leaves them selected forever

The catalog has 2,049 entries but only **1,575 distinct `.fx` basenames**. Rust dedupes by lowercase
basename before doing anything and `continue`s without recording a failure
(`shaders.rs:100-108`):

```rust
let file = shader.name.rsplit('/').next()...to_ascii_lowercase();
if !names.insert(file) { continue; }
```

The comment says two repositories' copies "land on the same path in the kit", but the path includes
`namespace = owner/repo/branch` (`shaders.rs:49-52`, `74-78`), so they do not collide. The drop is
therefore unnecessary as written, and the UI consequence is worse than the duplication it avoids:

- Select all → `selected.size` is 2,049, the install sends 2,049, Rust installs 1,575 and reports
  no failures for the other 474.
- `Shaders.tsx:88-89` clears only entries whose `effectPath` appears in `installed`, so 474 remain
  selected.
- Pressing Install again re-sends them, Rust skips them again, the same 474 remain. The page shows
  "474 selected · 1,575 installed · 0 failed" forever.

Either dedupe by full source path (then all 2,049 install) or emit a `FailedShader`/`skipped` entry
for the dropped names so the UI can clear them and say why.

### 4.3 Medium — one bad catalog URL blanks the window

`groupEffects` calls `new URL(entry.github_url)` in a `useMemo` during render (`effects.ts:18-27`,
`Shaders.tsx:46`). The catalog is fetched and cast, not validated:

```ts
return response.json() as Promise<{ effects: FxEntry[] }>;
```

(`Shaders.tsx:39`). A single relative or malformed `github_url` throws during render. There is no
error boundary anywhere under `App` (grep for `ErrorBoundary`/`componentDidCatch` finds nothing),
so React unmounts the tree: sidebar, title bar, everything. The Rust side validates every URL at
test time (`shaders.rs:432-439`) and its embedded copy is the one it installs from, but the page
does not read that copy.

Minimum fix: validate in the fetch handler (`Array.isArray`, `typeof name === "string"`, URL parse
inside try) and skip bad entries with a line in `catalogError`. A small boundary around the routed
page is worth having regardless.

### 4.4 Medium — Settings "Effects" opens a folder the installer no longer uses

`openPlace("shaders")` resolves to `kit/reshade-shaders` (`lib.rs:525-545`). Community effects are
written to `%LOCALAPPDATA%\PrismShade\user-effects\Shaders\Community\...`
(`shaders.rs:174-188`). The row text "Presets and effects live beside the overlay, where ReShade
put them" (`Settings.tsx:164`) is from before that move. Pressing Effects now shows the kit's own
`reshade-shaders` folder, which will not contain anything the Effects page installed. Either add a
`user-effects` place or change the copy and the target.

### 4.5 Low — the selector count and the selectable count are different numbers

`effectCount` counts distinct basenames (1,575) and labels "Select all 1,575 effects"
(`Shaders.tsx:50-58`, `133`), while the checkbox selects `catalog` (2,049 entries) and the status
line reports `selected.size` (entries). Clicking it makes the adjacent counter jump from "1,575
effects" to "2,049 selected", which is honest about different things but reads as a bug. Label the
selector as files/entries, or select at the same granularity as the count.

### 4.6 Low — the catalog is parsed twice with different rules

The page fetches `public/fx-catalog.json` at runtime (`Shaders.tsx:34-44`); Rust compiles the same
file with `include_str!` and only installs `(name, url)` pairs present in *its* copy
(`shaders.rs:10`, `89-111`). In a normal build both are the same bytes, so this is a stale-asset
hazard rather than a live bug: an edited or overridden web asset makes the page offer entries the
backend rejects with "This effect is not in the supplied catalog". One source (an IPC command that
returns the embedded catalog) removes it.

### 4.7 Verified correct on this page

- Selection helpers dedupe exact duplicates, keep same-name effects from different repositories,
  and the tests cover select-all beyond the old 80-row limit (`Shaders.test.ts:9-38`).
- Install is guarded against double-start (`installActive`), progress is per collection, failures
  are listed with reasons and kept for retry (`Shaders.tsx:70-98`, `168-173`).
- The Rust installer's allowlist, path-component validation, traversal/zip-bomb/symlink guards and
  resume-by-existing-file behaviour are solid (`shaders.rs:55-79`, `304-352`).
- The starter-effects claim and depth-availability claim in the page copy match the shipped menu
  and the always-on depth host; not re-verified against the kit contents on this pass.

---

## 5. Type safety

The project is `strict` (`launcher/tsconfig.json:8`). None of the following is caught by the
compiler; that is the point.

### 5.1 `invoke<T>` is an unchecked assertion at every boundary

`api.ts` declares 30+ commands with `invoke<T>`, and Tauri performs no runtime validation. Two
places where the declared type is wider than the data:

- `DlssStatus.mode` is `"dlss45" | "dlss5"` (`api.ts:267`) but Rust serialises `String`
  (`dlss5.rs:79`) produced by `read_mode`, which normalises to the two values today
  (`558-580`). The union is a promise Rust does not make. A narrow helper at the boundary
  (`const mode = raw === "dlss45" ? "dlss45" : "dlss5"`) would make it true.
- `AppInfo.bundledKit` is optional (`api.ts:91`) while Rust always serialises it
  (`lib.rs:71-78`, `105`). Optionality forces `?? false` (`Settings.tsx:88`) and hides a field
  that is actually guaranteed; worse, an older backend that omitted it would silently present a
  bundled build as non-bundled and show "Change kit folder", which then errors.

### 5.2 Cast JSON, unguarded indexing, and a duplicated path rule

- `response.json() as Promise<{ effects: FxEntry[] }>` (`Shaders.tsx:39`) is a cast, not a check;
  see 4.3.
- `noUncheckedIndexedAccess` is not enabled, so `parts[3]` in `effectPath` (`effects.ts:46`) is
  typed `string` although a short URL makes it `undefined`; the join silently produces
  `"undefined"`. With the current 2,049-entry catalog every URL is `/blob/`, so it cannot fire
  today. The catalog is a data file that changes independently of this code.
- `effectPath` and Rust `source_for` (`shaders.rs:64-79`) are two implementations of one rule
  (owner/repo/branch/path, percent-decoding, `blob` segment). They have already diverged in the
  value `list_installed` returns (4.1). One canonical function or one canonical returned id.

### 5.3 Smaller casts

- `(event as CustomEvent<SettingsValues>).detail` (`App.tsx:96`) — only this app dispatches the
  event, so safe today.
- `onChange(next as T)` in `Segmented` and `next as Accent` in `AccentPicker`
  (`controls.tsx:41`, `81`) — ToggleGroup returns `string`; the casts are the only thing tying the
  controls to their enums.
- `Document` dataset writes (`App.tsx:108-112`) are untyped strings but only consumed by CSS.

---

## 6. Stale copy

### 6.1 Medium — ReShade instructions name the wrong executable for the merged kit

`status.ts:181` and `209` tell the person to browse to `overlay.exe` when re-running the ReShade
installer. `kit::overlay_name` prefers `PrismShadeRuntime.exe`, then `overlay.exe`, then the NVIDIA
`eurotrucks2.exe` (`kit.rs:31-47`), and `control::open_overlay` passes `--overlay` when the merged
image is used (`control.rs:50-52`). The Home hero two functions above already interpolates
`kit.overlayName` (`status.ts:68`); these two strings did not get the same treatment. On the
current merged kit the instruction sends the user to a file that is not in the folder.

### 6.2 Low — volatile facts held as literals

| Fact | Where | What changes it |
|---|---|---|
| Feeder version 2.0.0 | `Dlss.tsx:179` via `DlssStatus.feederVersion` | `FEEDER_VERSION` bump, or a pre-bump file already on disk (3.4) |
| 130 MB / 139 MB | `Dlss.tsx:235`, `252` | any release rebuild |
| 310.9.1 / 310.8.Lecram / RenoDX advice | `Dlss.tsx:138`, `274-275` | runtime bump |
| "Any RTX card" | `Dlss.tsx:138` | contradicted by 3.1 |
| 4K / 1440p advice | `Settings.tsx:274-285` | contradicted by 2.1 |
| `overlay.exe` | `status.ts:181`, `209` | merged kit (6.1) |
| "Costs one extra draw" | `Settings.tsx:259` | 2.2 |
| Effects live "beside the overlay" | `Settings.tsx:164` | `user-effects` (4.4) |

`status.ts` is otherwise the best-behaved copy in the launcher: the ReShade-needed branch and the
kit step both use observed state rather than assumptions. The two exception strings above stand
out because of it.

### 6.3 Low — "Start with the launcher" describes only the watcher

The row says "Start the PrismShade watcher when this app opens… pressing Start is what puts the
controller in the tray" (`Settings.tsx:185`). The effect starts `startSession()` (`App.tsx:116-126`),
which also boots Roblox when `autoLaunchRoblox` is on and opens the overlay when a client appears
(`lib.rs:240-265`). Composed with "Boot Roblox with Start", enabling this row means launching the
launcher can launch the game. The text should say so.

---

## 7. Checked and clean

- **OutputScale mapping** — four values, exact string agreement, save/load round-trip covered by
  `settings.rs` tests.
- **Supersampling mechanism** — blt-model swap chain (`DXGI_SWAP_EFFECT_DISCARD`,
  `MSOverlayRender.cpp:85-96`) with a larger buffer than the window does present downscaled; the
  Settings claim that the effect chain runs at the higher resolution is true.
- **Overlay request parsing** — `PRISMSHADE_OUTPUT` is bounded to 480..4320 and zero on anything
  malformed (`MSWindowsOverlay.cpp:353-361`), so a stale or hostile env cannot request a 100k-high
  chain.
- **Size guard** — `resize` refuses zero and >16384 in either dimension, and falls back to the
  window size if the derived width is bad (`MSOverlayRender.cpp:191-203`).
- **Settings sanitisation** — null/relative/missing kit folders are dropped before saving;
  `set_kit_dir` refuses a folder without `injector.exe` and refuses entirely in a self-contained
  build (`lib.rs:154-173`).
- **DLSS status shape** — camelCase and field set match; the warning logic for AMD/Intel and for
  DLSS 5 on non-50 cards is right.
- **DLSS install journal** — every copy is journaled, remove restores backups, and files the
  person supplied are not deleted (`dlss5.rs:589-713`).
- **Effects installer security** — allowlist before any network access, per-component validation,
  traversal and symlink refusal, download and expanded-size ceilings, and a single write per file
  (`shaders.rs:55-79`, `304-352`).
- **Effects UI state** — selection is stable across search/filter, indeterminate state is set via
  the DOM property, and the install button is disabled with no kit or no selection.

---

## 8. Tests

Present and useful: catalog dedupe/grouping/select-all (`Shaders.test.ts`), hero/step copy
(`status.test.ts`), diagnostics and colour helpers.

Missing, in order of what the findings depend on:

1. **No `effectPath` test at all.** It is the one TS function that must agree with Rust, and it is
   where 4.1 lives. A table test over a few real catalog rows (nested path, encoded space, `master`
   vs `main`) is cheap.
2. **No cross-language parity test for installed keys.** A Rust unit that prints
   `list_installed` for a synthetic effects root, mirrored against `effectPath`, would have caught
   the `Shaders/` prefix.
3. **No test for same-basename selection.** 4.2 only appears when the input has duplicate
   basenames across repositories; the helper tests use one name per repo.
4. **No test for the Settings handlers.** The enhancer round-trip and the scale→frame-generation
   coupling are pure functions in the component today; extracting and testing them would pin the
   intended semantics before changing the copy.
5. **No runtime validation tests for the API boundary.** No test parses a malformed catalog or a
   `DlssStatus` with an unexpected `mode`.
6. **No test for the kit-folder save path.** It is a component/integration flow, but it is the only
   data-loss bug in this report and deserves one.

---

## 9. Priority

| # | Fix | Effort |
|---|---|---|
| 1 | Adopt the stored Settings after `set_kit_dir` (or stop sending `kitDir` from the UI) — 1.1 | small |
| 2 | Handle `saveSettings` rejection (1.2) | one `.catch` + banner |
| 3 | One installed-path dialect for effects, or key by catalog id — 4.1 | small, both sides |
| 4 | Correct the 1440p/4K helper text and add the "applies next session" line — 2.1, 2.3 | copy only |
| 5 | Fix same-basename dedupe or report the skips — 4.2 | small |
| 6 | Validate the catalog at the fetch and add a page-level error boundary — 4.3 | small |
| 7 | RTX check for the DLSS 4.5 banner and mode-aware table/warning copy — 3.1, 3.2 | small |
| 8 | Point "Effects" at `user-effects` and fix the row text — 4.4 | small |
| 9 | Choose the overlay name from `kit.overlayName` in both ReShade strings — 6.1 | two lines |
| 10 | Remove volatile literals (sizes, version) or source them from status — 3.3, 3.4 | small |
| 11 | Decouple the enhancer from the output-scale write-back, or state the coupling — 2.4 | small |
| 12 | Tighten the boundary types (`mode` guard, non-optional `bundledKit`, catalog validation) — 5 | small |

Items 1 and 3 are the two that change behaviour for a normal user on a normal day. Item 2 is the
one that turns a disk error into a wrong-looking switch instead of a message.

---

## 10. Bottom line

The launcher's settings model is correct at rest and wrong in motion. Every enum and field agrees
with Rust, save/load is atomic and sanitised, and the four output-scale values are exactly the
heights the overlay expects. The failures are in the transitions: a kit folder written by one
command and forgotten by the next save; an output-scale label that describes the opposite of what
the overlay's `>` check does; an effects page that writes one path dialect and reads another; and a
DLSS page that treats "NVIDIA" as "RTX" while hardcoding the numbers a release will change.

None of these need new architecture. The kit-folder bug is the only one that loses a user's
configuration; the rest cost support time and trust in the copy. The strongest structural fix is
the one that prevents the first three: make settings saves a patch of the fields the page edited,
and make installed effects carry the same id from Rust to the pill.
