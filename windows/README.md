# PrismShade Windows

> **Historical record (2026-10, window-capture / ReShade-hosted port).** This file is kept
> for history and does not describe the current build. For the current architecture at
> `060cb4e` (2026-12-20) see
> [docs/ARCHITECTURE-2026-12-19-new-engine.md](../docs/ARCHITECTURE-2026-12-19-new-engine.md).
>
> Current in one paragraph: the launcher (`PrismShade.exe`) extracts the kit and arms the
> mapped client stub (`graphics_cache.dll`, target `PrismShadeDepthStub`) through
> `prismshade-injector.exe mapdisguised` + `patchom`. The stub publishes client colour and
> paired depth into shared rings through the bridge page. The overlay hosts the own D3D11
> engine (`PrismShadeEngine.dll` / the kit's `dxgi.dll`) and `PrismShade.addon`; no ReShade
> runtime or installed PrismShade is used. Window capture remains only a fallback colour
> source. Statements below such as "nothing is loaded into Roblox", "capture is window
> capture only", "depth effects cannot work", "PrismShade must be installed", and "the
> subsystem state is pending" are historical. Build commands remain useful; the CTest set
> is defined by `windows/CMakeLists.txt` and `windows/engine/CMakeLists.txt` rather than
> the old counts below.

The current single-EXE delivery prepares its kit automatically and opens the launcher.
See [single-EXE delivery](bootstrap/README.md) and
[the architecture](../docs/ARCHITECTURE-2026-12-19-new-engine.md) for the current packaging
and runtime path.

Status at the time of this historical record (2026-10-13): `overlay.exe` captured the
Roblox window from outside its process, an installed PrismShade ran effects on those
frames, and `PrismShade.addon` drew the menu. That was the window-capture/ReShade path,
not the current own-engine and paired client colour/depth path.

The kit is x64 cross-compiled and, since 2026-10-12, built and verified with MSVC on
Windows 11 against its own synthetic host. PrismShade 6.8.0 loaded `PrismShade.addon` into the
kit's `overlay.exe` on 2026-10-13. On 2026-10-13 a capture attempt against the stock client (the official
`RobloxPlayerBeta.exe`, PID 98596, started without a bootstrapper) ended as the 2026-10-08
tester run did: the remote
library thread finished with `0xC000071C` (`STATUS_INVALID_THREAD`), no runtime module was
observed afterwards, every module snapshot needed zero retries, and Roblox stayed open.
Roblox's process rejects remote-thread delivery; the hook-based capture path does not reach
it, and no alternative loader is added. The owner accepted
[ADR 0038](../docs/adr/0038-windows-color-comes-from-window-capture.md) the same day:
Roblox sessions now capture the client's window from outside its process, with no depth.
That path ran against the official client the same evening: `CAPTURE started` with the
cursor excluded and the border declined, a 1920x1080 frame with the 1920x1057 client area
cut out, the overlay at the client bounds, and the controller at Rendering. The overlay
also hid and showed repeatedly as the foreground changed. The log named the cause on the
next run: `SearchHost.exe`, the Windows 11 search host, which stays prelaunched as a cloaked
`Windows.UI.Core.CoreWindow` and takes the foreground without ever appearing, twice while
the menu was open for editing. The overlay now ignores a foreground window that is cloaked,
hidden or without area, in the render loop and in the Ctrl+Home shortcut, and keeps the
overlay up through focus changes shorter than 300 ms. The same evening the overlay drew
the PrismShade menu over a live Roblox session, with the preset, its effects and their
settings, and held `ready` for 103 s before the first real application switch. Effects that
read depth were switched on in that session and draw nothing, so the overlay now tells the
add-on there is no depth and Home says so. A later session confirmed both: Home carried the
notice, PrismShade's Add-ons page read `PrismShade 0.2.0.0`, and the image was the same with
ambient occlusion, reflections and depth of field switched on and off. That session also
lost its open menu five times, when another window took the foreground while the overlay
was taking input; the overlay now remembers that choice and restores it when it shows
again, which the tester confirmed. The last gap closed the same evening: with one color
effect on, switching Effects off and on changed the live Roblox image between its raw,
cool, desaturated look and a warm, saturated one, so the captured frames do reach PrismShade
and its output does reach the screen.

Start `injector.exe` and keep its live console open. Open Roblox and wait for capture
readiness, then open `overlay.exe` (or `eurotrucks2.exe` in the NVIDIA kit) from the same
folder. The renderer requests game focus once, follows its client area and passes clicks
through. Reopening activates an existing renderer; closing it preserves capture for restart.
Closing Roblox returns the console to waiting. Full human-readable setup and failure
instructions are in [TESTING.md](TESTING.md).

The controller preserves its tray's Configure PrismShade, active logs, quit and disable
startup actions. Initial ordinary launch registers current-account login startup for the
console/capture watcher; it does not launch the overlay. `injector.exe --uninstall` removes
startup and stops the watcher. No-argument overlay launch is the actual renderer; the
colored setup preview is explicitly `overlay.exe --setup`.
Move the kit before initial setup; its registered path and PrismShade install are folder-based.
Runtime delivery uses the same standard LoadLibrary path, with no alternative on failure.

## NVIDIA filename experiment

The devs confirmed that the tester renamed the earlier preview, explaining NVIDIA's
Euro Truck Simulator 2 label. `./tools/msdev.ps1 windows package -Nvidia` builds a separate
`out/PrismShade-Windows-NVIDIA-Test-x64.zip` with `eurotrucks2.exe`. Its injector, tray
setup action, prerequisite check and packaged instructions use the same configured name.
This variant can run without PrismShade installed; PrismShade remains an optional FX path.
No filename change is made to Roblox, and there is one shared overlay/render implementation.

On Windows, `./tools/msdev.ps1 windows package -Nvidia` builds and verifies the same variant.
Keep the variant in its own folder and run only one PrismShade watcher. Initial explicit
launch registers that folder's injector for login startup. NVIDIA profile recognition,
effect output, depth availability and interaction with foreground/click-through modes
remain live tester gates. A recognized game label does not establish these behaviors.

## Architecture

For Roblox, `overlay.exe` takes the client's frame through Windows.Graphics.Capture of the
Roblox window, from outside its process, into the D3D11 texture PrismShade observes, and
presents it in its own window ([ADR 0038](../docs/adr/0038-windows-color-comes-from-window-capture.md)).
Window capture delivers the window's composed surface, so the overlay covering it is not in
the frames and nothing is loaded into Roblox. There is no depth on this path. The controller
marks such a session with the window-capture flag on the control pipe.

The hook path stays for a client that accepts loading (`injector.exe --hook-capture`) and
for the synthetic controls. `PrismShadeRuntime.dll` observes immediate-context D3D11 draws
and Present. It publishes the actual presented color through a single-sample RGBA8/BGRA8
keyed-mutex texture and a small local metadata pipe. The consumer chooses the advertised
adapter, checks the real texture descriptor, copies into its own texture and returns
ownership. No desktop capture or overlay feedback loop is used. The original game Present
remains the terminal call.

Raw single-sample depth still arrives through the bounded diagnostic pixel pipe at at
most 10 Hz. The overlay uploads current candidate samples and writes an independent D32
attachment while drawing the received color. PrismShade installs into the overlay process
and can observe that attachment through its Generic Depth support. Depth direction,
projection, scene ownership and PrismShade depth selection still require visual controls.
No projection or camera values are synthesized.

The PrismShade menu is a PrismShade add-on, `PrismShade.addon`, loaded by the installed PrismShade
beside `overlay.exe` ([ADR 0036](../docs/adr/0036-the-windows-menu-is-a-reshade-add-on.md)).
It draws the macOS simple view as its own window on the overlay key: a sidebar with Home,
Settings, About and the engine's status, and beside it the preset picker, one switch per
effect, each effect's settings, a search and a list to add more, in the macOS theme with its
accent swatches, tones and opacity. PrismShade's own window is the advanced view, reached from
the sidebar and left through its Simple view tab
([ADR 0037](../docs/adr/0037-the-simple-view-is-the-add-ons-own-window.md)). Techniques,
uniforms, presets and PrismShade's configuration go through PrismShade's add-on API. It needs the
PrismShade build with full add-on support.

The overlay uses an HWND-backed D3D11 swapchain so PrismShade can register its settings-menu
input handler. Layered/transparent/no-activate window styles preserve game input. It follows
the game client bounds, hides on focus loss/minimize and hides when color or depth is
unavailable or stale. Its input switch, Ctrl+Home without the add-on and the overlay key or
the on-screen button with it, temporarily toggles editing input, and is registered only while
the overlay is shown.
Its output is after the game's UI; macOS before-UI parity is not claimed.

[ADR 0035](../docs/adr/0035-windows-capture-and-manual-overlay-have-separate-lifecycles.md)
records the persistent console and manual renderer workflow. This is a platform host for installed PrismShade, not an
independent FX translator or a new React launcher. The existing React/Tauri architecture,
macOS renderer, shared parameter ABI and quality-profile model remain intact.

## Build and verify

On Windows 10/11 x64, install Git, Python 3.9+ with `python` on PATH, CMake 3.28+ and Visual
Studio 2022 C++/Windows SDK. From the repository root in PowerShell:

```powershell
./tools/msdev.ps1 windows verify
./tools/msdev.ps1 windows package
```

The x64 Release build uses `/W4 /WX` and the runtime configured in `windows/CMakeLists.txt`. Verification runs the CTest entries defined in `windows/CMakeLists.txt` (and the engine subproject's tests) and then repository consistency through `tools/verify_repository.py`; historical test counts are not kept here.
The GPU controls inject their own synthetic host, never Roblox, and do not register startup.
Binaries are in `out/windows-x64/artifacts/`; logs include `verification.txt` and
`Testing/Temporary/LastTest.log` in that build directory.

First verified on Windows on 2026-10-12 (Windows 11 build 26200, MSVC 19.44 from Visual
Studio 2022 17.14, Windows SDK 10.0.26100, CMake, Python 3.14): 19 of 19 CTest entries in
18.7 s, then repository consistency. The manual control loaded the runtime into its
synthetic host, connected the renderer on both pipes, uploaded 640x360 D32 depth at the
10 Hz cadence, detected absent depth, and took duplicate activation, renderer restart and
controller shutdown to exit code zero. Two `_MSC_VER` branches had never been compiled or
run before that build and failed it: `_wfsopen_s` in `platform/MSProcessLog.h` does not
exist in any CRT, and `_wfreopen_s` in the controller's output redirection cannot share
the process log that is already open. Both now use the sharing CRT calls on every
toolchain. The synthetic host is not Roblox: focus requests were denied there, which the
controller reports as expected. On 2026-10-13 the loader control failed once in three runs
of the same binaries: the module snapshot of the synthetic host returned `ERROR_BAD_LENGTH`
(24) while the graphics driver was still loading after device creation. The loader now
retries that snapshot as Windows documents, and the `LOAD` lines count the retries. The
first Windows package followed on the same day: 20 of 20 CTest entries, repository
consistency, then `PrismShade-Windows-PrismShade-Test-x64.zip` with its checksum; every lookup
in that run reported zero retries, so the retry itself has not yet been observed absorbing
the race. The first package step on Windows had failed before that on a root `LICENSE` the
packager copies and the repository did not carry; the file is now tracked and the
repository check requires every path the packager copies.

On macOS or Linux with CMake, Python and Git, the portable checks run without a Windows
toolchain:

```bash
python3 tools/verify_repository.py
cmake -S windows -B out/host -DBUILD_TESTING=ON
cmake --build out/host --parallel
ctest --test-dir out/host --output-on-failure
```

With the MinGW-w64 x64 toolchain installed, the native targets cross-compile through
`windows/cmake/mingw-x64.cmake`:

```bash
cmake -S windows -B out/windows-x64-cross -DBUILD_TESTING=ON \
   -DCMAKE_TOOLCHAIN_FILE=cmake/mingw-x64.cmake
cmake --build out/windows-x64-cross --parallel
python3 tools/package_windows.py --build out/windows-x64-cross/artifacts
```

CMake resolves a relative toolchain file against the source directory, `windows/`, so the
path is `cmake/mingw-x64.cmake` from the repository root. On a case-sensitive host the
add-on's vendored `prism.hpp` includes `Windows.h`; `windows/cmake/case-sensitive-host/`
supplies that spelling over MinGW's `windows.h` for the cross build only.
Cross-builds compile the native controls but do not execute Windows binaries on macOS.
The package is `out/PrismShade-Windows-PrismShade-Test-x64.zip`, with a checksum beside it.
The expanded kit is `out/windows-prism-test/`. Packaging validates AMD64 PE32+ headers,
per-file hashes and archive integrity, and ships the project `LICENSE` (GPL-3.0, the same
text as the macOS repository) beside the MinHook, PrismShade API and ImGui licenses. PrismShade
itself and shader packs are installed separately; none are downloaded silently or included
in the kit.

## Subsystems

| Path | Responsibility | Current state |
| --- | --- | --- |
| `controller/` | Capture watcher, session control pipe and current-account startup | Cross-compiled; Windows control pending |
| [loaders/](loaders/README.md) | PID/creation-time-specific standard runtime delivery | Cross-compiled; real-client loading pending |
| [bridge/](bridge/README.md) | D3D11 observation, shared color and raw depth | Cross-compiled; GPU controls pending |
| [transport/](transport/README.md) | GPU color metadata and independent depth pixels | Portable codec checks pass |
| [overlay/](overlay/README.md) | PrismShade host, window capture, click-through window and setup preview | PrismShade loaded in the preview; window capture of Roblox pending |
| [addon/](addon/README.md) | `PrismShade.addon`: the simple view window and PrismShade's window as the advanced view | Loaded by PrismShade 6.8.0 on Windows 11; the first tab drove effects; the simple window pending |
| `tests/` | Codec, coverage, raw-depth and manual/diagnostic-host controls | Portable checks pass; Windows GPU controls pending |

## Shared-code audit

| Existing component | Windows reuse assessment |
| --- | --- |
| `engine/params/MSParams.h` and parameter name/index tables | Preserve the append-only ABI and stable names. Do not claim store portability without a Windows build. |
| Pure `.cpp` INI, preset, LUT parsing and color math | Candidates for shared libraries; no extraction or refactor in this increment. |
| `engine/config/MSConfig.mm`, `engine/lut/MSLut.mm` | Foundation, dispatch, locking and Metal dependencies need platform adapters. Not reusable as-is. |
| `engine/prism/MSFXCompiler.cpp` and `third_party/prismfx/` | The vendored code generator is SPIR-V. HLSL code generation is not currently vendored or validated. Preserve upstream semantics when adding a backend. |
| `launcher/src/` | React/TypeScript UI can remain shared. |
| `launcher/src-tauri/` | Cargo currently includes AppKit, WebKit and Core Audio unconditionally; loader scripts and paths are macOS-specific. A Windows launcher needs platform separation. |

Partner repositories were inspected as references. No partner source is imported into the
implementation. Partnership alone does not establish the written redistribution permission
their repository licenses require; record that permission before any source reuse.

For a reported Roblox quit, use the capture-free `observe-roblox.cmd` baseline after
quitting the existing injector. Follow the isolation steps in [TESTING.md](TESTING.md);
setup-stage and target exit logs narrow the failure without assuming its cause.
