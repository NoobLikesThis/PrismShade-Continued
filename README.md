# PrismShade for Windows

PrismShade puts FX color effects and the PrismShade menu over Roblox on Windows using its
own Direct3D 11 effect engine and its own menu host; no ReShade runtime is installed or
required. The launcher (`PrismShade.exe`) extracts and manages the kit, the mapped client
stub (`graphics_cache.dll`, target `PrismShadeDepthStub`) publishes client colour and
paired depth into shared rings through the bridge page, and the overlay imports that pair
and presents the processed frame in a click-through window.

The current architecture at commit `060cb4e` (2026-12-20) is in
[docs/ARCHITECTURE-2026-12-19-new-engine.md](docs/ARCHITECTURE-2026-12-19-new-engine.md).

## Status

- Client colour and paired depth are published by the stub mapped into Roblox by
  `prismshade-injector.exe mapdisguised` + `patchom` (run by the launcher's depth
  supervisor); window capture remains only a fallback colour source.
- The own DXGI proxy/engine module (`PrismShadeEngine.dll`, also shipped as kit
  `dxgi.dll`) runs the Direct3D 11 FX engine in the overlay process. `PrismShade.addon`
  is loaded by that module as the in-overlay menu; no PrismShade installation is needed.
- Frame generation runs through the D3D12 interop presenter (`MSInteropPresenter`) with
  NVIDIA DLSS-G (Streamline) and AMD FidelityFX FSR 3.1 backends (up to 3× generation)
  plus DLAA/DLSS/FSR upscaling and DXR 1.1 hardware ray tracing (`MSRayTracing`) for
  world-cached reflections and GI/AO. The legacy manual D3D11 post-FX 50/50 cross-fade
  remains as the non-interop fallback.
- Pairing: live measurement at `2d1deb0` found colour/depth offset; `3fe34be` adds
  rotating-wrapper parked-depth pairing (`pair=delayed`, guarded). No live `pair-align`
  measurement after `3fe34be` is recorded here.
- Under-UI: the stub can grade the 3D scene before Roblox draws its UI, through a
  cross-process scene service on the bridge page (overlay heartbeat 500 ms, ack decays
  after 3 misses). Steady effects reproject with the measured camera; Real Distances keeps
  raw depth for MXAO and Zeal_RimLight; MSAA depth is combined to single-sample on purpose.
- Not loaded beside `RobloxPlayerBeta.exe` on the supported launcher path: the launcher
  does not copy `dxgi.dll` or `PrismShade.addon` into the Roblox version folder. The
  `client/` folder in this repository is an older prebuilt direct-client payload retained
  for engine/proxy tests and history; see the engine README's host-integration section.

See [windows/README.md](windows/README.md) for the historical record (marked with a
current-version banner) and [windows/TESTING.md](windows/TESTING.md) for setup and
diagnostics.

## Repository layout

| Path | Contents |
| --- | --- |
| `windows/overlay/` | Overlay host, client colour/depth import, frame generation, capture fallback, frame pacing |
| `windows/addon/` | `PrismShade.addon`, the menu and `windows/addon/MSCompat.*` compatibility layer |
| `windows/engine/` | Own Direct3D 11 effect compiler and runtime (`prismfx`) |
| `windows/stub/` | Client stub (`MSDepthStub.cpp`), bridge/hook producer and MSAA depth resolve |
| `windows/proxy/` | DXGI proxy, engine module host (`MSProxyEffects.cpp`), engine/test exports |
| `windows/bridge/` | Bridge page layout (`MSBridgeLayout.h`) and older publisher/diagnostic sources |
| `windows/transport/` | Frame metadata, packets and pipe helpers |
| `windows/loaders/` / `windows/external/` | Mapping/patch/unmap commands, offsets dump, legacy external depth route |
| `windows/controller/` | Watcher, control pipe, session launch |
| `windows/runtime/` | Legacy `PrismShadeRuntime.dll` in-process observer (not the current launcher path) |
| `windows/tests/` | Portable tests and native Windows GPU controls |
| `windows/platform/` / `windows/hardening/` | Win32 support, logging, spoof/integrity helpers |
| `tools/` | `msdev.ps1`, `build-spoofed.ps1`, packaging, verification and diagnostics |
| `docs/` | Current architecture, `re/` notes, ADRs and references |
| `third_party/` | Vendored MinHook, ReShade FX front end (`reshadefx`), ImGui, stb |

## Build and verify

On Windows 10/11 x64 with Git, Python and CMake 3.28+ plus Visual Studio C++:

```powershell
./tools/msdev.ps1 windows verify
./tools/msdev.ps1 windows package
./tools/build-spoofed.ps1
```

`tools/msdev.ps1` prefers the `py -3` launcher and picks the newest Visual Studio
generator CMake knows (or the generator an existing cache already chose). To pin one, use
the equivalent direct commands:

```powershell
cmake -S windows -B out/windows-x64 -G "Visual Studio 18 2026" -A x64 -DBUILD_TESTING=ON
cmake --build out/windows-x64 --config Release --parallel
ctest --test-dir out/windows-x64 -C Release --output-on-failure
py -3 tools/verify_repository.py --root .
```

The MSVC Windows CTest set currently has 50 entries (45 from `windows/CMakeLists.txt`
excluding the MinGW-only capture-dispatch test, plus 5 engine tests including
`fx_raytracing`) with `BUILD_TESTING=ON` and `PRISMSHADE_ALLOW_PIPE_PUBLISHER=OFF` (43
pass in a non-elevated shell; 7 `windows_*_control` tests require an elevated shell and
return Win32 error 740 when run unelevated). Old 21/22/39/44/49 counts in historical docs are
stale. The engine README is
[windows/engine/README.md](windows/engine/README.md). Binaries land in
`out/windows-x64/artifacts/`; the test kit is `out/PrismShade-Windows-Test-x64.zip`; the
current single-file give-out is built by `tools/build-spoofed.ps1` into `out/spoofed/`.

`verify_repository.py` is green on tracked files with named warnings. CI
(`.github/workflows/ci.yml`) runs the same shape: configure with `BUILD_TESTING=ON` and
the pipe publisher OFF, a Release build, `ctest -LE gpu`, then `verify_repository.py`.

Known release blocker: key material is still tracked (`build-signing.pfx`,
`tools/harden/keys/runtime.key`, `dist/harden/runtime.key`). It must be rotated and
removed from the index before a release; the verifier warns about it rather than failing.
Signing uses a certificate thumbprint from the user's store, never a PFX export.

## Documentation

- [docs/BUG_AUDIT.md](docs/BUG_AUDIT.md) -
  master bug audit, confirmed defects, root causes, fixes, regression tests, and verification
- [docs/PERFORMANCE_AUDIT.md](docs/PERFORMANCE_AUDIT.md) -
  complete performance engineering audit, optimizations, benchmarks, and validation
- [docs/ARCHITECTURE-2026-12-19-new-engine.md](docs/ARCHITECTURE-2026-12-19-new-engine.md) -
  current end-to-end architecture, pairing, frame generation, engine, menu, offsets and build
- [windows/TESTING.md](windows/TESTING.md) - setup, diagnostics and tester controls
- [windows/README.md](windows/README.md) - historical 2026-10 window-capture record
- [docs/README.md](docs/README.md) - documentation index and architecture decision records
- [docs/REFERENCES.md](docs/REFERENCES.md) - external sources the code relies on

## License

PrismShade is proprietary software; see [LICENSE](LICENSE). Bundled third-party components
keep their own licenses under `third_party/`. The packaged kit and installer ship the
project license and third-party notices under `licenses/` (source:
`windows/assets/licenses/`). Community shader packs are installed separately and are not
redistributed with the installer.
