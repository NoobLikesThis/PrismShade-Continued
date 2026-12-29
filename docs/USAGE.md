# Usage

## Running PrismShade

After building with `./tools/msdev.ps1 windows launcher`, choose one of:

- **Single-file launcher:** `out\PrismShade.exe`. On first start it extracts its embedded
  kit to `%LOCALAPPDATA%\PrismShade\kit` and opens the launcher. The payload is a plain zip
  in a `.pskit` PE section; no server or installer is involved.
- **Loose kit:** `out\launcher-kit\PrismShade.exe`. The kit files sit beside the executable,
  so no extraction is needed. You can copy the whole `out\launcher-kit` folder anywhere.

You can also use the Tauri installer from `out\launcher\target\release\bundle\nsis\` to
install the launcher application; a loose kit still has to be placed beside it or chosen
on the launcher's first-run screen.

1. Launch `PrismShade.exe` and accept the UAC elevation prompt. The launcher works
   unelevated, but attaching the depth host to a running Roblox client requires elevation.
2. On the Home screen press **Start PrismShade**. The launcher starts the depth supervisor
   (`prismshade-injector.exe`), the controller (`injector.exe`) and, once the client is
   ready, the overlay (`overlay.exe`).
3. Launch or join a Roblox experience. The depth supervisor recognizes the standard x64
   `RobloxPlayerBeta.exe` client and arms the stub with `mapdisguised` + `patchom`.
4. Once the session reports ready, press **`Home`** in game to open or close the PrismShade
   menu. `Ctrl+Home` toggles overlay input when needed.

### Kit selection

The launcher looks for a kit in this order:

1. An embedded `.pskit` payload in the running executable.
2. A kit beside `PrismShade.exe` (`injector.exe` in the same folder, `kit` subfolder, or
   parent folder).
3. The folder saved in `Settings.json` from a previous run.

If none is found, choose the kit folder on the welcome screen.

## In-game menu

Press **`Home`** to toggle the menu. The menu is drawn by the overlay's own Dear ImGui
host (`PrismShade.addon`) and provides:

- **Effects:** expand/collapse effect cards, enable/disable techniques, search the effect
  library, add effects from the installed library, reload effects.
- **Presets:** switch, save and edit presets. Presets are stored under
  `%LOCALAPPDATA%\PrismShade\presets` and survive payload updates.
- **Performance:** DLSS 4 / FSR 3.1 upscaling modes (when a matching vendor runtime is
  present), frame generation multiplier and Under-UI/Over-UI selection, PrismNeural,
  ray tracing, weather/skybox and Steady effects controls.
- **Depth options:** Real Distances, measured camera/FOV following, depth settings for
  depth-reading effects such as MXAO, SSR and depth of field.
- **Appearance and key bindings:** theme, accent colour, overlay visibility and shortcuts.

Preferences are stored in `%LOCALAPPDATA%\PrismShade\PrismShade.ini`.

## Launcher pages

- **Home:** live session status, primary Start/Stop action, continue-playing shelf, quick
  effect packs, setup checklist.
- **Games:** recent and explore Roblox games, launch by card or place ID, official
  `roblox://` deep-link launch.
- **Effects:** search the bundled effect catalog, install selected effects/collections
  from their upstream GitHub repositories into `%LOCALAPPDATA%\PrismShade\user-effects`,
  and reload them in game.
- **AI Upscaling:** DLSS 5 page for the optional feeder/neural runtime downloads and
  NVIDIA runtime selection; DLSS/FSR 3.1 in-game modes are configured from the menu.
- **Captures:** list recordings, pick a preset and render a take again at a chosen height,
  optionally with offline frame interpolation (`Off (1x)`, `2x`, `3x`, `4x`), open/reveal
  the result, delete takes.
- **Diagnostics:** tail the newest overlay and controller logs, copy log text, open kit and
  log folders, and view human-readable failure explanations.
- **Settings:** launcher appearance, accent colour, Roblox install target, custom cursor,
  emote-wheel and font replacement with backups, kit folder selection.

## Effects

- Starter effects and configs ship in the kit (`prismshade-shaders/`).
- Community effects are downloaded on demand from the catalog; they are not bundled in
  the repository. Each file keeps its author's license.
- Effects are compiled against the game's client colour and paired depth. Under-UI mode
  grades before Roblox's UI pass by default; switch **Over UI** in the menu for the older
  full-frame path.
- Original downloaded `.fx` files are never edited on disk; compatibility patches are
  applied in memory during compilation.

## Optional DLSS / FSR runtimes

NVIDIA Streamline/DLSS and AMD FidelityFX runtime DLLs are not redistributed. PrismShade
runs without them; the DLSS/FSR modes become available when the DLLs are present in either:

- `<kit>\prismshade-framegen\`
- `%LOCALAPPDATA%\PrismShade\prismshade-framegen\`

See [prismshade-framegen/README.md](../prismshade-framegen/README.md) for the exact file
names. For frame generation, Windows Hardware-Accelerated GPU Scheduling (HAGS) should
be enabled.

## Captures and offline rendering

- **Record:** Under-UI recording captures the pre-UI scene colour plus full-resolution
  depth sidecars using NVENC H.264. Live frame generation is paused while recording.
- **Captures page:** each take can be re-rendered with `prismshade-render.exe` at a chosen
  height; optional offline interpolation runs a 4-level D3D11 optical-flow pass for
  2x/3x/4x output.

## Manual kit launch (troubleshooting)

The launcher is the supported path. For diagnosis you can run the pieces by hand from a
loose kit folder:

1. Open `injector.exe` in a console and keep it open. It watches for the Roblox client and
   prints the log folder.
2. Start Roblox and join an experience.
3. Open `overlay.exe` from the same folder; it activates an existing overlay if already
   running.
4. Close the overlay, then Roblox, then `injector.exe` to end the session.

See [windows/TESTING.md](../windows/TESTING.md) for control tests and log locations.

## Removing PrismShade

Close the launcher and game session, then delete the launcher executable and the
`%LOCALAPPDATA%\PrismShade` folder (which contains the extracted kit, presets,
`user-effects`, settings and caches). The repository itself and the build tree under `out/`
can be removed separately.
