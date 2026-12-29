# PrismShade Windows kit and testing

This file describes the runnable kit produced by `./tools/msdev.ps1 windows launcher` and
`./tools/msdev.ps1 windows package`, and the test controls for the native build. For build
prerequisites and commands see [../docs/BUILD.md](../docs/BUILD.md).

## Running a kit

The supported way to run PrismShade is the launcher (`PrismShade.exe` in
`out/launcher-kit/` or the single-file `out/PrismShade.exe`). It starts the depth
supervisor, starts the controller, and then the renderer opens automatically once the
client is ready. Press **Start** in the launcher and join a Roblox experience.

### Manual kit controls

Each kit folder contains the controller, the overlay and the test scripts. Start it by
hand only for troubleshooting:

1. Start `injector.exe` and keep its live console open. **Keep its live console open.**
   It prints the log folder and watches for the Roblox client.
2. Start Roblox and wait for a ready session.
3. Open `overlay.exe` from the same folder. The renderer opens automatically on the
   prepared session; opening it again activates the existing overlay.
4. To stop, close the overlay, leave the experience and close the controller console.

If Roblox quits unexpectedly, run `observe-roblox.cmd` for a capture-free baseline. It runs
`injector.exe --observe` without loading anything and logs target exit codes and setup
stages. Use `test-manual.cmd` to run the synthetic depth-host manual control against a
throw-away process; `test-loader.cmd` exercises the standard loader control. Both keep
their logs in the kit `logs/` folder.

The NVIDIA-named kit uses `eurotrucks2.exe` instead of `overlay.exe`. Do not mix the two
kits or rename files; the kit's `windows-kit.json` and the launcher both read the overlay
name from the build.

## Kit contents

A complete kit contains:

- `PrismShade.exe` (loose kit), `injector.exe`, `overlay.exe` (or `eurotrucks2.exe`),
  `prismshade-injector.exe`, `prismshade-depth.exe`, `prismshade-depth-host.exe`,
  `prismshade-render.exe`.
- `dxgi.dll`, `PrismShadeEngine.dll`, `PrismShadeProducer.dll`, `PrismShade.addon`,
  `PrismShadeRuntime.dll`.
- `graphics_cache.dll` and `PrismShadeDepthStub.dll` — the mapped client stub image.
- `PrismShadeLoaderControl.dll`, `PrismShadeLoaderReject.dll` — loader test fixtures.
- `PrismShadeEngine.ini`, `PrismShadePreset.ini`, `prismshade-shaders/`, `fonts/`,
  `licenses/`, `prismshade.ico`.
- `WebView2Loader.dll`, `vcruntime140.dll`, `vcruntime140_1.dll`, `msvcp140.dll`,
  `msvcp140_1.dll`, `msvcp140_2.dll`.
- `LICENSE`, `THIRD-PARTY-NOTICES.md`, `windows-kit.json`, and the test scripts.

Optional DLSS/FSR runtime DLLs belong in `prismshade-framegen/` inside the kit or under
`%LOCALAPPDATA%\PrismShade\prismshade-framegen\`; see
[../prismshade-framegen/README.md](../prismshade-framegen/README.md).

## Logs and diagnostics

- Kit logs: `<kit>\logs\overlay-<timestamp>.log`, `<kit>\logs\depth-<pid>.log`,
  `<kit>\logs\injector-<timestamp>.log`.
- Depth handoff: `%TEMP%\prismshade-bridge-<pid>.txt` holds the bridge page base/size and
  swapchain address used by the overlay and diagnostics.
- PrismShade profiles and presets: `%LOCALAPPDATA%\PrismShade\` (`kit`, `presets`,
  `user-effects`, `Settings.json`, `PrismShade.ini`).
- The launcher's **Diagnostics** page tails the newest overlay and controller logs and
  explains common failure lines.
- `tools/diag/pair-align.exe` reads the bridge pair for live colour/depth alignment checks;
  see [../tools/diag/README.md](../tools/diag/README.md).

## Tests in the native build

```powershell
ctest --test-dir out/windows-x64 -C Release --output-on-failure
ctest --test-dir out/windows-x64 -C Release --output-on-failure -LE gpu
```

- The `-LE gpu` filter skips entries marked `gpu` (stub self-test, overlay manual path,
  interop bridge, frame generation backend, weather system, motion vectors, render paths,
  and window capture control). Run them on a machine with a D3D11 GPU.
- Loader/depth-host control entries (`prismshade_windows_gpu_control`,
  `automatic_control`, `observation_control`, `manual_control`, `capture_preflight_control`,
  `loader_control`, `restricted_loader_control`, `window_capture_control`) launch the
  elevated controller and return Win32 error 740 (elevation required) from a standard
  user shell. Run them from an elevated PowerShell; `tools/msdev.ps1` skips them
  automatically when not elevated.
- `prismshade_stub_self` validates the mapped stub against a synthetic D3D11 swapchain.
- `prismshade_overlay_manual` offscreen-tests paired colour/depth import, the engine
  post-FX chain, idle reuse and stale-frame handling.
- `prismshade_interop_bridge`, `prismshade_framegen_backend`, `prismshade_motion_vectors`,
  `prismshade_hardware_raytracing`, `prismshade_underui_raytracing`,
  `prismshade_weather_system` and `prismshade_render_paths` cover their respective
  overlay subsystems.
- `prismshade_bridge_layout` checks the bridge page offsets against their neighbours.
- `prismshade_loader_bounds` drives malformed PE images through the manual-map routes and
  round-trips `offsets.json`.
- `prismshade_windows_package` and `prismshade_windows_source_coverage` run the Python
  packaging and repository coverage checks.

## Repository and distribution checks

```powershell
py -3 tools/verify_repository.py --root .
py -3 tools/test_distribution.py
py -3 tools/verify_distribution.py out/launcher-kit
```

`tools/msdev.ps1 windows launcher` stages the kit, writes `out/kit-manifest.json`, and
runs `verify_distribution.py` against `out/launcher-kit`. The verifier checks required
files, AMD64 PE headers, hashes and optional archive contents.

## Known environment requirements

- Attaching to Roblox requires an elevated launcher/depth host and the standard 64-bit
  `RobloxPlayerBeta.exe` client. Renamed clients are recognized only when
  `RobloxPlayerBeta.dll` sits beside the executable.
- DLSS/FSR modes and hardware ray tracing require a compatible GPU and the optional
  vendor runtime DLLs. Without them the overlay falls back to standard screen-space
  effects.
- NVENC recording requires a supported NVIDIA GPU; the offline renderer works on any
  D3D11 adapter.
