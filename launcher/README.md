# PrismShade launcher for Windows

A Tauri 2 + React/TypeScript desktop app that prepares the kit, starts and stops PrismShade
sessions, and manages effects, captures, Roblox customisation and diagnostics. The launcher
does not modify the capture or rendering path; it drives the kit binaries.

## What it does

- **Home:** session status hero with Start/Stop, continue-playing shelf from local Roblox
  player logs, live public explore shelves, quick effect packs and setup checklist.
- **Games:** recent played games, explore categories with search, launch by card or
  `roblox.com/games/...` / place ID, official `roblox://experiences/start?placeId=` deep
  link.
- **Roblox account:** sign-in opens Roblox's own login page in an isolated private webview;
  `.ROBLOSECURITY` is read once to confirm the profile and discarded. Only `{ userId,
  username, displayName }` and an avatar data URL are stored in `roblox-account.json`.
- **Effects:** 2,049-entry JSON catalog grouped into 62 GitHub collections plus quick packs.
  Selected FX files, shared headers, textures and license notices are downloaded from
  upstream repositories into `%LOCALAPPDATA%\PrismShade\user-effects`; archives are bounded
  (256 MiB download, 512 MiB expanded, 30,000 entries, 64 MiB per file) and reject
  traversal, symlinks and conflicting Windows paths.
- **AI Upscaling:** DLSS 5 page for optional feeder/neural runtime downloads and NVIDIA
  runtime selection; in-game DLSS/FSR 3.1 modes are controlled from the overlay menu.
- **Captures:** lists recordings, lets each take pick a preset and re-render at a chosen
  height, optionally with offline 2x–4x frame interpolation (`prismshade-render.exe`), and
  open/reveal/delete takes.
- **Diagnostics:** tails the newest overlay and controller logs with readable status
  lines, copies logs, opens kit/log folders and explains common failure codes.
- **Settings:** theme/accent, launcher visuals, Roblox install target, custom cursor,
  emote-wheel and font replacement with per-version backups (`Restore default` restores
  originals), kit folder selection.

Session control elevates through the Windows prompt (`elevation.rs`); if elevation is
declined the launcher stays open for settings and diagnostics but attaching to Roblox will
fail with an access error.

## Kit and payload handling

- `payload.rs` reads an embedded plain zip from the launcher's `.pskit` PE section (or the
  legacy appended trailer) and extracts it to `%LOCALAPPDATA%\PrismShade\kit`.
- `kit.rs` can also use a kit folder beside `PrismShade.exe` or a folder chosen in settings.
- Presets, `PrismShade.ini` menu preferences and user effects are preserved outside the
  extracted kit.
- `tools/msdev.ps1 windows launcher` builds the launcher and stages the complete loose kit
  plus the single-file `.pskit` executable. See [../docs/BUILD.md](../docs/BUILD.md).

## Development

```powershell
cd launcher
npm install
npm run typecheck
npm test
npm run dev          # browser preview with mocked commands, http://localhost:1422/?preview=ready
npm run tauri dev    # real Tauri window
cd src-tauri
cargo test
```

Preview scenes: `?preview=ready|waiting|rendering|failed|setup|noengine|limited|onboarding`
and `&unlinked=1` for the account state.

Build requires Node.js 20+ and Rust 1.88+ (the ZIP reader uses Rust 1.88 features) and the
installed WebView2 runtime. The Tauri cargo target directory is `../out/launcher/target`
via `src-tauri/.cargo/config.toml`.

## Community effects

The JSON catalog lists upstream sources; it is not a license grant. Effects are fetched on
demand and are not redistributed in the repository or release archives. Each project keeps
its own terms, including restrictions embedded in individual shaders. Downloading does not
guarantee compilation or visual compatibility; effects with external dependencies or
GShade-specific APIs may need manual adjustment. After installation press `Home` in game
and choose **Reload effects**.
