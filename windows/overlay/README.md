# Windows ReShade overlay host

`overlay.exe` without arguments discovers a prepared game through the persistent injector
and remains the rendering process. Open `injector.exe`, open Roblox, then open the overlay
from the same kit. Duplicate opening activates the existing renderer; closing it permits
reopening while capture remains ready. `--pid <PID>` and `--check <PID>` retain diagnostic
attachment/checker modes. The tray's Configure ReShade action opens `overlay.exe --setup`
for the explicit preview. Install ReShade for this executable, choose DirectX 10/11/12,
and configure effects/presets with Home in that preview.

The experimental NVIDIA build uses `eurotrucks2.exe` for this same target and manual
workflow. It does not require ReShade installation. Filename recognition and actual NVIDIA
filter/color/depth output are separate Windows tester controls; no alternate renderer or
NVIDIA runtime code is introduced.

`MSWindowCapture` is the Roblox path ([ADR 0038](../../docs/adr/0038-windows-color-comes-from-window-capture.md)):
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
Desktop duplication has no border but captures whatever is on the monitor, so the overlay
window is excluded from capture while it runs (`WDA_EXCLUDEFROMCAPTURE`, Windows 10 version
2004 and later, which is also its floor). The desktop path has no frame event and wakes the
loop on a 2 ms timer instead; its latency against window capture is unmeasured.
`PRISMSHADE_CAPTURE=window` or `desktop` forces one source. `MSCapturePolicy.h` holds the
mode parsing, attempt order and crop rule as pure functions with native tests.

`MSOverlayFeed` is the hook path: it receives color metadata and raw depth on separate local pipe workers.
`MSOverlayRender` opens the color resource on the advertised adapter, compares actual
metadata and uses bounded keyed-mutex ownership to copy it into a private texture. It
uploads current raw depth candidates into R32 and writes an independent D32 attachment
while drawing color. ReShade's installed runtime processes this HWND-backed swapchain.
A windowless composition swapchain is not used because ReShade registers input against
its native HWND. The official implementation references are in
[REFERENCES.md](../../docs/REFERENCES.md).

The game mode uses layered, transparent, no-activate styles to pass mouse input through.
The window is opaque, with no frame extended into its client area: each draw covers the whole
game frame, and ReShade's effects do not keep the alpha channel at one (a pass that returns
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
permits editing input, and toggles back to game input. Home opens ReShade while editing.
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
capture overlay. DXGI's frame queue is held to one (`frame-queue=1` on the `START` line);
its default of three let frames wait between the overlay and the screen. Display pacing (the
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
not claimed. Depth is an unverified candidate at at most 10 Hz, without camera matrices or
per-color-frame pairing. ReShade depth selection, presentation, input, scene ownership and
Windows execution still require [the tester controls](../TESTING.md).

`prismshade-depth.exe` remains the independent GDI raw-depth viewer. It cannot host ReShade
and is not launched by the manual workflow.
