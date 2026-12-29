# ADR 0032: Windows depth test uses standard loading and CPU readback

Status: accepted for diagnostic implementation; Windows execution unverified

Date: 2026-10-07

Supersedes the diagnostic startup/shutdown proposal in
[ADR 0031](0031-windows-runtime-loading-needs-an-explicit-validated-boundary.md).
The proposed real-client acceptance gates remain unfulfilled.

## Context

The devs have a Windows tester and need an executable depth diagnostic increment.
The foundation's GPU metadata codec alone cannot demonstrate pixels reaching another
process. Partner source remains reference material. No Windows scene/depth behavior
has been reproduced by the devs, so a diagnostic candidate must not become effect geometry.

## Decision

Use an ordinary LoadLibrary-based x64 injector with explicit runtime start/stop exports.
`DllMain` only records the module handle. No module stomping or integrity-specific loading
is imported. A failed standard load reports its error without a fallback. An ordinary
Roblox launch remains vanilla. Rendering remains independent of delivery mechanics.

Use MinHook to observe immediate-context D3D11 draws and Present. Rank attachment candidates
by observed draw vertices and compatible dimensions. Support raw single-sample depth
through a three-slot typeless staging ring with nonblocking Map, at most 10 captures per
second. Reject unresolved MSAA. Descriptor changes rebuild resources; the diagnostic
readback and CPU conversion costs still require Windows measurement.

Publish floats through a bounded local named pipe on a worker, using a separate `PSDP`
header and latest-frame mailbox. This does not implement or reinterpret the foundation's
`PSWF` GPU handle contract. A topmost GDI window displays raw depth and clears stale,
disconnected or unavailable data. There is no color compositing, camera extraction or FX
renderer in this increment.

Stop disables observation, joins the pipe worker and releases capture resources. Keep
the DLL pinned and trampolines allocated until process exit so callbacks already in flight
cannot use unloaded code. Repeated active starts are idempotent. Unloading a live runtime
is no longer an acceptance requirement of this diagnostic path.

## Verification and consequences

Portable packet controls and repository coverage run on macOS. MinGW-w64 cross-compiles
the four AMD64 PE32+ binaries with strict first-party warnings. A packaged synthetic host
uses the actual injector twice, verifies depth values 0.2/0.8 in the external checker,
removes depth and requires an absent-depth packet, then requests stop. This control is
implemented but must run on Windows before any runtime success claim.

Windows/MSVC/PowerShell execution and Roblox standard loading remain unverified. Scene
ownership, viewport alignment, depth direction, camera state, MSAA resolve, multiple
swapchains and presentation transitions require independent positive controls. The
diagnostic path enables no depth-dependent effects and does not change the macOS renderer,
parameter ABI or React/Tauri launcher. See [TESTING.md](../../windows/TESTING.md).
