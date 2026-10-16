# PrismShade launcher for Windows

A Tauri 2 and React app that starts and watches the Windows kit: the watcher (`injector.exe`),
the overlay, ReShade and `PrismShade.addon`. It adds nothing to the capture path
([ADR 0039](../docs/adr/0039-the-windows-launcher-is-a-tauri-app-in-the-games-look.md)).

## What it does

- Home shows the state of the kit, ReShade, the add-on, Roblox and the watcher, with one button
  for the next step: choose the kit folder, get ReShade, start, open the overlay.
- Diagnostics tails the newest watcher log and opens the logs folder.
- Settings sets the accent, shader quality, animations and the kit folder, and opens the kit's
  presets and effects folders.
- The welcome tour finds the kit and checks ReShade.

Depth effects cannot work on window capture, and Home says so.

## Run it

```powershell
cd launcher
npm install
npm run dev          # browser preview with mocked commands, http://localhost:1422/?preview=ready
npm run tauri dev    # the real window, on Windows
```

Preview scenes: `ready`, `waiting`, `rendering`, `failed`, `setup`, `noreshade`, `limited`,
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
