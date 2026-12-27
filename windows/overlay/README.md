# Windows PrismShade overlay host

> **Current version (2026-12-20, `new-engine` @ `060cb4e`).** On the supported path the
> launcher starts the overlay; the mapped client stub (`graphics_cache.dll`) publishes
> client colour and paired depth through the bridge page, and the overlay imports that
> pair, hosts the own D3D11 engine (`PrismShadeEngine.dll` / kit `dxgi.dll`) and calls
> `PrismShade.addon`'s menu host. No installed PrismShade or ReShade runtime is used.
> The window-capture material and the "PrismShade's installed runtime processes this
> swapchain" descriptions below are the earlier path; window capture is now only a
> fallback colour source. The own-engine manual post-FX frame-generation path
> (`PrismShadeDrawFrameTo` into two processed targets) replaces the old add-on
> `render_effects` flow. See
> [docs/ARCHITECTURE-2026-12-19-new-engine.md](../../docs/ARCHITECTURE-2026-12-19-new-engine.md).

`overlay.exe` without arguments discovers a prepared game through the persistent injector
and remains the rendering process. Open `injector.exe`, open Roblox, then open the overlay
from the same kit. Duplicate opening activates the existing renderer; closing it permits
reopening while capture remains ready. `--pid <PID>` and `--check <PID>` retain diagnostic
attachment/checker modes. The tray's Configure PrismShade action opens `overlay.exe --setup`
for the explicit preview; the preview uses the own engine/menu, so no installed PrismShade
is needed.

The experimental NVIDIA build uses `eurotrucks2.exe` for this same target and manual
workflow. It does not require PrismShade installation. Filename recognition and actual NVIDIA
filter/color/depth output are separate Windows tester controls; no alternate renderer or
NVIDIA runtime code is introduced.

`MSWindowCapture` is the legacy fallback Roblox colour path ([ADR 0038](../../docs/adr/0038-windows-color-comes-from-window-capture.md)):
one Windows.Graphics.Capture session over the game window, created through the WinRT
activation factories bound at run time, delivering frames on the overlay's own D3D11 device
through a free-threaded pool. The pool's `FrameArrived` handler sets an event the render loop
waits on, and the loop takes the newest frame and closes any older one unseen, since the pool
hands frames over oldest first (WebRTC's capturer flushes it for the same reason, and Magpie
drains it the same way). On Windows 11 24H2 the session asks for 1 ms between frames, without
which capture stops at 60 frames a second; the `CAPTURE started` line records
`interval-lowered` and `frame-event`. The overlay copies the client area out of each frame
(the client bounds against DWM's extended frame bounds) into the scene texture and draws
without a depth attachment. `overlay.exe --capture-check` is its control: the preview pattern
captured back from this process's own window.

`MSOverlayCapture` chooses the capture source ([ADR 0040](../../docs/adr/0040-windows-10-capture-without-a-border-uses-desktop-duplication.md)).
Both sources implement `CaptureSource`. Automatic mode starts window capture only where it
can run without the capture border, which is checked before capture begins; otherwise it
starts `MSDesktopCapture`, which duplicates the monitor that shows the game and copies the
client area out of it, then window capture with its border as the last resort.
Desktop duplication has no border but captures whatever is on the monitor. The overlay is
excluded from capture only while our own capture (window or desktop fallback) is active
(`WDA_EXCLUDEFROMCAPTURE`, Windows 10 version 2004 and later, which is also its floor): the
host calls `set_capture_exclusion(capture.active())` each pass and logs
`CAPTURE overlay-excluded=0/1`, and `DesktopCapture` saves the window's previous affinity
and restores it on stop instead of forcing `WDA_NONE`. Normal sessions start capturable, so
Snipping Tool, PrintScreen, display capture and screenshare show the shader output and the
menu. Known limitation: window/game capture of the Roblox window still sees the raw game
because the overlay is a separate top-level window; full-screen/display capture and direct
overlay-window capture (if listed) show the shaders. The desktop path has no frame event and
woke the loop on a 2 ms timer historically; current `kPollMilliseconds` is 8 (~125
wakeups/s). Its latency against window capture is unmeasured.
`PRISMSHADE_CAPTURE=window` or `desktop` forces one source. `MSCapturePolicy.h` holds the
mode parsing, attempt order and crop rule as pure functions with native tests.

`MSOverlayFeed` reads the bridge page (`MSBridgeLayout.h`) for client colour and paired
depth (`%TEMP%\prismshade-bridge-<pid>.txt` names the page; optional queue depth 4), and
retains the older pipe/depth workers and capture fallback. `MSOverlayRender` opens the
paired colour slot and its `kColourDepthHandle` depth slot on the advertised adapter,
holds the colour keyed mutex only for the raw/final pass, samples both colour and paired
depth, and writes the resampled depth into `outputDepth_` for the engine. The own engine
module and `PrismShade.addon` process/draw the HWND-backed swapchain. A windowless
composition swapchain is not used because the menu registers input against the overlay's
native HWND. The official implementation references are in
[REFERENCES.md](../../docs/REFERENCES.md).

The game mode uses layered, transparent, no-activate styles to pass mouse input through.
The window is opaque, with no frame extended into its client area: each draw covers the whole
game frame, and PrismShade's effects do not keep the alpha channel at one (a pass that returns
three components leaves it undefined, as FakeHDR's does). With DWM honoring per-pixel alpha,
as it did while the window extended its frame, the live game showed through under the
shaded frame, a frame ahead of it, as a ghost of everything that moved.
`MSOverlayWindow` selects the foreground process window or largest visible main window,
converts both client corners to screen coordinates and applies borderless bounds without
activation. It tracks game client bounds and hides for focus loss, minimize or stale/unavailable data.
Both current color and depth are required before showing the overlay on the hook path; window
capture needs current color only. The input switch, registered as hotkey `OverlayInputHotkey`
only while the window is shown (Ctrl+Home until the add-on posts `OverlayMessage` with
its overlay key, or with no chord for its on-screen button), temporarily
permits editing input, and toggles back to game input. Home opens PrismShade while editing.
Hiding restores click-through, so a hidden window never takes input it cannot show, but the
person's choice outlives it: a menu left open comes back when the overlay does, without
taking focus. The editing shortcut is ignored while the game is inactive.
A foreground window that is cloaked, hidden or without area is not a window the person
switched to: Windows 11 keeps `SearchHost.exe` and other UWP hosts prelaunched as cloaked
CoreWindows that take the foreground without appearing. `window_shown_to_user` reports
that, the render loop and the shortcut both read it, and the overlay log names the
foreground it ignores.
Resize hides the overlay until a new frame has been drawn, preventing a blank resize surface.
`MSFramePacer` decides on each loop pass whether to draw, from the pacing the add-on posts as
`OverlayFramePacing` in `OverlayMessage`. On the window capture path the loop sleeps until a
frame arrives, a message comes in or the next draw is due (on a high-resolution waitable
timer), draws a new frame at once and presents it without waiting for the refresh, so DWM
shows it at its next composition: one composed frame after Roblox's own, the floor for a
capture overlay. DXGI's frame queue is held to two (`frame-queue=2` on the `START` line);
one serialised the frame-generation pair and made Present block, while the default of three
let more frames wait between the overlay and the screen. Display pacing (the
default) draws every arriving frame and, while none arrives, once per refresh of the display
showing Roblox (the `PACING refresh` line); a draw without a frame waits half a refresh past
its interval after one with a frame, so it does not land just before the next. Match pacing
draws arriving frames and at least every 0.1 s. A limit draws an arriving frame at once or
skips it, from an allowance earned at the limit's rate (held to the display's) that carries
up to half a draw over, so frames that arrive unevenly at the limit's rate are each drawn as
they arrive and none is shown late. The hook path presents on the refresh as before, and a
pass there that does not draw calls `DwmFlush`. A window about to be shown is drawn first,
and the preview and `--check` always draw. `OverlayCounters` returns the address of
the window's `OverlayFrameCounters`: the target process and the count of captured frames,
which the add-on, in the same process, reads for Roblox's frame rate. The overlay log carries
a `PACING` line for each change.
The native preview is a graphics control, not a replacement React launcher UI.

Color is the already-composited backbuffer, including game UI. Before-UI effect parity is
not claimed. On the client-colour path, depth is paired with the colour frame; client
colour never falls back to live shared depth, and a zero paired-depth handle clears the
binding. The fallback capture/shared-depth path is historical for the old candidate flow;
when no depth is available the draw keeps a cleared far plane. PrismShade depth selection,
presentation, input, scene ownership and Windows execution still require
[the tester controls](../TESTING.md).

## Current after 2026-12-14 performance fix pass

- **Pacing.** The bridge reader waits on stopped+timer with a high-resolution waitable
  timer. The refresh interval is set on all colour paths so display pacing no longer
  draws or calls `Present(0,0)` on skipped passes; `drawRegardless` includes editing and
  `menuOpen`. `presented_` is set only after a successful `Present`. A target-window
  poll runs about every 200 ms and the hotkey poll about 60 Hz.
- **Cached Win32 state.** `PRISMSHADE_UI_SCALE` is read only when changed. Alignment is
  recomputed only when needed and invalidated by `WM_*` display/DPI/move/size/DWM
  messages. `GetClientRect`/DPI logging runs only inside the 1 Hz block. The
  unconditional full-frame render-target clear is removed.
- **Client colour and depth.** Client colour uses paired depth only (never the live
  shared depth surface); `pairedDepthHandle` 0 clears it, and stale paired pointers are
  reset on generation/session change and on a key-busy import. The draw's depth binding is
  `pairedDepthSrv_` for client colour regardless of legacy shared-depth readiness
  (`keepDepth` masks the SV_Depth write when no binding is present). `depth_shader_view`
  returns `outputDepthSrv_` on the client-colour path. The capture-fallback shared-depth
  held/driver block runs only when not on client colour and treats plain shared depth as
  held without a key wait. Thumbnail fallback reads are skipped while GPU shared depth is
  live.
- **Frame generation and output scaling.** `previousColor_` is created, copied and bound
  only when frame generation is enabled, with format/size checks and lazy ensure
  (`ensure_previous_color` does not clobber `lastResult_`); interpolated present uses
  `depthKeepState_` (keeps previous depth). Output scaling is sharpen-only at the game
  window's resolution: `MSOverlayRender::resize` keeps the swapchain and window at the
  client size and turns on the existing 5-tap sharpening pass when requested
  `outputHeight` is non-zero (`p1080` or `p1440` both enable the 5-tap sharpen at the
  window's native resolution; off/0 disables it). This
  removes the 1.78× PrismShade effect pixel cost, oversize overlay composition, 2560×1440 →
  1080p Present stretch and menu UI rescale. `set_source_size` is recomputed at the end of
  `resize`, clearing stale scale flags. Colour and depth remain resampled together at the
  same UVs into `outputDepth_` (same size as colour / PrismShade `DEPTH`), and
  `read_frame` records depth with colour's dimensions under output height.
  `PRISMSHADE_UI_SCALE` is derived from the renderer's actual `present_size` and normally
  cleared (the add-on falls back to 1.0). Upscale (5-tap unsharp) and downscale (4-tap box)
  branches are mutually exclusive. Frame generation remains an independent feature:
  each newly imported client frame gets an interpolated Present before its real one
  (2× client rate: 240 fps on a 120 fps client, with higher-refresh displays taking the
  full stream). An idle draw of a frame already presented is not duplicated
  (`frame-gen-now=0` only for a draw that did not interpolate). On the current own-engine
  path, when frame generation is on and `PrismShadeEngine.dll` exports
  `PrismShadeDrawFrameTo`, the overlay draws the raw client scene plus paired depth into
  a post-FX texture, releases the client colour key, and calls `PrismShadeDrawFrameTo`
  so the engine chain runs once in place there; the frame-generation cross-fade and
  final output pass then read the two processed frames with depth disabled, and duplicate
  menu/idle draws reuse the last processed frame. With frame generation off, or when
  `PrismShadeDrawFrameTo` is unavailable, `PrismShadeDrawFrame` runs the chain once on the
  swapchain back buffer (and draws the menu); with a frame entry attached but the manual
  post-FX targets unavailable, interpolation is skipped to keep colour/depth paired.
  The legacy `FX runs=/delta=` log field and its optional `PrismShadeAddonEffectsRuns`
  lookup were removed in the optimisation pass (the current add-on exports only
  `PrismShadeMenu*`). The 2026-12-14
  pass's live measurements below were for the previous ReShade-hosted path; the
  2026-12-19 manual path has an offscreen control (`prismshade_overlay_manual`) and no
  recorded live measurement here.
- **Diagnostics and logging.** `BRIDGE` GPU-handle and `DEPTH` status/source logs are
  rate-limited to at most 1 Hz in steady state; state changes log immediately and every
  field/transition is kept. The live capture check showed
  `SYNC depth=colour=120/s seen=120/s lag-binds=0 src=present`, `present=119-120fps`,
  draw 0.4-0.5 ms, GPU overlay ~28-30% versus ~41% before, and overlay log a few KB/min.
  `PrismShade.plog` stayed ~10 KB in a 20 s session; logs are append-only sealed and
  rotate at 64 MiB (see the hardening summary). `PRISMSHADE_DEPTH_DIAG` is not effective
  on the patchom route.
- **Screenshots.** The host ensures `PrismShadeEngine.ini` carries `[SCREENSHOT] SavePath=%USERPROFILE%\Pictures\PrismShade`
  (the previously ignored `ScreenshotPath` key is fixed); PrismShade's default screenshot key
  is PrintScreen. With the overlay capturable outside our own capture, external screenshots
  and display capture include the shader output and menu.

Depth under dynamic resolution: the stub hooks the live `ID3D11DeviceContext`
`RSSetViewports` slot (44) from the host, records the viewport against the depth view bound
at the time, and publishes it beside each colour/depth pair in `kSceneViewport`. The
overlay resamples the shared depth through that sub-rect (`depthRect` in `pixelDepthOnly_`),
so a temporarily reduced scene viewport after a graphics-quality change does not leave depth
in the top-left corner of a full-size target.

## Current D3D12 Interop, DXR 1.1 & 2026-12-25 Performance Overhaul

- **D3D12 Interop Presenter (`MSInteropPresenter`):** Bridges the D3D11 overlay to a D3D12
  swapchain via a 3-slot shared ring (`colour`, `ui`, `mv`, `depth`) to drive NVIDIA
  DLSS-G / DLAA / DLSS, AMD FidelityFX FSR 3.1 frame generation & upscaling, and DXR 1.1
  hardware ray tracing (`MSRayTracing`). `dlaaOutput_` and standalone RT/DLAA targets
  (`standalone_.out`, `rtLayer`, `rtGiLayer`) are allocated lazily only for active features.
- **Under-UI Fast Paths (`MSOverlayRender`):**
  - `resample_scene_depth()` takes a direct GPU DMA `CopyResource`/`CopySubresourceRegion`
    when depth is 1:1 full-rect (0 shader passes, 0 colour traffic) and falls back to a
    depth-only pixel shader (`OMSetRenderTargets(0, nullptr, outputDepthView_)`) under DRS,
    completely removing `sceneScratch_` (-8.3 MB VRAM, -16.6 MB/frame colour traffic).
  - Under-UI + Interop draws directly into the interop ring slot in one pass (no
    `postFxTexture_` hop, -16.6 MB VRAM and -16.6 MB/frame).
  - Motion-vector generation (`render_motion_vectors()` and `prepare_under_ui_motion()`) is
    gated on actual active consumers (`mvDebug`, DLAA/upscale, active FG, or FX `MOTION`),
    and projection-reprojection matrices are pre-multiplied on the CPU.
- **Zero-Cost Idle UI (`MSMenuHost` + `MSOverlayRender` + `MSInteropPresenter`):**
  `MSMenuHost` caches up to 4 backbuffer RTVs (eliminating 120–240 `CreateRenderTargetView`
  calls/sec across the 3 rotating `ui11` slots) and exits early when `TotalVtxCount == 0`.
  `OverlayRender::draw_menu_to_ui()` tracks per-slot cleanliness (`uiSlotClean_[3]`) and
  queries `PrismShadeHasMenuContent()` so closed-menu frames skip both `ClearRenderTargetView`
  and D3D12 `ui.Load` (-16.6 MB/frame).
- **Coalesced Bridge Feed (`MSOverlayFeed`):** `receive_bridge()` reads `kGpuHandle` through
  `kUnderUiScene` in a single 2,328-byte `ReadProcessMemory` snapshot (1 syscall idle, 2
  tear-checked syscalls on frame change instead of 4–17), `camera()` uses 2 coalesced reads
  instead of 5, and legacy pipe workers back off to 2 s while client colour is live.
- **DXR 1.1 Optimizations (`MSRayTracing`):** Lazily allocates reflection vs GI/AO history
  buffers (-38.3 MB VRAM in reflection-only `qUINT_ssr` mode), removes the legacy 3D voxel
  clipmap, precompiles all 12 SM 6.5 DXIL shaders offline (including 4 `DENOISE_MODE`
  permutations + `ComputeSkyProbeRing` 65,536× ring-fetch reduction + fused `BuildDepthMesh`
  with `float3` vertices and NaN Inactive Primitives + `7×7` half-res GI/AO LDS cache),
  caches static D3D12 descriptors per slot, and overlaps BLAS/TLAS builds with sky/keyframe
  passes (init `863–1,821 ms -> 33–36 ms`).
- **2026-12-27 Ultimate Engine Optimisation Overhaul:**
  - All upscale modes (`NativeAA`, `Quality`, `Balanced`, `Performance`, `UltraPerformance`,
    `Supersample`) fuse with Hardware DXR in a single D3D12 submission (`MSInteropPresenter`),
    writing non-SS standalone/layer-only upscaling directly to `standalone_.out` UAV.
  - Closed-menu 1:1 present takes a DMA `CopyResource` fast-path (`PASS_PRESENT -48%`),
    Streamline DLSS/DLSS-G options are cached per viewport, `OverlayRender` caches 4-slot
    SRV/RTV views for BGRA8/RGB10A2 scenes, and `previousDepth_` is allocated lazily.
  - `MSWeatherSystem` loads 5 precompiled `/O3` SM 5.0 DXBC shaders (`MSWeatherDxbc.h` built
    from `windows/overlay/shaders/MSWeather.hlsl` via `tools/gen_weather_dxbc.py`, init
    `2,028 ms -> 0.7 ms`), fuses Post-FX quad + 3D particles into one state guard & CB
    upload, and uses incremental camera-relative normal reconstruction and pre-flutter
    particle culling.
  - `MSOverlayFeed` caches tear-checked camera snapshots from `receive_bridge()` (0 render-
    thread `ReadProcessMemory` syscalls) and wakes instantly on `set_scene_done()` via
    `bridgeWakeEvent_` (`<10 µs` Under-UI handoff); `MSMotionVectors` uses an exact
    analytical 3×3 cofactor inverse for `inv(V)*inv(P)`.
  - See [docs/ENGINE_OPTIMISATION_AUDIT.md](../../docs/ENGINE_OPTIMISATION_AUDIT.md) and
    [docs/PERFORMANCE_AUDIT.md](../../docs/PERFORMANCE_AUDIT.md).

`prismshade-depth.exe` remains the independent GDI raw-depth viewer. It cannot host PrismShade
and is not launched by the manual workflow.
