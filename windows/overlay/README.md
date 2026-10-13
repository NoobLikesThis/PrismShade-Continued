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
through a free-threaded pool the render loop polls. The overlay copies the client area out
of each frame (the client bounds against DWM's extended frame bounds) into the scene
texture and draws without a depth attachment. `overlay.exe --capture-check` is its control:
the preview pattern captured back from this process's own window.

`MSOverlayFeed` is the hook path: it receives color metadata and raw depth on separate local pipe workers.
`MSOverlayRender` opens the color resource on the advertised adapter, compares actual
metadata and uses bounded keyed-mutex ownership to copy it into a private texture. It
uploads current raw depth candidates into R32 and writes an independent D32 attachment
while drawing color. ReShade's installed runtime processes this HWND-backed swapchain.
A windowless composition swapchain is not used because ReShade registers input against
its native HWND. The official implementation references are in
[REFERENCES.md](../../docs/REFERENCES.md).

The game mode uses layered, transparent, no-activate styles to pass mouse input through.
`MSOverlayWindow` selects the foreground process window or largest visible main window,
converts both client corners to screen coordinates and applies borderless bounds without
activation. It tracks game client bounds and hides for focus loss, minimize or stale/unavailable data.
Both current color and depth are required before showing the overlay on the hook path; window
capture needs current color only. Ctrl+Home temporarily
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
The native preview is a graphics control, not a replacement React launcher UI.

Color is the already-composited backbuffer, including game UI. Before-UI effect parity is
not claimed. Depth is an unverified candidate at at most 10 Hz, without camera matrices or
per-color-frame pairing. ReShade depth selection, presentation, input, scene ownership and
Windows execution still require [the tester controls](../TESTING.md).

`prismshade-depth.exe` remains the independent GDI raw-depth viewer. It cannot host ReShade
and is not launched by the manual workflow.
