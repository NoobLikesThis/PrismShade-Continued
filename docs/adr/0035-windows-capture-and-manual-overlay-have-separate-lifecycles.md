# ADR 0035: Windows capture and manual overlay have separate lifecycles

Status: accepted for implementation; Windows runtime verification pending

Date: 2026-10-08

Supersedes the automatic renderer launch and tray-only status decisions in
[ADR 0033](0033-windows-overlay-starts-automatically-through-explicit-setup.md).
Its graphics transport and depth restrictions remain in force.

## Context

The devs need an obvious testing sequence: keep the injector console open, open Roblox,
then manually open the overlay. The tester's ReShade log shows initialization followed
by exit, without device or swapchain creation. The prior no-argument overlay forwarded
to the injector and exited before its own diagnostics. That path is consistent with the
log, but does not prove why the separately launched renderer was unavailable.

## Decision

Keep a native live console for this testing kit. Mirror the controller log into it and
preserve the tray's setup, logs, quit and startup-removal actions. Explicit initial injector
launch continues to register current-account login startup; login starts capture preparation,
not a renderer. The future product launcher remains React/Tauri.

Separate capture readiness from renderer ownership. Perform one ordinary loading attempt
per retained target identity. The watcher does not launch a renderer. No-argument overlay
launch discovers a prepared session and remains the actual rendering process. Both executable
filename variants use this behavior. Explicit setup, PID attachment and GPU checks remain.

Use a local account/session-specific pipe with a protected account-only DACL, remote-client
rejection, actual peer PID/image checks and retained process creation identities. Protocol
PSC1 version 1 is exactly 72 little-endian bytes with validated operation, stage, error,
flags, identities and reserved bytes. Limit the registry to 16 target sessions. Transfers
are bounded and cancellable; state reporting runs on a worker, outside the rendering loop.
Keep the existing color and depth transport formats unchanged.

Select the most recently focused visible target, or the sole visible target. Ambiguity
requests explicit game focus. Register one renderer per target identity. Duplicate launches
request activation; an exited renderer can be reopened while capture remains prepared.
Request foreground focus once on attachment or deliberate activation and report denial.
Never repeatedly force game focus during normal rendering.

Report Rendering only after fresh imported color and depth, successful presentation and
a shown overlay. Missing data and inactive/minimized windows have explicit waiting/bypass
states. Preserve click-through styles, client-area tracking, depth freshness and vanilla
rendering on failure. Capture/depth algorithms and camera validity are unchanged.

Closing Roblox closes its renderer and returns the controller to waiting. Controller
shutdown requests renderer closure and capture stop, without terminating Roblox. A manual
renderer watches controller liveness and closes on controller exit or sustained connection
loss. Diagnostic child jobs contain only explicitly created diagnostic renderers.

Initialize timestamped, PID-tagged diagnostics before mode dispatch. Prefer the kit's logs
folder, falling back to LOCALAPPDATA/PrismShade/Logs. Mirror loader output and surface worker
exceptions, process selection, pipe, graphics initialization, presentation and shutdown
failures. A loader return status is distinct from Windows error/HRESULT values in its
underlying diagnostic lines. Keep ReShade diagnostics alongside PrismShade evidence.

## Verification and consequences

Portable controls cover the protocol, manual selection, ambiguity, duplicate activation,
renderer restart, PID creation identity and shutdown. Native logging controls exercise
writable, fallback and unavailable destinations. A separate Windows GPU fixture prepares
capture, launches the renderer separately, validates known color/raw/D32 depth and absent
depth, then checks duplicate launch, reopening and controller shutdown while the host lives.

These native controls require Windows execution. Cross-compilation establishes architecture
and linkability only. Console persistence, foreground permission, actual click-through,
resize/minimize/restore, ReShade output and NVIDIA filters remain tester gates. Windows
imposes bounded console-close cleanup time; blocked platform loading/shutdown needs runtime
evidence. Scene depth remains an unpaired candidate, with no inferred camera or direction.
The macOS renderer, launch boundary and parameter ABI are unaffected by this Windows change.
