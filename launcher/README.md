# PrismShade launcher for Windows

A Tauri 2 and React app that starts and watches the Windows kit: the watcher (`injector.exe`),
the overlay, PrismShade and `PrismShade.addon`. It adds nothing to the capture path
([ADR 0039](../docs/adr/0039-the-windows-launcher-is-a-tauri-app-in-the-games-look.md)).

## What it does

- The shell is a dark gaming hub: a top bar with live session status and the linked account, an
  icon rail, and real sections for Home, Games, Effects, AI Upscaling, Captures, Diagnostics and
  Settings.
- Home is the hub: a status hero with the primary action, a **Continue playing** shelf built from
  Roblox player logs on this PC, live Popular/Trending shelves from Roblox's public explore feed,
  quick effect packs, and a right rail with the Roblox account card, a featured game, the setup
  checklist and the in-game Home key hint.
- Games lists the account's real played history first, then live explore categories with search,
  launch-by-card and an open-by-ID/`roblox.com/games/...` link field. Launching starts or reuses
  the PrismShade session, opens Roblox's official `roblox://experiences/start?placeId=` deep link, and records the recent
  game.
- **Roblox account linking:** Sign in opens Roblox's own login page in a private, isolated Tauri
  webview (`roblox-login`, not in any capability). The `.ROBLOSECURITY` cookie is read once to
  confirm the profile and then dropped; only `{ userId, username, displayName }` is stored in
  `roblox-account.json` and the avatar is fetched as a PNG data URL. Sign out removes the profile.
- **In-game customisation:** Settings lets you import a custom cursor PNG, a custom emote-wheel PNG
  and a custom `.ttf`/`.otf` font. Files are kept in `%LOCALAPPDATA%\PrismShade\customization`,
  originals are backed up per Roblox version, and the replacements are applied to every installed
  Roblox content folder on import, launcher start and session start. **Restore default** puts the
  originals back.
- **Play history:** `played_games` parses confirmed joins from the newest Roblox `*_Player_*.log`
  files in `%LOCALAPPDATA%\Roblox\logs` (skipping crash/studio/oversized logs), merges them into
  `%LOCALAPPDATA%\PrismShade\played-history.json` so older sessions survive log rotation, then
  enriches the newest entries with public Roblox names, creators, player counts and icons.
- Effects uses the supplied 2,049-entry JSON catalog, grouped into 62 GitHub collections, plus
  quick packs. Select individual effects, a collection, search matches, or the entire catalog.
  Selections keep their source identity, including repeated filenames.
- Sharpness, Frame generation, Snow, Animated background, Animations, Launcher visuals and accent
  colour all persist through `save_settings`; the accent seed feeds the launcher, `Session.ini`
  and the in-game menu.
- Captures lists recordings, lets each take pick a preset, renders again at a chosen height,
  opens/reveals the take and asks before deleting.
- Diagnostics tails the newest overlay and controller logs with readable status lines, copies the
  log, and opens the kit/log folders.
- The welcome tour finds the kit, picks a starter effect pack and reaches the in-game Home key
  step; the bundled installer build skips folder selection.
- A short starfield boot splash shows while settings load, and a recovery card with Retry appears
  if settings cannot be read.

Preview extras: `?preview=ready|waiting|rendering|failed|setup|noengine|limited|onboarding` and
`&unlinked=1` for the account link state.

## Single-EXE delivery

The downloadable EXE prepares its included kit automatically in AppData and opens the
launcher. Its welcome flow skips folder selection. The normal ZIP remains a dev build
artifact used as the embedded payload. See [the bootstrap notes](../windows/bootstrap/README.md)
and [ADR 0048](../docs/adr/0048-single-exe-delivery-prepares-a-versioned-kit.md).

## Run it

```powershell
cd launcher
npm install
npm run dev          # browser preview with mocked commands, http://localhost:1422/?preview=ready
npm run tauri dev    # the real window, on Windows
```

Preview scenes: `ready`, `waiting`, `rendering`, `failed`, `setup`, `noprism`, `limited`,
`onboarding`.

## Check it

```powershell
npm run typecheck
npm test
cd src-tauri
cargo test
```

The Rust tests cover the kit, logs, processes, Roblox install and settings, and run on any
platform. The window-closing code builds only for Windows.
Nothing here has been run inside the Tauri window yet.

## Community effect installation

The JSON lists sources; it is not a license grant. Catalog effects are fetched on demand
from GitHub, rather than redistributed in the PrismShade ZIP. Each project retains its
upstream terms, including any restrictions embedded in individual shaders. The devs must
review those terms before bundling third-party effects in a release.

The installer downloads each selected repository/reference archive once per batch. It
installs only selected FX files, plus the archive's shared FXH headers, textures and license
notices. Directory structure and repository/reference namespaces keep repeated filenames
separate. Shared `PrismShade.fxh` and `PrismShadeUI.fxh` are fetched from upstream
at revision `fd0022170615ce0d8162d219bff07232fa6dd84f` when missing.

Archived paths must match the supplied catalog. Moved files, missing branches, unavailable
repositories and oversized collections report failures and retain their selections for retry.
The installer limits archives to 256 MiB downloaded, 512 MiB expanded, 30,000 entries and
64 MiB per extracted file. It rejects traversal, symlinks and conflicting Windows paths;
it does not extract executables. Existing presets are preserved.

Downloading does not establish compilation or visual compatibility. Effects with external
project dependencies or GShade-specific APIs may still require additional work. Window
capture has no scene depth. After installation, press Home and choose Reload effects.

Building the launcher requires Rust 1.88 or later for the ZIP reader.
