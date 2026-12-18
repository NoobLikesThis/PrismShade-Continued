# PrismShade for Windows

PrismShade puts FX color effects and the PrismShade menu over Roblox on Windows without
modifying the game. Roblox frames are captured from the client window, processed by
PrismShade's own Direct3D 11 effect engine inside the overlay process, and presented in a
click-through overlay window. Nothing is loaded into Roblox on the supported path.

This repository is the Windows port. The macOS renderer, shared parameter ABI and launcher
live in their own repositories; this tree carries the platform host, runtime, overlay,
menu and their tests.

## Status

- Window capture of a live Roblox session, own-engine effect output and the click-through
  overlay are working; switching effects off and on changes the visible image.
- The PrismShade menu (`PrismShade.addon`) draws the macOS simple view as its own window,
  with settings, presets and the effect list, hosted by the own engine.
- Depth works on the window-capture path: an external host reads the scene from
  outside Roblox and streams synthesised depth on `\\.\pipe\PrismShadeDepth-<pid>`.
- The in-process hook path and its standard loader exist for clients that accept loading.
  The official Roblox client rejects remote-thread delivery with `STATUS_INVALID_THREAD`,
  so the window-capture path is the one used for Roblox.
- NVIDIA Game Filter recognition is experimental and still a live tester gate.

See [windows/README.md](windows/README.md) for the full record and
[windows/TESTING.md](windows/TESTING.md) for setup and failure instructions.

## Repository layout

| Path | Contents |
| --- | --- |
| `windows/overlay/` | Overlay host, window capture, frame pacing and the setup preview |
| `windows/addon/` | `PrismShade.addon`, the menu and host compatibility layer |
| `windows/runtime/` | `PrismShadeRuntime.dll`, the in-process D3D11 observer |
| `windows/bridge/` | Color and depth capture inside the runtime |
| `windows/transport/` | Frame metadata, pipes and the shared color contract |
| `windows/controller/` | Capture watcher, control pipe and per-account startup |
| `windows/loaders/` | Runtime delivery and loader preflight |
| `windows/tests/` | Portable codec tests and native Windows GPU controls |
| `windows/platform/` | Win32, logging, console and host support |
| `tools/` | `msdev.ps1` entrypoint, packager and repository checks |
| `docs/adr/` | Architecture decision records for the Windows port |
| `windows/engine/` | Own Direct3D 11 effect compiler and runtime |
| `third_party/` | Vendored MinHook, FX parser and ImGui headers |

## Build and verify

On Windows 10/11 x64 with Git, Python 3.9+, CMake 3.28+ and Visual Studio 2022 C++:

```powershell
./tools/msdev.ps1 windows verify
./tools/msdev.ps1 windows package
```

Verification builds with `/W4 /WX`, runs the CTest suite (including the synthetic GPU
controls) and then checks repository consistency. Binaries land in
`out/windows-x64/artifacts/`; the packaged kit is
`out/PrismShade-Windows-Test-x64.zip`.

The portable checks also run on macOS or Linux:

```bash
python3 tools/verify_repository.py
cmake -S windows -B out/host -DBUILD_TESTING=ON
cmake --build out/host --parallel
ctest --test-dir out/host --output-on-failure
```

Cross-compiling the native targets with MinGW-w64 is documented in
[windows/README.md](windows/README.md).

## Documentation

- [windows/README.md](windows/README.md) - architecture, status and build details
- [windows/TESTING.md](windows/TESTING.md) - install, run and diagnostics
- [docs/README.md](docs/README.md) - architecture decision records
- [docs/REFERENCES.md](docs/REFERENCES.md) - external sources the code relies on

## License

PrismShade is proprietary software; see [LICENSE](LICENSE). Bundled third-party components
keep their own licenses under `third_party/`. The packaged kit and installer ship the
project license and third-party notices under `licenses/` (source:
`windows/assets/licenses/`). Community shader packs are installed separately and are not
redistributed with the installer.
