# ADR 0038: Windows color comes from window capture

Status: accepted, implemented and verified over the official client on 2026-10-13

Date: 2026-10-13

The overlay captured the maximized Roblox window at 1920x1080, cut its 1920x1057 client
area out, drew the PrismShade menu over the game, and switching Effects off and on changed
the live image between the game's raw look and the color effect's. Ambient occlusion,
reflections and depth of field changed nothing, as this decision says they cannot.

## Context

The Windows capture path loads `PrismShadeRuntime.dll` into the Roblox client with the
standard loader, hooks Present and the draw calls there, and publishes the presented color
through a keyed-mutex texture and raw depth through a pipe to `overlay.exe`
([ADR 0032](0032-windows-depth-test-uses-standard-loading-and-cpu-readback.md),
[ADR 0035](0035-windows-capture-and-manual-overlay-have-separate-lifecycles.md)). Every
control of that path passes against the kit's synthetic host.

Against the stock client it does not get in. On 2026-10-08 (tester, macOS playbook) and
again on 2026-10-13 (the official `RobloxPlayerBeta.exe`, PID 98596, started without a
bootstrapper, this kit) the remote library thread
ended with `0xC000071C`, `STATUS_INVALID_THREAD`, before `LoadLibraryW` ran: `LoadLibraryW`
returns a module handle, never a status, and no module was observed afterwards. The module
snapshots needed no retries, so the race retried since 2026-10-13 was not the cause. Roblox
stayed open both times. Roblox's process rejects remote-thread delivery; that is what its
anti-cheat is for, the project's rules allow no alternative loader on failure, and none is
to be built around an anti-cheat.

What a topmost, click-through overlay over Roblox then needs is the game's frame from
outside its process. Windows.Graphics.Capture captures one window's composed surface, on
the GPU, whether or not another window covers it; it is the mechanism of OBS's and the
Xbox Game Bar's window capture. The Windows README rules out desktop capture because an
overlay that captures the screen captures itself; window capture of the Roblox window
alone has no such loop.

## Decision

- `overlay.exe` takes the Roblox client's frame through Windows.Graphics.Capture of that
  window, into the D3D11 texture ReShade already observes, and presents it in the window
  it already has: topmost, tool-window, layered, click-through until Ctrl+Home, sized to
  the client area, hidden on minimize and focus loss. Nothing is loaded into Roblox.
- Depth is not available from outside the process. The overlay publishes no depth
  attachment on this path; effects that read depth draw nothing useful, and the kit's
  instructions say so. The raw-depth diagnostics and the hook runtime stay in the tree for
  a client that accepts loading, and the controller records which path a session used.
- Capture runs at the game's refresh and adds the latency of one composed frame.
  Measurements belong in the verification record before parity claims.
- `injector.exe` keeps its console, session control and startup registration, selects the
  Roblox window rather than preparing a loader, and never attempts delivery on this path.

## Consequences

- Color effects (color grading, LUTs, sharpening, CAS, bloom, vignette, grain, tone
  mapping) work over Roblox on Windows. MXAO, depth of field, god rays, DisplayDepth and
  every other depth reader do not, and macOS parity for them is not claimed.
- The overlay cannot read the frame before Roblox draws its UI; Effects over UI stays
  unavailable on Windows ([ADR 0037](0037-the-simple-view-is-the-add-ons-own-window.md)).
- Windows 10 1903 or later is required for Windows.Graphics.Capture; the kit's prerequisite
  check gains that floor.
- The Windows README's architecture section and `windows/TESTING.md` change to describe
  this path, with the remote-thread rejection recorded as the reason.
