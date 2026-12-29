<p align="center">
  <img src="launcher/src-tauri/icons/128x128.png" width="128" alt="PrismShade logo">
</p>

<h1 align="center">PrismShade for Windows CONTINUED</h1>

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

PrismShade renders its own Direct3D 11 post-processing pipeline over the Roblox client on Windows. A compact mapped stub publishes the client's colour and paired depth into shared rings through a bridge page; the overlay runs the bundled `.fx` engine before Roblox draws its UI (Under-UI), then composites the result with the in-game menu. A Tauri 2 + React launcher prepares the kit, starts sessions, manages presets, effects and captures, and exposes diagnostics.

## Key Features

- **Own Direct3D 11 FX Engine**: compiles ReShade-style `.fx` files in memory with the vendored reshadefx compiler + D3DCompile, preserves uniforms, textures and presets, and renders techniques against the game's colour and depth without an installed ReShade.
- **Mapped Client Stub & Paired Depth**: `graphics_cache.dll` is manual-mapped into the client and delivers paired colour/depth rings through the bridge page. Under-UI scene grading runs before Roblox's UI pass so HUD and text stay crisp; window capture remains a fallback colour source.
- **In-Game Menu (`Home`)**: Dear ImGui overlay hosted by the overlay process, with effect search, per-effect settings, presets, accent colours, depth controls and live status.
- **DLSS 4 / FSR 3.1 Upscaling & Frame Generation**: optional Under-UI or Over-UI super resolution (DLAA/Native AA, Quality, Balanced, Performance, Ultra Performance, 1.5x Supersampling), frame generation and Reflex low-latency integration when the vendor runtime DLLs are supplied.
- **Hardware Ray Tracing (DXR 1.1) & Weather**: optional ray-traced reflections/GI and a custom weather/skybox system built on Direct3D 12 interop.
- **Steady Effects, Real Distances & LUTs**: temporal smoothing, measured-camera depth helpers and `.cube` / PNG LUT support.
- **Tauri Launcher**: session start/watch, community effect catalog installer, custom cursor/emote/font replacement, DLSS 5 page, captures gallery and log diagnostics.
- **Offline Renderer & Recorder**: NVENC H.264 recording with full-resolution depth sidecars, `prismshade-render.exe` offline post-processing and offline 2x–4x frame interpolation.
- **Plain Packaging**: `msdev.ps1` builds a loose kit, a self-contained single-file `PrismShade.exe` with a plain `.pskit` payload section, a test-kit ZIP and a Tauri installer.

## Requirements

- **Windows 10 or Windows 11 x64**.
- **Roblox** x64 client installed.
- **Build from source**: Visual Studio 2022 or newer with the C++ desktop workload and Windows SDK, CMake 3.28+, Python 3.9+ and Git. MinGW-w64 is supported for native cross-builds.
- **Launcher build**: Node.js 20+ and Rust 1.88+ (Tauri 2), plus the Microsoft Edge WebView2 runtime.
- **Administrator rights** for the depth host/injector to attach to a running Roblox client.

## Quick Start (Build from Source)

From the repository root in PowerShell:

```powershell
# Configure, build Release, run CTest, verify repository and distribution tests
./tools/msdev.ps1 windows verify

# Build only the native targets into out/windows-x64/artifacts
./tools/msdev.ps1 windows build

# Build the runnable test-kit ZIP under out/
./tools/msdev.ps1 windows package

# Build the complete loose kit, single-file launcher and Tauri installer
./tools/msdev.ps1 windows launcher
```

`launcher` produces:

- `out/launcher-kit/` — loose kit with `PrismShade.exe` beside every kit file; run directly.
- `out/PrismShade.exe` — single-file launcher with the kit embedded as a plain `.pskit` section.
- `out/launcher/target/release/bundle/nsis/` — Tauri NSIS installer for the launcher app.

Direct CMake equivalent:

```powershell
cmake -S windows -B out/windows-x64 -DBUILD_TESTING=ON -DPRISMSHADE_ALLOW_PIPE_PUBLISHER=OFF
cmake --build out/windows-x64 --config Release --parallel
ctest --test-dir out/windows-x64 -C Release --output-on-failure
py -3 tools/verify_repository.py --root .
```

Launcher-only development:

```powershell
cd launcher
npm install
npm run typecheck
npm test
npm run tauri dev
```

See [docs/BUILD.md](docs/BUILD.md) for test filters, `-Nvidia` builds, cross-builds and verification details.

## First Launch & Usage

1. Run `out/PrismShade.exe` (single-file) or `out/launcher-kit/PrismShade.exe` (loose kit).
2. Accept the UAC prompt so the depth host can attach, then press **Start PrismShade** in the launcher.
3. Launch or join a Roblox experience. Once the session reports ready, press **`Home`** in game to open or close the overlay menu.
4. Choose presets and effects in the menu, or install community effect packs from the launcher's Effects page.

Optional DLSS/FSR runtime DLLs are not bundled; see [prismshade-framegen/README.md](prismshade-framegen/README.md) for the file names and locations. Full usage is in [docs/USAGE.md](docs/USAGE.md).

## Repository Layout

| Path | Contents |
| --- | --- |
| `windows/stub/` | Manual-mapped client stub (`graphics_cache.dll`) and shader helpers |
| `windows/bridge/` | Bridge page layout, colour/depth rings and publishers |
| `windows/engine/` | Direct3D 11 `prismfx` shader compiler/runtime and tests |
| `windows/overlay/` | Overlay host, render pipeline, D3D12 interop, DLSS/FSR, DXR, weather and recorder |
| `windows/loaders/`, `windows/controller/` | Manual mapper, injector/depth host and session controller |
| `windows/addon/`, `windows/proxy/`, `windows/render/` | In-game menu add-on, DXGI proxy engine host, offline renderer |
| `windows/assets/` | Engine config, starter shaders, fonts, icons and licenses staged into kits |
| `launcher/` | Tauri 2 + React/TypeScript desktop launcher |
| `tools/` | Build, packaging, embedding, verification and diagnostic scripts |
| `docs/` | Architecture, build, usage, Under-UI and ray tracing documentation |
| `third_party/` | Vendored third-party headers and licenses |

## Documentation

- [docs/ARCHITECTURE.md](docs/ARCHITECTURE.md) — kit layout, stub, bridge, overlay, engine and launcher architecture.
- [docs/BUILD.md](docs/BUILD.md) — build, test, packaging and cross-build reference.
- [docs/USAGE.md](docs/USAGE.md) — launcher, menu, effects, captures and optional runtimes.
- [windows/TESTING.md](windows/TESTING.md) — kit operation, diagnostics, test controls and verification.
- [docs/UNDER-UI-FX-DEV-NOTES.md](docs/UNDER-UI-FX-DEV-NOTES.md) — Under-UI rendering contract and depth debugging.
- [docs/WINDOWS-RAYTRACING.md](docs/WINDOWS-RAYTRACING.md) — hardware DXR 1.1 ray tracing pipeline.
- [docs/README.md](docs/README.md) — full documentation index.
- [THIRD-PARTY-NOTICES.md](THIRD-PARTY-NOTICES.md) — bundled third-party components and licenses.

## License

PrismShade for Windows is licensed under the GNU General Public License v3.0. See [LICENSE](LICENSE) and [THIRD-PARTY-NOTICES.md](THIRD-PARTY-NOTICES.md).
