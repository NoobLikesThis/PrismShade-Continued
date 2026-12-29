# Architecture

PrismShade for Windows is a native Direct3D 11 post-processing engine, a mapped client
stub, and a Tauri 2 desktop launcher. Nothing is installed into the Roblox installation:
the launcher starts a kit, the kit maps a small stub into the running x64 client, and the
overlay hosts the effect engine and menu in its own process.

## Component map

| Component | Source | Built artifact | Responsibility |
| --- | --- | --- | --- |
| Launcher | `launcher/` (Rust Tauri 2 + React/TypeScript) | `PrismShade.exe` | Kit selection/extraction, session start, Roblox launch, effects library, captures, diagnostics, optional DLSS 5 setup |
| Controller | `windows/controller/MSWindowsController.cpp` | `injector.exe` | Tracks the Roblox client, owns the control pipe, starts the overlay and stops the session |
| Depth host / injector | `windows/loaders/MSWindowsInjector.cpp` | `prismshade-injector.exe` | Runs `mapdisguised` + `patchom` against the client, manages the bridge page and handoff records |
| Client stub | `windows/stub/MSDepthStub.cpp` + `windows/bridge/MSBridgeLayout.h` | `graphics_cache.dll` / `PrismShadeDepthStub.dll` | Hooks the client D3D11 context and Present, publishes paired colour/depth rings, performs Under-UI scene service |
| Bridge helpers | `windows/bridge/` | static libraries | Bridge page layout, colour/depth publishers, ring protocol helpers |
| Overlay host | `windows/overlay/MSWindowsOverlay.cpp`, `MSOverlayRender.*`, `MSOverlayFeed.*`, `MSInteropPresenter.*` | `overlay.exe` | Imports the client colour/depth pair, drives the effect engine, composites Under-UI/Over-UI frames, hosts DLSS/FSR, DXR, weather, recorder and menu |
| Effect engine | `windows/engine/` | `prismfx` static library | Compiles `.fx` effects through reshadefx + D3DCompile, reflects uniforms/passes, applies presets, depth semantics, Steady effects, LUTs and Real Distances |
| Proxy / engine module | `windows/proxy/` | `dxgi.dll`, `PrismShadeEngine.dll`, `PrismShadeProducer.dll` | Loads the engine and menu into the overlay process; producer image carries the static-CRT client hook path |
| In-game menu | `windows/addon/` | `PrismShade.addon` | Dear ImGui menu, presets, effect widgets, key chords and preferences |
| Offline renderer | `windows/render/` | `prismshade-render.exe` | Re-renders captured takes at a chosen resolution and applies offline interpolated frame generation |
| Diagnostics / controls | `windows/loaders/`, `windows/controller/`, `windows/tests/` | `prismshade-depth.exe`, `prismshade-depth-host.exe`, `PrismShadeLoaderControl.dll`, `PrismShadeLoaderReject.dll` | Synthetic and live control paths used by CTest |
| Platform helpers | `windows/platform/`, `windows/transport/`, `windows/external/`, `windows/driver/` | static libraries / optional driver scaffold | Win32 utilities, log format helpers, legacy frame/depth transport, external depth/raster helpers, kernel memory provider scaffold |

## Runtime flow

1. **Launcher starts the session.** `PrismShade.exe` finds its kit: an embedded `.pskit`
   payload extracted to `%LOCALAPPDATA%\PrismShade\kit`, a kit beside the executable, or a
   folder chosen in the launcher. It elevates through the standard Windows prompt when
   needed, then starts the depth supervisor and the controller.
2. **Stub mapping.** The depth host runs `prismshade-injector.exe mapdisguised <pid>
   graphics_cache.dll` followed by `patchom` to seed the Present/D3D11 hooks inside the
   running client. The mapper resolves NT syscalls from the on-disk `ntdll.dll`, validates
   the PE image bounds, installs TLS and keeps its handoff record private to the current
   user.
3. **Bridge page and rings.** The stub writes into a host-allocated 1 MiB bridge page
   (`MSBridgeLayout.h`). It publishes an 8-slot ring of keyed-mutex shared colour textures
   paired with shared depth textures, the scene viewport rect, the measured camera, the
   Under-UI request/ack handshake and frame-generation request flags. The overlay and
   `tools/diag/pair-align` read the bridge through `%TEMP%\prismshade-bridge-<pid>.txt`.
4. **Under-UI grading.** In the default Under-UI mode, the stub records the pre-UI composite
   and scene depth at the D3D11 pass boundary. The overlay's scene worker grades that pair
   with the engine before Roblox draws its UI, and the stub copies the cached graded image
   back. Roblox HUD and text remain ungraded. The Over-UI switch uses the full-frame path.
5. **Overlay rendering.** The overlay imports colour/depth, opens them on its own D3D11
   device, and draws either the raw passthrough or the engine's post-FX chain. Optional
   Over-UI upscaling and frame generation run through the D3D12 interop presenter when
   Streamline/FidelityFX runtimes are available; Under-UI upscaling runs before the UI pass
   and copies its result back into the scene colour target.
6. **Menu and captures.** `PrismShade.addon` draws the in-game menu over the overlay window.
   `MSRecorder` encodes H.264 with NVENC and writes full-resolution depth sidecars; the
   `Captures` page runs `prismshade-render.exe` to re-render a take, optionally with offline
   2x–4x frame interpolation.
7. **Shutdown.** Closing the launcher stops the controller, supervisor and overlay through
   the control pipe and job objects. A kit folder extracted from the payload stays under
   `%LOCALAPPDATA%\PrismShade\kit` for the next start unless the user removes it.

## Kit layout

`./tools/msdev.ps1 windows launcher` produces a complete loose kit in `out/launcher-kit/`
and a self-contained single-file `out/PrismShade.exe` whose `.pskit` section carries the
same kit zipped.

Required kit files:

- `PrismShade.exe` — launcher (loose kit only; embedded payloads use the outer exe).
- `injector.exe` — session controller.
- `overlay.exe` (or `eurotrucks2.exe` in the NVIDIA-named build) — overlay host.
- `prismshade-injector.exe`, `prismshade-depth.exe`, `prismshade-depth-host.exe`,
  `prismshade-render.exe`.
- `graphics_cache.dll`, `PrismShadeDepthStub.dll` — the client stub and its alias.
- `dxgi.dll`, `PrismShadeEngine.dll`, `PrismShadeProducer.dll`, `PrismShade.addon`,
  `PrismShadeRuntime.dll`.
- `PrismShadeLoaderControl.dll`, `PrismShadeLoaderReject.dll` — loader test controls.
- `PrismShadeEngine.ini`, `PrismShadePreset.ini`, `prismshade-shaders/Shaders/`,
  `fonts/`, `licenses/`, `prismshade.ico`.
- `WebView2Loader.dll` and the VC++ runtime DLLs (`vcruntime140*.dll`, `msvcp140*.dll`).
- `LICENSE`, `THIRD-PARTY-NOTICES.md`, `windows-kit.json`.

Optional vendor runtimes for DLSS/FSR live in `prismshade-framegen/` inside the kit or under
`%LOCALAPPDATA%\PrismShade\prismshade-framegen\`; see
[prismshade-framegen/README.md](../prismshade-framegen/README.md).

## Build and packaging

The build system is CMake (MSVC recommended, MinGW cross-build supported) for the C++
targets, Cargo + npm for the Tauri launcher, and Python scripts for verification and
packaging. See [BUILD.md](BUILD.md) for every command and output path.

## Effect engine notes

- The engine compiles ReShade-style `.fx` files in memory; it does not load or require an
  installed ReShade.
- Community effects are downloaded by the launcher into
  `%LOCALAPPDATA%\PrismShade\user-effects` and are never bundled in the repository.
- Built-in compatibility patches (`windows/engine/patches/`) are applied in memory at
  compile time; original downloaded files are not edited.
- Optional hardware ray tracing uses Direct3D 12 and SM 6.5 `RayQuery` kernels compiled
  into `MSRayTracingDxil.h`; unsupported GPUs fall back to standard screen-space effects.

## Design boundaries

- The client stub is deliberately small and self-contained: static CRT, no runtime
  dependency inside the client, no extra threads created in the target.
- The engine and menu live in the overlay process, not in Roblox.
- Optional upscaling/frame-generation/vendor DLLs are never downloaded or redistributed by
  the repository build.
- The repository contains no signing keys, encrypted payload containers or anti-tamper
  layers; the payload section is a plain zip.
