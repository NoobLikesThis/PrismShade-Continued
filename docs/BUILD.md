# Building from source

## Prerequisites

- **Windows 10/11 x64**.
- **Visual Studio 2022 or newer** with the *Desktop development with C++* workload and a
  Windows 10/11 SDK (MSVC 19.4x+). MinGW-w64 x64 can be used for the native CMake targets
  via `windows/cmake/mingw-x64.cmake`.
- **CMake 3.28+**, **Git**, **Python 3.9+** (`py -3` or `python` on PATH).
- For the launcher: **Node.js 20+** with npm and **Rust 1.88+** (`cargo`), plus the
  Microsoft Edge WebView2 runtime (present on current Windows 10/11).
- **Add `msdev.ps1` uses the newest Visual Studio generator CMake knows about** when it
  configures a fresh build folder.

## One-command workflow

From the repository root in PowerShell:

```powershell
# Configure, build Release, run CTest, verify repository and distribution tests
./tools/msdev.ps1 windows verify

# Build only the native targets
./tools/msdev.ps1 windows build

# Run the native tests against the existing build
./tools/msdev.ps1 windows test

# Build the runnable test kit ZIP under out/
./tools/msdev.ps1 windows package

# Build the complete loose kit, single-file launcher and Tauri installer
./tools/msdev.ps1 windows launcher
```

`-Nvidia` builds the NVIDIA-named overlay variant (`eurotrucks2.exe`) into separate
`out/windows-x64-nvidia` build outputs.

### `launcher` outputs

`./tools/msdev.ps1 windows launcher` builds the CMake targets, runs the tests, stages the
full kit, builds the Tauri launcher, and verifies the resulting kit with
`tools/verify_distribution.py`:

| Output | Description |
| --- | --- |
| `out/launcher-kit/` | Complete loose kit with `PrismShade.exe` beside the kit files; run it directly with no install. |
| `out/PrismShade.exe` | Single self-contained launcher with the kit embedded in a plain `.pskit` PE section. On first run it extracts to `%LOCALAPPDATA%\PrismShade\kit`. |
| `out/kit-manifest.json` | SHA-256 manifest produced by the distribution verifier for the loose kit. |
| `out/launcher/target/release/bundle/nsis/` | Tauri NSIS installer for the launcher application (`PrismShade_<version>_x64-setup.exe`). The installer installs the launcher app; use the single-file `out/PrismShade.exe` or the loose `out/launcher-kit/` for a kit-carrying build. |

The single-file launcher can be tested without opening a window:

```powershell
./out/PrismShade.exe --extract-kit out\extracted-kit
```

### `package` output

`./tools/msdev.ps1 windows package` runs `tools/package_windows.py` and stages a runnable
test kit under `out/windows-test/` (or `out/windows-nvidia-test/`), then archives it as
`out/PrismShade-Windows-Test-x64.zip` (or `out/PrismShade-Windows-NVIDIA-Test-x64.zip`) with
a `.sha256` file. The kit includes the engine config, starter effects, fonts, licenses and
test scripts; it does not include the launcher.

## Direct CMake build

```powershell
cmake -S windows -B out/windows-x64 -G "Visual Studio 18 2026" -A x64 `
   -DBUILD_TESTING=ON -DPRISMSHADE_ALLOW_PIPE_PUBLISHER=OFF
cmake --build out/windows-x64 --config Release --parallel
ctest --test-dir out/windows-x64 -C Release --output-on-failure
py -3 tools/verify_repository.py --root .
py -3 tools/test_distribution.py
```

Omit `-G`/`-A` to use the default generator, or use `Visual Studio 17 2022` for VS 2022.
Useful options:

- `-DPRISMSHADE_WINDOWS_OVERLAY_NAME=overlay.exe|eurotrucks2.exe` selects the overlay file
  name (default `overlay.exe`).
- `-DPRISMSHADE_ALLOW_PIPE_PUBLISHER=OFF` matches the shipped configuration.
- `-DPRISMSHADE_BUILD_ID=<id>` writes a build identifier into process logs.

The engine also configures standalone:

```powershell
cmake -S windows/engine -B out/engine-build -DBUILD_TESTING=ON
cmake --build out/engine-build --config Release --parallel
ctest --test-dir out/engine-build -C Release --output-on-failure
```

## Tests

- `ctest --test-dir out/windows-x64 -C Release --output-on-failure -LE gpu` skips tests
  that need a graphics device.
- `./tools/msdev.ps1` automatically skips the eight elevation-only
  `prismshade_windows_*_control` entries when not run from an administrator shell; run
  from an elevated PowerShell to include them.
- GPU-labelled entries include the stub self-test, overlay manual path, interop bridge,
  frame-generation backend, weather, motion vectors and render paths. They pass on a
  Windows machine with a D3D11-capable GPU.
- `py -3 tools/verify_repository.py --root .` checks CMake coverage, Markdown links,
  script modes, tracked outputs and final newlines.
- `py -3 tools/test_distribution.py` runs the distribution verifier regression tests.

## Launcher development

```powershell
cd launcher
npm install
npm run typecheck
npm test
npm run dev          # browser preview with mocked commands at http://localhost:1422
npm run tauri dev    # real Tauri window (needs Rust and WebView2)
cd src-tauri
cargo test
```

The Tauri build output goes to `out/launcher/target/` because
`launcher/src-tauri/.cargo/config.toml` sets the cargo target directory. The
`beforeBuildCommand` compiles the React frontend into `out/launcher/dist`.

## Cross-build from macOS/Linux

With MinGW-w64, Rust `x86_64-pc-windows-gnu`, Node.js, `7z` and `zip` installed,
`tools/build-zip.sh` cross-compiles the native targets and launcher and produces
`out/PrismShade-Windows-x64.zip` (validated with `tools/verify_distribution.py` when the
cross-compiled kit contains all required files). The script expects the same generated
artifacts and assets as the Windows build; native Windows testing is still required.

## Verification scripts

| Script | Purpose |
| --- | --- |
| `tools/msdev.ps1` | Configure/build/test/package/launcher entrypoint. |
| `tools/verify_repository.py` | Repository consistency gate (links, CMake units, script modes, text endings). |
| `tools/test_distribution.py` | Regression suite for `tools/verify_distribution.py`. |
| `tools/verify_distribution.py` | Validates an assembled kit (required files, PE headers, hashes, archive, manifest). |
| `tools/package_windows.py` | Builds the test-kit ZIP with assets and scripts. |
| `tools/embed_payload.py` | Adds a zip as a `.pskit` PE section to the launcher executable. |
| `tools/test_capture_dispatch.py` | MinGW capture dispatch ABI regression check. |

## Clean rebuild

Delete `out/` (build outputs, launcher target and staged kits) and rerun the commands above.
The repository tracks no build products, binaries, keys, logs or `node_modules`.
