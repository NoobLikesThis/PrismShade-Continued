# PrismShade launcher for Windows

A Tauri 2 and React app that starts and watches the Windows kit: the watcher (`injector.exe`),
the overlay, PrismShade and `PrismShade.addon`. It adds nothing to the capture path
([ADR 0039](../docs/adr/0039-the-windows-launcher-is-a-tauri-app-in-the-games-look.md)).

## What it does

- Home shows the state of the kit, PrismShade, the add-on, Roblox and the watcher, with one button
  for the next step: choose the kit folder, get PrismShade, start, open the overlay.
- Effects uses the supplied 2,049-entry JSON catalog, grouped into 62 GitHub collections.
  Select individual effects, a collection, search matches, or the entire catalog.
  Selections keep their source identity, including repeated filenames.
- Diagnostics tails the newest watcher log and opens the logs folder.
- Settings sets the accent, shader quality, animations and the kit folder, and opens the kit's
  presets and effects folders.
- The welcome tour finds the kit and checks PrismShade.

Depth effects cannot work on window capture, and Home says so.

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
