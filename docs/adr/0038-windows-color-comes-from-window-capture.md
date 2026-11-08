# ADR 0038: Windows color comes from window capture

Status: accepted and implemented 2026-10-13; depth superseded 2026-11-08 (see below)

Date: 2026-10-13

The overlay captured the maximized Roblox window at 1920x1080, cut its 1920x1057 client
area out, drew the PrismShade menu over the game, and switching Effects off and on changed
the live image between the game's raw look and the color effect's. Ambient occlusion,
reflections and depth of field changed nothing, as this decision said they could not.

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
- Depth is not read from the client's own depth buffer, which is not reachable from
  outside. The path for it is described in the update below.
- Capture runs at the game's refresh and adds the latency of one composed frame.
  Measurements belong in the verification record before parity claims.
- `injector.exe` keeps its console, session control and startup registration, selects the
  Roblox window rather than preparing a loader, and never attempts delivery on this path.

## Consequences

- Color effects (color grading, LUTs, sharpening, CAS, bloom, vignette, grain, tone
  mapping) work over Roblox on Windows.
- The overlay cannot read the frame before Roblox draws its UI; Effects over UI stays
  unavailable on Windows ([ADR 0037](0037-the-simple-view-is-the-add-ons-own-window.md)).
- Windows 10 1903 or later is required for Windows.Graphics.Capture; the kit's prerequisite
  check gains that floor.
- The Windows README's architecture section and `windows/TESTING.md` change to describe
  this path, with the remote-thread rejection recorded as the reason.

## Update 2026-11-08: depth is supplied externally

The client's depth buffer is still unreachable, and nothing is loaded into Roblox. Depth is
instead synthesised from what an external reader can see: the camera's combined
world-to-clip matrix, the world's primitive list with positions and sizes, and the render
target size, all read through a handle opened with narrow rights. A CPU rasteriser splats
those world-space points into view-space metres at the game's own viewport size.

The overlay opens `\\.\pipe\PrismShadeDepth-<game pid>` as a client and validates only the
process id in the header, so the producer does not have to be inside the game. On the
capture path the depth feed now starts too, and its frames are uploaded into the texture
ReShade's depth readers sample. `PRISMSHADE_DEPTH=none` is no longer published, because
depth is present.

Consequences of the update:

- MXAO, depth of field, god rays and DisplayDepth now have depth to read on the capture
  path, at the resolution of the splats rather than the game's depth precision.
- The synthesised buffer is point-splat geometry, so silhouettes are approximate and thin
  geometry smaller than a splat can disappear. It is not equivalent to a hardware depth
  buffer and parity is not claimed for it.
- The offsets table (`windows/generated/offsets.h`) is per client build; a Roblox update
  invalidates it and the host refuses to run rather than reading junk.
- `README.md`, `windows/addon/README.md` and the depth rundown no longer describe depth as
  absent on this path.
