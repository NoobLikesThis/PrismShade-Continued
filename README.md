<p align="center">
  <img src="launcher/src-tauri/icons/128x128.png" width="128" alt="PrismShade logo">
</p>

<h1 align="center">PrismShade for Windows</h1>

<p align="center">
  Native Direct3D 11 post-processing engine and in-game overlay for Roblox on Windows, with paired client colour/depth, <code>.fx</code> shader compilation, optional DLSS/FSR upscaling and frame generation, hardware ray tracing, and a dedicated Tauri launcher.
</p>

<p align="center">
  <img alt="Version 0.3.0" src="https://img.shields.io/badge/version-v0.3.0-blue?style=flat-square">
  <img alt="Platform Windows 10/11 x64" src="https://img.shields.io/badge/Windows-10%2F11%20x64-black?style=flat-square&logo=windows">
  <img alt="Graphics D3D11 / D3D12" src="https://img.shields.io/badge/API-D3D11%20%2F%20D3D12-orange?style=flat-square">
  <img alt="Launcher Tauri 2 + React" src="https://img.shields.io/badge/Launcher-Tauri%202%20%2B%20React-24C8DB?style=flat-square">
  <img alt="License GPL-3.0" src="https://img.shields.io/badge/License-GPL--3.0-blue?style=flat-square">
</p>

<p align="center">
  <img src="docs/preview/menu.jpg" width="86%" alt="PrismShade in-game effects menu">
</p>

## Overview

PrismShade renders its own Direct3D 11 post-processing pipeline over the Roblox client on Windows. A compact mapped stub publishes the client's colour and paired depth into shared rings; the overlay runs the bundled `.fx` engine before Roblox draws its UI (Under-UI), then composites the result with the in-game menu. A Tauri 2 + React launcher prepares the kit, starts sessions, manages presets, effects and captures, and exposes diagnostics.

## Key Features

- **Own D3D11 FX Engine**: compiles ReShade-style `.fx` shaders with the vendored reshadefx compiler, preserves uniforms and presets, and renders techniques against the game's colour and depth without an external ReShade install.
- **Under-UI Rendering & Paired Depth**: the mapped client stub delivers client colour and zero-lag paired depth through shared bridge rings. Scene effects run before Roblox's UI pass so HUD and text stay crisp; window capture remains a fallback colour source.
- **In-Game Menu (`Home`)**: Dear ImGui overlay hosted by the overlay process, with effect search, per-effect settings, presets, accent colours, and live status.
- **DLSS 4 / FSR 3.1 Upscaling & Frame Generation**: optional Under-UI or Over-UI super resolution (DLAA/Native AA, Quality, Balanced, Performance, Ultra Performance, 1.5x Supersampling), frame generation, and Reflex low-latency integration when the vendor runtime DLLs are supplied.
- **Hardware Ray Tracing (DXR 1.1) & Weather**: optional ray-traced effects and a custom weather/skybox system built on Direct3D 12 interop.
- **Steady Effects & LUTs**: temporal smoothing for occlusion/reflection grain, Real Distances depth helpers, and `.cube` / ReShade PNG LUT support.
- **Tauri Launcher**: session start/watch, effect catalog installer, custom cursor/emote/font customisation, DLSS 5 page, captures gallery, log diagnostics.
- **Offline Renderer & Recorder**: NVENC H.264 recording with full-resolution depth sidecars, `prismshade-render.exe` offline post-processing, and offline 2x-4x frame interpolation.
- **Kit & Distribution Tooling**: single-EXE launcher payloads (`.pskit` section), CMake presets/builds for MSVC and MinGW cross-builds, CTest coverage, and repository/distribution verification scripts.

## Requirements

- **Windows 10 or Windows 11 x64**.
- **Roblox** x64 client installed.
- **Build from source**: Visual Studio 2022 (or newer) with the C++ desktop workload and Windows SDK, CMake 3.28+, Python 3.9+, Git. MinGW-w64 is supported for cross-builds.
- **Launcher**: Node.js 20+ and Rust 1.88+ (Tauri 2).
- **Administrator rights** for the injector/depth supervisor to attach to a running Roblox client.

## Quick Start (Build from Source)

From the repository root in PowerShell:

```powershell
# Configure, build, run CTest, verify repository and distribution tooling
./tools/msdev.ps1 windows verify

# Build a test kit ZIP under out/
./tools/msdev.ps1 windows package

# Stage the launcher kit and build the Tauri installer
./tools/msdev.ps1 windows launcher
```

Direct CMake equivalent:

```powershell
cmake -S windows -B out/windows-x64 -DBUILD_TESTING=ON -DPRISMSHADE_ALLOW_PIPE_PUBLISHER=OFF
cmake --build out/windows-x64 --config Release --parallel
ctest --test-dir out/windows-x64 -C Release --output-on-failure -LE gpu
py -3 tools/verify_repository.py --root .
```

The launcher frontend can also be run on its own:

```powershell
cd launcher
npm install
npm run typecheck
npm test
npm run tauri dev
```

## First Launch & Usage

1. Build the kit and launcher with `./tools/msdev.ps1 windows launcher` (or packaging output under `out/`).
2. Start `PrismShade.exe`, choose the kit, and press **Start**. Accept the UAC prompt so the depth supervisor and injector can attach.
3. Launch Roblox (or let the launcher open it). Once the session reports `ready`, press **`Home`** in game to open or close the overlay menu.
4. Choose presets and effects in the menu, or install community effect packs from the launcher's Effects page.
5. Set `PRISMSHADE_CLOSE_ROBLOX=1` if you want closing PrismShade to close the game session too.

Optional DLSS/FSR runtime libraries are not bundled; see [prismshade-framegen/README.md](prismshade-framegen/README.md) for the file names and locations.

## Repository Layout

| Path | Contents |
| --- | --- |
| `windows/engine/` | Direct3D 11 `prismfx` shader compiler/runtime and engine tests |
| `windows/overlay/` | Overlay host, render pipeline, interop bridge, DLSS/FSR backends, recorder, DXR and weather |
| `windows/bridge/`, `windows/stub/`, `windows/transport/` | Client stub, shared colour/depth rings, bridge page and packet codecs |
| `windows/loaders/`, `windows/controller/`, `windows/platform/` | Injector, depth host, controller/pipe/session management, platform utilities |
| `windows/addon/`, `windows/proxy/`, `windows/render/` | In-game menu add-on, DXGI proxy engine host, offline renderer |
| `launcher/` | Tauri 2 + React/TypeScript desktop launcher |
| `tools/` | Build, packaging, embedding, verification and diagnostic scripts |
| `docs/` | Architecture, ADRs, audits, testing and development notes |
| `third_party/` | Vendored third-party headers and licenses |

## Documentation

- [docs/ARCHITECTURE-2026-12-19-new-engine.md](docs/ARCHITECTURE-2026-12-19-new-engine.md) — current engine, bridge, loader and packaging architecture.
- [windows/TESTING.md](windows/TESTING.md) — kit setup, diagnostics and test controls.
- [windows/engine/README.md](windows/engine/README.md) — engine API, shader pipeline, tests and limits.
- [launcher/README.md](launcher/README.md) — launcher features, development and community effect installation.
- [docs/WINDOWS-RAYTRACING.md](docs/WINDOWS-RAYTRACING.md) — hardware ray tracing notes.
- [docs/UNDER-UI-FX-DEV-NOTES.md](docs/UNDER-UI-FX-DEV-NOTES.md) — Under-UI contract and rendering invariants.
- [docs/README.md](docs/README.md) — documentation index and ADR list.
- [THIRD-PARTY-NOTICES.md](THIRD-PARTY-NOTICES.md) — bundled third-party components and licenses.

## License

PrismShade for Windows is licensed under the GNU General Public License v3.0. See [LICENSE](LICENSE) and [THIRD-PARTY-NOTICES.md](THIRD-PARTY-NOTICES.md).
