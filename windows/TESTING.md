# PrismShade Windows test kit

> **Current version (2026-12-20, `new-engine` @ `060cb4e`).** This file mixes current
> steps with the earlier 2026-10 window-capture/legacy-host instructions; sections that
> say "nothing is loaded into Roblox", "window capture only", "depth effects cannot work",
> "PrismShade must be installed", "login startup", or "advanced view" are historical.
> The current supported path is:
> - `PrismShade.exe` (single-EXE launcher) extracts the kit to
>   `%LOCALAPPDATA%\PrismShade\kit` and opens the launcher. Press **Start**: the launcher
>   starts the depth supervisor, optionally boots Roblox, starts `injector.exe` and opens
>   the overlay.
> - The depth supervisor runs `prismshade-injector.exe mapdisguised` + `patchom` once per
>   Roblox client. That maps the stub (`graphics_cache.dll`, target
>   `PrismShadeDepthStub`) into Roblox and hooks the D3D11 context/Present tables. The stub
>   publishes **client colour and paired depth** into 8-slot shared rings through the
>   bridge page.
> - The overlay (`overlay.exe`; spoofed kit `eurotrucks2.exe`) imports that pair, hosts
>   the own D3D11 FX engine (`PrismShadeEngine.dll` / kit `dxgi.dll`) and
>   `PrismShade.addon`, and draws the menu. Window capture is only a fallback colour
>   source. No external effect runtime and no installed PrismShade are used.
>
> See [docs/ARCHITECTURE-2026-12-19-new-engine.md](../docs/ARCHITECTURE-2026-12-19-new-engine.md)
> for the full current flow, limits and tests. Historical sections below are retained
> for context.

Build: current `new-engine` at `060cb4e` (2026-12-20). Windows 10/11 on native AMD64.

## Start in three steps

1. Open `PrismShade.exe` (the launcher). On first use it extracts its kit to
   `%LOCALAPPDATA%\PrismShade\kit`; the kit folder is disposable and removed when the
   launcher exits (presets move to `%LOCALAPPDATA%\PrismShade\presets`). Press **Start**.
   For a loose developer kit without the launcher, double-click `injector.exe`.
   **Keep its live console open.** The launcher's depth supervisor (`prismshade-injector.exe mapdisguised`
   + `patchom`) must still run to arm the client stub and paired colour/depth.
2. Open Roblox (or let **Start** auto-boot it) and enter a 3D scene. The mapped stub
   publishes colour and paired depth; the controller reserves the target and the
   renderer opens automatically when the game window is ready.
3. Press **Home** (or the configured overlay key/button) to open the Material 3 menu. The
   overlay fits the inside of the game window. If a previous renderer failed, open
   `overlay.exe` (or `eurotrucks2.exe`) from the same kit to retry.

The NVIDIA-named kit uses `eurotrucks2.exe` as the overlay executable. No PID entry or
overlay click is needed. Opening the overlay again activates the existing renderer.
Closing it lets you reopen it in the same Roblox session. Closing Roblox closes its
overlay; the injector keeps waiting for the next game.

The game overlay has no title bar or border and passes clicks through to Roblox. It hides
when Roblox is minimized, another app has focus, or colour is unavailable/stale. Windows
may reject the first focus request: if the console reports that, click Roblox once. It
does not repeatedly steal focus. The game image and enabled effects fill the overlay;
window transparency does not fade the rendered effects.

On the current client-colour path the game image and depth come from the stub mapped
into Roblox: `mapdisguised` maps the stub over a system `d3d9.dll` image section and
`patchom` seeds/patches the live D3D11 context table slot 33, `RSSetViewports` slot 44
and the Present slot 8 tables. The stub publishes client colour and paired depth into
shared rings; the overlay imports the pair and prefers it over window capture. Window
capture remains a fallback when the bridge colour stays absent (and is the historical
path from [ADR 0038](../docs/adr/0038-windows-color-comes-from-window-capture.md)); on
that fallback there is no paired depth unless the legacy depth feed is live. Windows 10
before version 1903 has no window capture and the overlay says so. Older Windows draws a
thin border around a captured window; the overlay asks for none and, where Windows
refuses, takes desktop capture instead, which draws none
([ADR 0040](../docs/adr/0040-windows-10-capture-without-a-border-uses-desktop-duplication.md)).
The overlay log's `CAPTURE started` line names the `backend` (`window` or `desktop`) and
`border-removed`. Windows 10 before version 2004 has neither, so the border stays there.
While the desktop backend runs, the overlay is left out of screen recordings. Setting
`PRISMSHADE_CAPTURE` to `window` or `desktop` before starting the overlay forces one
backend, for comparing the two. `injector.exe --hook-capture` keeps the earlier
loader/manual-map path for a client that accepts it.

## Included effects and Material 3

The launcher ZIP includes Jua with its OFL license, a default preset, and three
color-only techniques in `PrismShadeColor.fx`: Color grading, Sharpen and Vignette.
A new menu shows all loaded effects. `Reload effects` discovers newly installed
files without restarting. Installing extra files does not overwrite the preset.
The Material 3 palette is generated by the same HCT implementation as the shared
PrismShade overlay. The legacy editor is an explicit action; Home starts in the
PrismShade view each run.

The configured shortcut is observed through physical key state and Windows hotkey
messages. Both paths consume the same press once. Check a physical Home key,
holding/releasing it, changed modifiers, and the on-screen keyboard. No key should
toggle twice. Minimize, switch apps, and restore before repeating the check.

## Bootstrappers and renamed clients

Bloxstrap and Froststrap start the client as `RobloxPlayerBeta.exe` (their sources show no
rename option), so they are selected by the standard name. Voidstrap-style forks add a rename.

The controller selects `RobloxPlayerBeta.exe`, and also `eurotrucks2.exe` when
`RobloxPlayerBeta.dll` sits in the same folder. That second form is a client renamed by a
bootstrapper option such as Voidstrap's "rename client to eurotrucks2.exe"; the folder check
keeps PrismShade's own `eurotrucks2.exe` overlay and the real Euro Truck Simulator 2 from
being selected. The launcher also offers a Roblox target picker for bootstrappers and
installed clients. The controller itself loads no runtime on its default route; the
launcher's depth supervisor maps the client stub (`graphics_cache.dll`) into the client
separately. `injector.exe --hook-capture` keeps the earlier loader/manual-map route for
clients that accept it, where the official client rejected loading in tester logs on
2026-10-08 and 2026-10-13; whether a bootstrapped client behaves differently is untested.
When reporting, state which launcher started Roblox and the injector's `TARGET` line.

## If Roblox quits

On the default route the controller itself loads no runtime and opens no handle for writing,
but the launcher's depth supervisor does map the client stub into the process (the lens
image-section stub `graphics_cache.dll`); a quit still needs the logs, including
`logs\depth-supervisor.log` and `logs\depth-<pid>.log`. Report it with the logs anyway; the
steps below isolate it, and they are also the diagnosis for `injector.exe --hook-capture`,
where a runtime DLL is delivered.

The supplied older log reaches a missing/unreadable target module list before invoking the
capture entry point. That message alone does not establish why Roblox quit. The hook path
separates module inspection errors from a completed lookup with no match, snapshots the
module list again while Windows reports it as changing, records target exit state, and
refuses loading after failed initial inspection. Registry status 5 refers
to login startup; the watcher continues. `loader-status=1` is a loader failure result, not
the underlying Windows error.

1. Quit the existing injector from its tray menu and close Roblox. To also remove login
   startup, run `injector.exe --uninstall` from the old kit before replacing its files.
2. Extract this updated kit. Double-click `observe-roblox.cmd`, then open Roblox.
   Confirm the console says **MODE Observation only**. This mode records detection and
   exit codes without loading the runtime, preparing capture, or changing login startup.
   If another injector is running, observation refuses to start; quit that injector first.
3. Leave the overlay closed during this baseline. Record whether Roblox stays open.
   Close the observation console before running the normal injector again.
4. Run the synthetic controls below. They test loading and rendering inside the supplied
   synthetic host. They do not load anything into Roblox.

Send the devs the observation log and the last normal injector/capture logs. Include whether
Roblox quit before Euro opened, after it opened, or during shutdown. Normal injector logs
now record the target's observed exit code in decimal/hex and its last capture stage.
Capture logs start before the probe device, publishers and hook enablement, so the final
stage can narrow the failure. An exit code or last stage alone does not establish its cause.

`injector.exe --observe` is the command behind the baseline shortcut. It does not provide
color/depth to the overlay. Use `overlay.exe --setup` to test the setup preview separately.
The current controller removes any legacy login startup entry on start (`startup(false)`);
the console's "Login startup is unchanged" line is older wording. `--uninstall` also
removes the entry and signals controller stop.

## First start

Extract the **entire kit** into a permanent writable folder before starting.

The kit carries its own Direct3D 11 effect engine (`PrismShadeEngine.dll`, also shipped
under the proxy target's name `dxgi.dll`) and menu (`PrismShade.addon`); no separate
effect runtime or PrismShade installation is needed. On a cold start the engine compiles
its effect library on a worker while the overlay presents; rows show their state as
effects load. Effects start off until a preset turns them on. Press **Home** (set in
Settings > **Keybinds**) to open the own-engine menu: a sidebar with Effects (Home),
Performance, Settings and About (plus DLSS 5 when the feeder is installed) and the
engine's status, and beside it the preset, every effect with its switch and settings, a
search, and **Add effect**. Drag an effect's name to move it in the chain; right-click it
to turn it on or off, reset its settings, move it, or remove it (Undo appears under the
search box). When effect files load twice, Home says so and **Keep one copy of each**
moves the extra copies into `Duplicate effects` in the kit; Settings > Folders puts them
back. **Performance mode** at the foot of Home reloads every effect with its settings
built in. Escape or the key closes it. The square **+** beside the preset picker is
**Import custom presets**: it opens a file picker, copies the chosen preset into the
presets folder beside the current one, and loads it. The compatibility layer stubs
`open_overlay`/screenshots/texture-variable UI, so there is no external PrismShade
"advanced view" window on this path. The window's own settings (accent, tone, opacity,
corner roundness, size, width, chosen view, keybinds, how the overlay opens, the FPS
readout, the overlay's frame rate limit) are in `PrismShade.ini` beside it. Settings >
**Keybinds** changes the keys; a changed key works at once. **Performance** shows Roblox's
and the overlay's frame rates, processor, graphics and memory use, a switch that shows
both average rates in a corner over the game, and the overlay's frame rate limit.
Roblox's rate counts the frames the overlay receives (bridge imports or captured frames),
so it reads at most the client/display cadence; Roblox's own rate is not changed. The
overlay presents the client colour/depth pair; with frame generation off there is no
second interpolated frame. With frame generation on, the manual post-FX path cross-fades
two processed frames 50/50 (2x cap), so fast motion can show a double image; that is the
known limit, not a Renderer bug.

Run the injector, right-click its PrismShade tray icon near the Windows clock, and choose
**Configure PrismShade**. Press **Home** in the colored preview, choose effects and save
your preset, then close the preview. This preview is only for choosing settings. It is not
the Roblox overlay. The explicit preview command is `overlay.exe --setup`.

The injector preserves existing INI files, presets and shader folders.
During play, the overlay key (set in Settings > **Keybinds**) opens the overlay ready for
clicks, and pressing it again closes it and returns clicks to Roblox. With **Open the overlay
with: Button**, click the PrismShade button over the game instead; drag it to move it, and
click the logo at the top of the window to close it. In the NVIDIA kit, **Ctrl+Home**
switches overlay input. Switching apps hides the overlay and restores click-through; the
menu you left open returns with the overlay when Roblox is in front again. To close only the
visible overlay, open it with its key or button and press Alt+F4, then reopen its executable
when needed. Input behavior requires Windows confirmation.

## Read the console

| Status | What to do |
| --- | --- |
| Waiting for Roblox | Open Roblox and enter a scene. |
| Preparing window capture | The window is reserved for capture; Open overlay.exe follows at once. |
| Preparing capture | Hook path only: wait for the loading result. |
| Open overlay.exe | Open that executable from the same kit. |
| Connecting / Waiting for fresh color | Wait for capture. If it persists, send the logs. |
| Bypass: depth unavailable or stale | The overlay stays hidden; send the logs from a 3D scene. |
| Hidden: game inactive or minimized | Return to Roblox or restore its window. A window the person cannot see, such as Windows 11's prelaunched search host, never counts as leaving the game; the overlay log names any foreground it ignores. |
| Focus request denied | Click Roblox once. |
| Focus the intended Roblox window | Focus the desired game, then reopen the overlay. |
| Rendering | Fresh color and depth were presented and the overlay was shown. |
| Failed | Read the specific failure and code above it; send the logs. |

Rendering does not certify effect or scene-depth correctness. Those need
visible controls below. The controller never intentionally terminates Roblox, and a loading
failure on the hook path has no alternate loader.
If the overlay was opened before Roblox, it can wait for a prepared game. If no matching
injector is available, it reports that failure rather than silently forwarding and exiting.

## Logs and updating

The console prints **LOGS** followed by the active directory. Normally this is the kit's
`logs` folder. If that folder cannot be written, diagnostics use
`%LOCALAPPDATA%\PrismShade\Logs`. Each launch gets its own timestamped injector/overlay
log with the actual process PID. The launcher's depth supervisor writes
`depth-supervisor.log` and `depth-<pid>.log` (and `depth.txt` on failure); the own-engine
module and menu write `%TEMP%\prismshade-engine.txt` and `%TEMP%\prismshade-menu.log`.
Runtime setup and raw capture write a timestamped `capture-*` log directly there before
probe device creation and hook setup; the older DLL pipe workers also write
`capture-color-*` and `capture-depth-*` logs. A short `PrismShade.log` from the old legacy host alone does not identify renderer failure on the own-engine path.

Send the devs the current injector, overlay, depth-supervisor and depth logs, engine/menu
logs (`%TEMP%`), synthetic exit codes, Windows/Roblox/PrismShade versions, GPU/driver,
resolution, preset and screenshots. If the console says capture is ready but the overlay
is missing, the overlay log identifies its target, bridge/capture state, graphics
initialization and visibility/presentation stage.

To update, quit the old injector from its tray menu, close Roblox and the setup preview,
then replace the included kit files (or install the new single-EXE; the kit is extracted
from the payload). Preserve your presets (the launcher keeps them in
`%LOCALAPPDATA%\PrismShade\presets`) and user effects (`user-effects`); generated config
files are rewritten. Use the three steps above. Keep each filename variant in its own
folder and run only one injector at a time.

## Stop and login startup

Close the launcher (its exit stops the depth supervisor, controller and overlay), close the
injector console, press Ctrl+C, or use the tray's **Quit** action to stop the controller,
request overlay closure and stop capture. This shutdown path does not terminate Roblox
unless the close-with-app option was enabled; confirm it stays running in the Windows
controls. The current controller does not register login startup: it calls `startup(false)`
at startup and deletes an old `PrismShadeWindows` Run entry. `injector.exe --uninstall`
removes any legacy entry and signals the controller stop event. Plain `--watch` is kept for
an older startup entry. An inactive/uninstalled injector leaves ordinary Roblox launch
vanilla. Stop releases capture workers/resources; on the stub route the mapped image stays
resident until the game exits, and a client restart is needed for a fresh arm.

## Run the synthetic controls first

For loader diagnosis, double-click **test-loader.cmd**. It runs an owned D3D11 host
through successful delivery, repeated start, controlled runtime errors, stop, rejected and
missing DLLs, then a separate host with restrictive Windows policies. Every case requires
known RGBA pixels and successful presentation afterward. It never targets Roblox.
It also tests real runtime preparation/cleanup while requiring the host to keep rendering.
The two small LoaderControl/LoaderReject DLLs are test fixtures, not capture runtimes.
The controlled `0xC000071C` case returns that status from a fixture export; it does not
reproduce the reported failure inside Windows' DLL-loading thread.

The injector checks the actual process machine type (including AMD64 emulation on current
Windows ARM) and reads dynamic-code/signature policies before preparing capture. It declines
incompatible policy states without attempting delivery or changing those policies.
Ordinary DLL delivery can be tested under AMD64 emulation on Windows ARM, but graphics
capture now declines that environment before hook installation. The x64 hook backend
requires native AMD64 Windows; the ARM VM reproduced illegal-instruction exits after
hook activation. This does not identify the cause of earlier native-Windows Roblox exits.
The restricted-policy fixture requires the requested flags to be observed; a policy that
Windows accepts but does not apply is an explicit test failure.
A decline is a diagnostic result, not proof that such a policy caused an earlier Roblox quit.


Close all other injector consoles, Euro and Roblox. Double-click **test-manual.cmd**
from this kit to run the manual synthetic control without entering a path in PowerShell.
The console remains open at the end. It prints the test exit code, active log directory
and exact `depth-host-*` log file. The test log records named stages, actual graphics
HRESULTs/Windows failures, child PIDs, readiness waits and renderer exit codes.
Leave every test window open until the result appears; the control performs its own shutdown.

If it returns 1, send that exact test log plus this run's matching injector/overlay logs.
Use the child PIDs recorded in the test log; an older observation log does not diagnose a
capture test. If no injector child launched, the test log identifies the earlier failure.

For a **controller-shutdown** failure, include the injector's final `STOP` lines. This build
targets only that child's `PrismShadeController` status window and records the posted request,
window handle and PID. It keeps requiring controller and renderer exit code zero.
Exit `3221225786` (`0xC000013A`) is Windows' console-interruption status; it does not by
itself establish what triggered termination. The injector records observed console-control
events: 0 is Ctrl+C, 1 is Ctrl+Break, 2 is console close, 5 is logoff and 6 is shutdown.
The console window's owning PID is logged separately because it can differ from the injector.

From PowerShell in the extracted kit folder:

```powershell
.\prismshade-depth-host.exe --capture-preflight-self-test
.\prismshade-depth-host.exe --loader-self-test
.\prismshade-depth-host.exe --restricted-loader-self-test
.\prismshade-depth-host.exe --observe-self-test
.\prismshade-depth-host.exe --self-test
.\prismshade-depth-host.exe --auto-self-test
.\prismshade-depth-host.exe --manual-self-test
```

All seven must return exit code zero. They use their own synthetic process, not Roblox,
and register no login startup. Quit any existing injector before the observation and manual controls.
The observation control confirms detection and controller shutdown without loading the runtime
while its host keeps presenting. The raw control checks depth, repeated start and absent depth.
The automatic control preserves the explicit diagnostic child-launch path. The manual control
prepares capture first, launches a separate
renderer, checks known GPU color and raw/D32 depth values 0.2/0.8, absent depth, a duplicate
launch, reopening, and controller/renderer shutdown while its host remains running.
The older `test-depth.ps1 -Control` and `-Synthetic` raw-depth diagnostics remain available.
The CTest set also includes the current own-engine controls: `prismshade_stub_self`,
`prismshade_color_ring`, `prismshade_overlay_manual`, `prismshade_proxy_self`,
`prismshade_sky_cluster`, `menu_host_offscreen`, `proxy_host_offscreen`,
`proxy_effects_offscreen`, the engine subproject tests (`fx_compile_sample`,
`fx_runtime_offscreen`, `fx_alignment`, `prismshade_steady`), and the newer
`prismshade_protect`, `prismshade_bridge_layout`, `prismshade_loader_bounds` and
`prismshade_runtime_host` (the last only with `PRISMSHADE_ALLOW_PIPE_PUBLISHER=ON`,
the default: capture start needs the pipe colour publisher). `prismshade_overlay_manual`
offscreen-tests the paired
colour/depth -> raw pass -> engine manual post-FX chain and idle reuse.
`prismshade_loader_bounds` drives malformed PE files through the manual-map
routes and round-trips the offsets.json OM slot numbers; `prismshade_bridge_layout`
checks every named bridge region against its neighbours. Entries that need a real
graphics device or an interactive desktop are labelled `gpu` (run `ctest -LE gpu`
without one), and the two self-tests that return 3 on a GPU-less host are reported
as skipped rather than failed.

## Windows visual checks

Confirm the console stays open before and after playing. Confirm initial focus (or its
explicit denial), clicks reaching Roblox, move/resize, minimize/restore, switching apps,
full-screen/windowed transitions, DPI/monitor changes, duplicate launch and renderer restart.
Closing the injector must close the overlay while Roblox continues normally.

In the engine, toggle a clear color effect and confirm it changes the **live Roblox image**.
Use DisplayDepth in a 3D scene: the silhouette must match visible geometry, move with the
camera and survive resizing. Configure depth direction and linearization from this control.
The colored preview's synthetic depth does not establish Roblox geometry or camera truth.
For NVIDIA, record its label separately from visible filter output and depth behavior.

On the client-colour path, colour and paired depth arrive together from the bridge page;
`MSOverlayFeed`/`MSWindowsOverlay` consider both fresh for one second after import, and a
frame without paired depth clears the depth attachment to far plane 1.0 instead of reusing
older depth. On the window-capture fallback, only colour is required (the legacy depth feed
may supply depth if live). The bridge accepts single-sample B8G8R8A8_UNORM, R8G8B8A8_UNORM
and R10G10B10A2_UNORM colour targets; the overlay/engine depth path expects the stub's
single-sample shared R32 depth. HDR output, DX12/Vulkan, indirect/deferred draws, multiple
swapchains, exclusive fullscreen, camera/projection validity and before-UI parity remain
unsupported or unverified. No direction or camera values are inferred. The 2026-12-19
parked-depth pairing (`3fe34be`) is mock-validated only and has no automated CTest
coverage; run `tools/diag/pair-align` against a live session to check
`SPATIAL`/`DIFFLAG`/`VERDICT` (`pair=delayed` expected).

## Source checkout checks

With Git, Python, CMake 3.28+ and a Windows MSVC C++/Windows SDK installation:

```powershell
./tools/msdev.ps1 windows verify
```

`tools/msdev.ps1` picks an installed Visual Studio generator (or an existing
cache's) and prefers the `py -3` launcher. The equivalent direct steps are:

```powershell
cmake -S windows -B out/windows-x64 -DBUILD_TESTING=ON `
   -DPRISMSHADE_HARDENED=ON -DPRISMSHADE_ALLOW_PIPE_PUBLISHER=OFF
cmake --build out/windows-x64 --config Release --parallel
ctest --test-dir out/windows-x64 -C Release --output-on-failure
py -3 tools/verify_repository.py --root .
```

Add `-G "Visual Studio 18 2026" -A x64` (or the generator you have) only when
you want to pin one. `ctest -N` prints the real entry count for your configure;
this file no longer states a number. Every entry carries a TIMEOUT. On a machine
without a graphics device add `-LE gpu`; `prismshade_stub_self` and
`prismshade_proxy_self` return 3 there and CTest reports them as skipped. Eight
`windows_*_control` entries need an elevated shell and return Win32 error 740 when run
unelevated.
`-DPRISMSHADE_ALLOW_PIPE_PUBLISHER=OFF` matches the shipped configuration and
`-DPRISMSHADE_HARDENED=ON` matches the release one.

The engine also configures standalone, which is where `prismshade_steady` lives:

```powershell
cmake -S windows/engine -B out/engine -DBUILD_TESTING=ON
cmake --build out/engine --config Release --parallel
ctest --test-dir out/engine -C Release --output-on-failure
```

With `-DBUILD_TESTING=OFF` both suites are now empty rather than the engine's
being generated anyway. The repository CI (`.github/workflows/ci.yml`) runs the
same sequence on every push and pull request: configure, Release build, `ctest
-LE gpu`, `verify_repository`.

Portable entries cover loader preflight, frame/depth/color packets, manual launch, session lifecycle, menu model, frame pacer, input shortcuts, material colors, color scale, depth codec, overlay window, process log, fixture shutdown, protection primitives, bridge layout, coverage and packaging; native entries cover the synthetic GPU paths, loader controls, capture-preparation/observation controls, window capture, the stub self test, color ring, overlay manual post-FX framegen, loader bounds, proxy/menu host offscreen controls and engine alignment/runtime. Cross-builds compile native controls but do not execute them. Return `out/windows-x64/verification.txt` and `out/windows-x64/Testing/Temporary/LastTest.log`.

## Removed MinGW menu ABI control (historical)

The old `tools/test_windows_imgui_machine_abi.py` control and the legacy-host foreign
`ImVec2` return adapters were removed with the legacy add-on host. The current
`PrismShade.addon` is exercised by `menu_host_offscreen`, `proxy_host_offscreen`,
`proxy_effects_offscreen` and the engine runtime tests instead; no `unicorn`/Clang
emulation step is part of the current test kit.

## Floating menu and library controls

- In the simple menu, drag its top strip to each corner; resize both dimensions, close and
  reopen it, and restart the overlay. Position and dimensions should persist. Shrink the game
  viewport: the menu must remain reachable. Change UI scale and check text, scroll areas,
  the close control and resize handles at the smallest supported viewport.
- In Settings choose Light, Charcoal, Midnight and Black, then an accent tile and a custom
  color. Change opacity, text size and Compact rows. Reopen and restart to verify persistence.
  Existing tone values 0, 1 and 2 must retain their dark appearance. Popup text remains
  readable in each theme. (The old legacy-hosted advanced view is not present on the
  own-engine host; `open_overlay` is stubbed.)
- Install a known color-only shader and a depth shader outside the active preset. Start with
  `SkipLoadingDisabledEffects=1`; restart with the add-on and check both appear once the
  **All effects** checkbox is on, dimmed, after the preset's effects. Switch each on independently, edit
  its settings and save/reload the preset; it must then appear with the All chip off. Include
  two techniques with the same name from different files; selecting one must not select the
  other.
- Include a timed technique: it must be available and still time out as the engine specifies.
  Hidden helpers show dimmed and off. A deliberately broken `.fx` must have a compilation
  diagnostic (menu/engine errors) rather than being counted as a working effect.
- The host's depth status should report paired scene depth on the client-colour bridge path,
  and a synthetic test pattern in `--setup` preview; the capture fallback reports unavailable
  unless the legacy feed is live. Read the full notice from the status tooltip. Stale
  candidates must never report validated depth.

Check wide text navigation and narrow text pivots at 360 px, then UI scales 0.75 and 2.0,
with Compact rows on and off. Long effect names must stop before the toggle. Enabling a row
must not expand it, and expanding a row must not enable it. Check drag reordering, context
menus, uniform edits and All effects discovery. The list should scroll while its master
switches remain reachable. Close and reopen from keyboard and on-screen button modes.


Check Roundness at 0, 1 and 2 in both light and dark themes. Acrylic grain must appear only
on the navigation pane, never the content page or the scene backdrop. At grain strength 0
its texture draws should disappear; raising it must not cause flicker. Switch Animations off
and verify toggles, list hover and navigation selection update immediately. Restore it and
check smooth transitions while effects and uniform edits remain responsive. Save and reload
the preferences. Recreate/destroy the engine runtime and unload the add-on to check for
resource leaks or stale grain views. Simulated texture-creation failure must leave the menu
usable with a diagnostic. Measure before/after UI GPU cost on the Windows host.
