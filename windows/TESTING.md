# PrismShade Windows test kit

Build: `2026-10-09-bootstrap-clients`. Windows 10/11 on native AMD64 for graphics capture.

## Start in three steps

1. Double-click `injector.exe`. **Keep its live console open.** It shows the active log
   folder and waits for Roblox. Login startup also opens this console.
2. Open Roblox and enter a 3D scene. Wait until the console says **Open overlay.exe**.
3. Double-click `overlay.exe` from the **same kit folder**. This is the actual game overlay.
   It requests Roblox focus once, then fits the inside of the game window automatically.

The NVIDIA kit uses `eurotrucks2.exe` for step 3. Its README already uses that filename.
No PID entry or overlay click is needed. Opening the overlay again activates the existing
renderer. Closing it lets you reopen it in the same Roblox session. Closing Roblox closes
its overlay; the injector keeps waiting for the next game.

The game overlay has no title bar or border and passes clicks through to Roblox. It hides
when Roblox is minimized, another app has focus, or capture is unavailable. Windows may
reject the first focus request: if the console reports that, click Roblox once. It does
not repeatedly steal focus. The game image and enabled effects fill the overlay; window
transparency does not fade the rendered effects.

The game image comes from Windows window capture of the Roblox window, from outside its
process: nothing is loaded into Roblox, which rejected loading on 2026-10-08 and 2026-10-13
([ADR 0038](../docs/adr/0038-windows-color-comes-from-window-capture.md)). The console says
**MODE Window capture**. Effects that read depth (MXAO, depth of field, god rays,
DisplayDepth) draw nothing useful on this path; color effects work. Windows 10 before
version 1903 has no window capture and the overlay says so. The PrismShade menu's Home
carries a line saying depth readers draw nothing whenever the overlay reports no depth. Older Windows draws a thin
border around a captured window; the overlay asks for none and, where Windows refuses,
takes desktop capture instead, which draws none
([ADR 0040](../docs/adr/0040-windows-10-capture-without-a-border-uses-desktop-duplication.md)).
The overlay log's `CAPTURE started` line names the `backend` (`window` or `desktop`) and
`border-removed`. Windows 10 before version 2004 has neither, so the border stays there.
While the desktop backend runs, the overlay is left out of screen recordings. Setting
`PRISMSHADE_CAPTURE` to `window` or `desktop` before starting the overlay forces one backend,
for comparing the two. `injector.exe --hook-capture` keeps the earlier loader path for a
client that accepts it.

## Bootstrappers and renamed clients

Bloxstrap and Froststrap start the client as `RobloxPlayerBeta.exe` (their sources show no
rename option), so they are selected by the standard name. Voidstrap-style forks add a rename.

The controller selects `RobloxPlayerBeta.exe`, and also `eurotrucks2.exe` when
`RobloxPlayerBeta.dll` sits in the same folder. That second form is a client renamed by a
bootstrapper option such as Voidstrap's "rename client to eurotrucks2.exe"; the folder check
keeps PrismShade's own `eurotrucks2.exe` overlay and the real Euro Truck Simulator 2 from
being selected. On the window capture path the name only decides which window is captured,
and nothing is loaded into the client. Loading is attempted only under
`injector.exe --hook-capture`, where the official client rejected it in tester logs on
2026-10-08 and 2026-10-13; whether a bootstrapped client behaves differently is untested.
When reporting, state which launcher started Roblox and the injector's `TARGET` line.

## If Roblox quits

The default path loads nothing into Roblox and opens no handle for writing to it, so a quit
is not caused by preparing capture. Report it with the logs anyway; the steps below isolate
it, and they are the diagnosis for `injector.exe --hook-capture`, where a runtime is
delivered.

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
color/depth to the overlay. Use `overlay.exe --setup` to test the ReShade preview separately.
Observation leaves an existing login startup entry unchanged; remove it with `--uninstall`
if the baseline needs to continue after signing out or restarting Windows.

## One-time ReShade setup

Extract the **entire kit** into a permanent writable folder before setup.

Install ReShade for `overlay.exe` using the official [ReShade installer](https://reshade.me/),
the download named **with full add-on support**: the regular build does not load add-ons, and
the PrismShade menu is one. Choose **DirectX 10/11/12**, then select the shader packs you
want. The standard kit requires
this installation. Shader packs and ReShade itself are not bundled.

`PrismShade.addon` from this kit already sits beside the ReShade DLL the installer places next
to `overlay.exe`, so ReShade loads it on the next start. Press **Home** (ReShade's overlay key;
change it on ReShade's Settings page) in the colored preview and PrismShade's **simple view**
opens: a sidebar with Home, Performance, Settings and About and the engine's status, and beside it the
preset, every effect with its switch and settings, a search, and **Add effect**. Drag an
effect's name to move it in the chain; right-click it to turn it on or off, reset its
settings, move it, or remove it (Undo appears under the search box). When effect files load
twice, Home says so and **Keep one copy of each** moves the extra copies into
`Duplicate effects` in the kit; Settings > Folders puts them back. **Performance mode** at the
foot of Home reloads every effect with its settings built in. Escape or the key closes it. The square **+** beside the preset picker is **Import custom presets**: it opens
a file picker, copies the chosen preset into the presets folder beside the current one, and
loads it. **Advanced view** at the foot of the sidebar opens ReShade's own window instead,
and from then on the key opens that; its **Simple view** tab comes back. `ReShade.log` beside
`overlay.exe` is the control: `Loading add-on from '...PrismShade.addon'` and `PrismShade menu
registered` mean it loaded; `Skipped loading add-on ... limited add-on functionality` means
the regular ReShade build is installed. On its first run the add-on also logs that it set
ReShade's font to Segoe UI and marked ReShade's tutorial done, when `ReShade.ini` named
neither. The window's own settings (accent, tone, opacity, corner roundness, size, width,
chosen view, keybinds, how the overlay opens, the FPS readout, the overlay's frame rate
limit) are in `PrismShade.ini` beside it. Settings > **Keybinds** changes ReShade's keys; a
changed key works at once. **Performance** shows Roblox's and the overlay's frame rates,
processor, graphics and memory use, a switch that shows both average rates in a corner over
the game, and the overlay's frame rate limit. Roblox's rate counts the frames Windows hands
the overlay, so it reads at most the display's refresh rate; Roblox's own rate is not changed.
The overlay shows each Roblox frame one composed frame after Roblox's own window would: with
an effect on, turn the camera quickly and nothing that moves may show a second, fainter copy.

Run the injector, right-click its PrismShade tray icon near the Windows clock, and choose
**Configure ReShade**. Press **Home** in the colored preview, choose effects and save your
preset, then close the preview. This preview is only for choosing settings. It is not the
Roblox overlay. The explicit preview command is `overlay.exe --setup`.

The injector preserves existing INI files, presets, shader folders and ReShade DLLs.
During play, the overlay key (set in Settings > **Keybinds**) opens the overlay ready for
clicks, and pressing it again closes it and returns clicks to Roblox. With **Open the overlay
with: Button**, click the PrismShade button over the game instead; drag it to move it, and
click the logo at the top of the window to close it. Without the add-on, as in the NVIDIA
kit, **Ctrl+Home** switches overlay input. Switching apps hides the overlay and restores
click-through; the menu you left open returns with the overlay when Roblox is in front again.
To close only the visible overlay, open it with its key or button and press Alt+F4, then
reopen its executable when needed. Input behavior requires Windows confirmation.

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

Rendering does not certify ReShade/NVIDIA effects or scene-depth correctness. Those need
visible controls below. The controller never intentionally terminates Roblox, and a loading
failure on the hook path has no alternate loader.
If the overlay was opened before Roblox, it can wait for a prepared game. If no matching
injector is available, it reports that failure rather than silently forwarding and exiting.

## Logs and updating

The console prints **LOGS** followed by the active directory. Normally this is the kit's
`logs` folder. If that folder cannot be written, diagnostics use
`%LOCALAPPDATA%\PrismShade\Logs`. Each launch gets its own timestamped injector/overlay
log with the actual process PID. Runtime setup and raw capture write a timestamped
`capture-*` log directly there before probe device creation and hook setup. The DLL's pipe
workers also write `capture-color-*` and `capture-depth-*` logs, including exceptions and
early exits. Capture restart receives a new log. Keep `ReShade.log` from the kit folder too
when it exists. A short ReShade initialization log alone does not identify renderer failure.

Send the devs the current injector, overlay and capture logs, ReShade log, synthetic exit
codes, Windows/Roblox/ReShade versions, GPU/driver, resolution, preset and screenshots.
If the console says capture is ready but the overlay is missing, the overlay log identifies
its target, pipe state, graphics initialization and visibility/presentation stage.

To update, quit the old injector from its tray menu, close Roblox and the setup preview,
then replace the included kit files. Preserve your ReShade DLL, shader folder, INI files and
presets. Use the three steps above. Keep each filename variant in its own folder and run
only one injector at a time.

## Stop and login startup

Close the injector console, press Ctrl+C, or use the tray's **Quit** action to stop the
controller, request overlay closure and stop capture. This shutdown path does not terminate
Roblox; confirm it stays running in the Windows controls. **Quit** keeps
login startup enabled. **Disable automatic startup and quit** removes it. The equivalent is:

```powershell
.\injector.exe --uninstall
```

The first ordinary injector launch registers `PrismShadeWindows` in the current account's
`Software/Microsoft/Windows/CurrentVersion/Run`, using `injector.exe --watch`. Login startup
prepares capture and waits for manual overlay launch. It does not rewrite the startup entry.
An inactive/uninstalled injector leaves ordinary Roblox launch vanilla. Stop releases capture
workers/resources; the runtime DLL remains resident until the game exits.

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

## Windows visual checks

Confirm the console stays open before and after playing. Confirm initial focus (or its
explicit denial), clicks reaching Roblox, move/resize, minimize/restore, switching apps,
full-screen/windowed transitions, DPI/monitor changes, duplicate launch and renderer restart.
Closing the injector must close the overlay while Roblox continues normally.

For ReShade, toggle a clear color effect and confirm it changes the **live Roblox image**.
Use DisplayDepth in a 3D scene: the silhouette must match visible geometry, move with the
camera and survive resizing. Configure depth direction and linearization from this control.
The colored preview's synthetic depth does not establish Roblox geometry or camera truth.
For NVIDIA, record its label separately from visible filter output and depth behavior.

The overlay requires color no older than one second and candidate depth no older than 250 ms.
Missing depth hides the whole overlay. Supported color is single-sample RGBA8/BGRA8. Raw depth
updates at most 10 Hz and is not paired with every color frame. HDR color, MSAA depth,
DX12/Vulkan, indirect/deferred draws, multiple swapchains, exclusive fullscreen, camera
validity and before-UI parity remain unsupported or unverified. No direction or camera
values are inferred.

## Source checkout checks

With Git, Python, CMake 3.28+ and Visual Studio 2022 C++/Windows SDK:

```powershell
./tools/msdev.ps1 windows verify
```

Expected: twenty-two CTest entries and repository consistency pass; nineteen did on
2026-10-12 with MSVC 19.44 on Windows 11 (18.7 s), before the menu model and window capture
entries were added.
Ten portable entries cover loader preflight, frame/depth/color packets, manual launch,
session lifecycle, the menu model, the overlay's frame pacer, coverage and packaging.
Twelve native entries cover process logging fallback, saved fixture failure diagnostics,
targeted fixture shutdown, window styles/bounds, capture-free observation and three synthetic
GPU paths, capture preparation, ordinary delivery and restricted-policy loader controls, and
the window capture control, in which the overlay captures its own preview window through
Windows.Graphics.Capture and reads the pattern back from the frames. The shutdown regression checks unrelated owned windows, another process's matching
status window, missing windows and exited processes. Cross-builds compile these native controls
but cannot execute them on macOS. Return
`out/windows-x64/verification.txt` and `out/windows-x64/Testing/Temporary/LastTest.log`.

## Floating menu and library controls

- In the simple menu, drag its top strip to each corner; resize both dimensions, close and
  reopen it, and restart the overlay. Position and dimensions should persist. Shrink the game
  viewport: the menu must remain reachable. Change UI scale and check text, scroll areas,
  the close control and resize handles at the smallest supported viewport.
- In Settings choose Light, Charcoal, Midnight and Black, then an accent tile and a custom
  color. Change opacity, text size and Compact rows. Reopen and restart to verify persistence.
  Existing tone values 0, 1 and 2 must retain their dark appearance. Check Advanced view keeps
  its own styling and popup text remains readable in each theme.
- Install a known color-only shader and a depth shader outside the active preset. Start with
  `SkipLoadingDisabledEffects=1`; restart with the add-on and check both appear once the
  **All effects** checkbox is on, dimmed, after the preset's effects. Switch each on independently, edit
  its settings and save/reload the preset; it must then appear with the All chip off. Include
  two techniques with the same name from different files; selecting one must not select the
  other.
- Include a timed technique: it must be available and still time out as ReShade specifies.
  Hidden helpers show dimmed and off. A deliberately broken `.fx` must have a compilation
  diagnostic in Advanced view rather than being counted as a working effect.
- Color capture should report unavailable depth, setup a synthetic test pattern, and the
  hook path only an unvalidated candidate while fresh. Read the full notice from the status
  tooltip. Stale candidates must never report validated depth.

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
the preferences. Recreate/destroy the ReShade runtime and unload the add-on to check for
resource leaks or stale grain views. Simulated texture-creation failure must leave the menu
usable with a diagnostic. Measure before/after UI GPU cost on the Windows host.
