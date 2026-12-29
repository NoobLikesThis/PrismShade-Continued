# ADR 0033: Windows overlay starts automatically through explicit setup

Status: accepted for implementation; Windows runtime verification pending

Date: 2026-10-07

Extends [ADR 0032](0032-windows-depth-test-uses-standard-loading-and-cpu-readback.md).

## Context

The devs requested the Maxey's Visuals-style workflow: install ReShade for `overlay.exe`,
choose settings once, then have `injector.exe` automate runtime delivery, connection and
click-through presentation each time Roblox opens. The referenced Discord setup is no
longer publicly accessible; its implementation is not assumed or copied.

The earlier GDI viewer cannot host ReShade effects. The earlier explicit-PID workflow
does not meet the requested ordinary-play behavior. Automatic loading changes the Windows
launch boundary intentionally and must remain visible, removable and separate from graphics.

## Decision

Use a visible tray controller named `injector.exe`. Its explicit initial run registers
`PrismShadeWindows` under the current account's Run key, pointing to `injector.exe --watch`.
The watcher itself does not rewrite this registration. Uninstall or the tray disable action
removes it and requests shutdown. Inactive/uninstalled tooling preserves vanilla launch;
macOS launch behavior does not change.

Poll Roblox processes and visible windows, retain process handles/creation identity, perform
one standard loading attempt per session, then launch an owned `overlay.exe` child. Validate
creation identity again on the actual delivery handle to reject PID reuse. Singleton and
per-target reservations prevent overlapping controllers. Shutdown requests capture stop and
joins workers. Failed loading reports its error without a fallback.

**Amended for the depth host.** The controller now owns one `KILL_ON_JOB_CLOSE` job that
the adopted client joins (`TARGET kill-on-exit pid=…`). Closing, crashing or quitting the
controller therefore ends that client, which the operator asked for by name: a client left
running with a flipped context table and no owner cannot be cleaned up afterwards, and the
earlier overlay-only job left exactly that state behind. Adoption is best-effort — a client
Windows refuses to nest keeps running and the refusal is logged with its error code.

Export single-sample RGBA8/BGRA8 presented color through a shared keyed-mutex texture.
Metadata uses the existing PSWF frame codec with an additional transport capture timestamp
on a dedicated local color pipe. The consumer opens on the advertised adapter, validates
the descriptor and returns ownership after copying to a private texture. Producer acquisition
is nonblocking; no graphics callback waits for pipe I/O. Reconnection creates a new session
and resource generation. Color includes already-composited Roblox UI.

Keep raw candidate depth on its separate bounded CPU pipe. The D3D11 overlay writes current
raw samples into its own D32 attachment while drawing received color. Installed ReShade
supplies the actual FX runtime and settings UI. Use an HWND-backed swapchain because the
upstream runtime registers input against the native window. The standalone preview supports
one-time configuration; presets/INI files are preserved across automatic launches.

Use layered/transparent/no-activate styles in game mode. Track client bounds, hide on focus
loss/minimize and hide when either required stream is unavailable/stale. Ctrl+Home enables
editing input and returns to click-through; Home is ReShade's configured/default menu key.
The native preview and tray are platform controls, not a new launcher settings UI; a future
launcher continues to use React/Tauri.

## Verification and limits

Portable color controls reject malformed metadata, missing ownership and stale/future
capture times. The new synthetic control invokes the actual automatic controller entry,
verifies GPU color and raw-depth values, reads back the overlay's generated D32 values,
then requires an absent-depth frame and clean controller shutdown. It does not register
startup or exercise real Roblox polling. Both synthetic GPU controls remain Windows gates.

Cross-compilation establishes PE architecture and linkability, not Windows/ReShade support.
Startup registration/removal, process polling, click-through, focus/DPI/resize, monitor
changes and actual effects require Windows evidence. HDR color, MSAA depth, deferred/indirect
draws, multiple swapchains, exclusive full screen, camera extraction and frame-paired depth
remain unimplemented or unverified. Raw candidate depth is not authoritative geometry;
ReShade direction/projection settings require explicit visual validation by the devs.
