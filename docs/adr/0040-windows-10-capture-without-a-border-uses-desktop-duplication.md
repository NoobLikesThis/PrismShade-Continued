# ADR 0040: Windows 10 capture without a border uses desktop duplication

Status: accepted; built and compiled for x86-64 with the cross toolchain, the policy logic
tested natively; the desktop path has not run on Windows hardware. Amended 2026-12-14:
overlay capture exclusion applies only while our own capture is active, not for a whole
session; normal sessions stay capturable.

Date: 2026-10-16

Amends the capture method of [ADR 0038](0038-windows-color-comes-from-window-capture.md).
ADR 0038 stands for everything else: nothing is loaded into Roblox, depth is not
available, and window capture remains the preferred path.

## Context

ADR 0038 takes the game's frame through Windows.Graphics.Capture of the Roblox window.
Windows draws a colored border around a window that is being captured. A session turns it
off with `IsBorderRequired = false`, which exists from Windows 10 version 2104 (build
20348), which the Windows 10 desktop releases (builds 19041 to 19045) predate. The overlay
asks for no border and logs whether the request was accepted; the devs report a yellow line
around Roblox on Windows 10.

Microsoft's page for the property also says that the system disables the border only after
the user consents through `GraphicsCaptureAccess.RequestAccessAsync`, and that when access
is denied "setting this property to false will succeed, but the value will be ignored".
The overlay has no package manifest and makes no such request, so on Windows 11 a
`border-removed=1` line records that the call succeeded, not that no border was drawn.
That is unverified here and stays a tester observation.

The frame still has to come from outside Roblox's process (ADR 0038). The two ways that
draw no border on Windows 10 are desktop duplication and copying the window's pixels with
GDI. GDI cannot keep up with a game and often returns black for GPU-composited windows.
Desktop duplication returns the composed monitor image on the GPU.

A monitor's frame holds whatever is on screen, the overlay included. While the overlay
runs its own capture, it would shade its own output. `SetWindowDisplayAffinity` with
`WDA_EXCLUDEFROMCAPTURE` leaves a window out of captures. Microsoft documents it from
Windows 10 version 2004 (build 19041) and says that on earlier versions it "will behave as
if WDA_MONITOR is applied", which shows the window as a black rectangle in the capture.
Exclusion is applied only while our own capture (window or desktop fallback) is active:
normal sessions stay capturable so Snipping Tool, PrintScreen, display capture and
screenshare show the shader output and menu.

## Decision

- The overlay owns two capture sources behind one interface (`CaptureSource`):
  `WindowCapture`, unchanged in mechanism, and `DesktopCapture`, new. A selector,
  `OverlayCapture`, starts the first that applies and the render loop sees one source.
- Automatic mode, the default, tries in order:
  1. window capture, requiring that the border can be turned off. The requirement is
     checked before `StartCapture`, so a refused request draws no border at all;
  2. desktop capture, which draws none;
  3. window capture with its border, so the overlay still runs where neither of the
     others works.
  One refusal of the first ends further attempts at it for that run.
- Windows 11 therefore behaves as before. Windows 10 build 19041 and later takes the
  desktop path. Older Windows 10 keeps window capture with its border, which Microsoft's
  API cannot remove there, and the log says so.
- `DesktopCapture` duplicates the output that shows the game, on the overlay's own device,
  and copies the game's client area into a texture of its own before releasing the frame.
  It asks for an eight-bit format, so an HDR desktop is converted down.
  It sets `WDA_EXCLUDEFROMCAPTURE` on the overlay window while its capture runs, checks
  that it took effect, saves the previous display affinity and restores it on stop rather
  than forcing `WDA_NONE`. The host also calls `set_capture_exclusion(capture.active())`
  each pass and logs `CAPTURE overlay-excluded=0/1`, so sessions are not excluded at
  startup. The desktop path refuses to start below build 19041 and where the exclusion
  does not take.
- It follows the game across monitors by reopening the duplication, and it reopens after
  a lost duplication. A client area that is not wholly on one monitor yields no frames
  rather than a clipped one, since the overlay is sized to the whole client area.
- `PRISMSHADE_CAPTURE` set to `window` or `desktop` forces one source for support
  and measurement. Any other value, or none, is automatic.
- The `CAPTURE started` log line names the backend that ran.

## Consequences

- Windows 10 draws no capture border on the desktop path. No Windows 10 hardware has run
  it yet; the claim is untested until a tester's log shows `backend=desktop`.
- While our own capture is active (including the desktop path and window capture
  fallback), the overlay window is excluded from captures of the screen so it does not
  shade its own output. Normal sessions (with no active capture, e.g. client colour live)
  are capturable: Snipping Tool, PrintScreen, display capture and screenshare show the
  shader output and menu. Known limitation: window/game capture of the Roblox window still
  sees the raw game because the overlay is a separate top-level window; full-screen/display
  capture and direct overlay window capture (if listed) show the shaders when the overlay
  is capturable.
- Desktop duplication has no frame event. The overlay wakes on an 8 ms timer
  (`kPollMilliseconds`, ~125 wakeups/s; historically 2 ms) and asks for a frame without
  waiting, which costs wakeups and may add up to that period of latency over window
  capture. It has not been measured.
- Desktop duplication needs the monitor on the adapter the overlay renders on, at most
  four duplicating processes, and an upright monitor. A machine whose monitor hangs on the
  other adapter, such as a laptop whose display is wired to the integrated one, falls back to
  window capture with its border.
- The game must be visible: another window over Roblox, or a notification, is in the frame.
  The overlay already hides when Roblox loses focus.
- Depth stays unavailable on both paths.
