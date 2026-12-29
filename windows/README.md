# Windows native modules

This folder contains the C++17 code that builds the Windows kit. The launcher lives in
`../launcher/`; the engine subproject lives in `engine/` and can be built standalone.

## Targets and outputs

| CMake target | Output | Source |
| --- | --- | --- |
| `injector` | `injector.exe` | `controller/MSWindowsController.cpp` — session controller and control pipe |
| `prismshade-injector` | `prismshade-injector.exe` | `loaders/` — depth host / loader CLI (`mapdisguised`, `patchom`, `start`, `stop`, `dump`) |
| `overlay` | `overlay.exe` (or `eurotrucks2.exe` with the NVIDIA name option) | `overlay/` — overlay host and render pipeline |
| `PrismShadeDepthStub` | `graphics_cache.dll` + `PrismShadeDepthStub.dll` | `stub/` + `proxy/MSSkyCluster.cpp` — mapped client stub |
| `PrismShadeProducer` | `PrismShadeProducer.dll` | `proxy/` — static-CRT producer image |
| `PrismShadeDxgiProxy` | `dxgi.dll` + `PrismShadeEngine.dll` | `proxy/` — engine/menu host |
| `PrismShadeAddon` | `PrismShade.addon` | `addon/` — in-game menu |
| `PrismShadeRuntime` | `PrismShadeRuntime.dll` | `runtime/` — runtime startup exports for the loader path |
| `prismshade-depth`, `prismshade-depth-host` | diagnostic depth tools | `loaders/`, `tests/` |
| `prismshade-render` | `prismshade-render.exe` | `render/` — offline renderer |
| `PrismShadeLoaderControl`, `PrismShadeLoaderReject` | loader test fixtures | `tests/MSLoaderControlRuntime.cpp` |
| `prismfx` and tests | static library + test executables | `engine/` |

All Release kit binaries are staged into `out/windows-x64/artifacts/` by the build.

## Source map

- `stub/` — the mapped client stub (`MSDepthStub.cpp`), its HLSL helpers and precompiled
  shader byte arrays.
- `bridge/` — `MSBridgeLayout.h` bridge-page contract, colour/depth ring publishers and
  legacy helpers.
- `loaders/` — manual mapper (`MSManualMap`), direct NT syscall resolver (`MSNtSyscall`),
  standard loader path (`MSLoaderInject`, `MSWindowsInjector`) and preflight checks.
- `controller/` — controller process, control pipe and session lifecycle.
- `overlay/` — overlay window, feed, renderer, D3D12 interop presenter, DLSS/FSR backends,
  motion vectors, DXR ray tracing, weather system, recorder and capture fallbacks.
- `engine/` — Direct3D 11 FX compiler/runtime (`prismfx`). See [engine/README.md](engine/README.md).
- `addon/` — menus, widgets, preferences and the compatibility layer used by the engine.
- `proxy/` — DXGI proxy engine host, producer entry and depth/effects glue.
- `render/` — offline renderer and offline frame interpolation.
- `transport/` — PSWF frame metadata and PSDP depth packet codecs, recording helpers.
- `platform/` — Win32 helpers, process log, log format helpers and generated host config.
- `external/` — external depth/raster readers and scene helpers.
- `driver/` — kernel memory provider scaffold (not built by default; requires WDK).
- `assets/` — engine config, starter effects, fonts, icons and licenses copied into kits.
- `tests/` — CTest executables and Python packaging/source coverage checks.

## Building

Use the repository entrypoint from the root:

```powershell
./tools/msdev.ps1 windows verify
./tools/msdev.ps1 windows launcher
```

Or configure CMake directly:

```powershell
cmake -S windows -B out/windows-x64 -DBUILD_TESTING=ON -DPRISMSHADE_ALLOW_PIPE_PUBLISHER=OFF
cmake --build out/windows-x64 --config Release --parallel
ctest --test-dir out/windows-x64 -C Release --output-on-failure -LE gpu
```

See [../docs/BUILD.md](../docs/BUILD.md) for the complete build and packaging guide and
[TESTING.md](TESTING.md) for test and diagnostic details.
