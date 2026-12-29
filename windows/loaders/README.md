# Windows runtime loading boundary

> **Current version (2026-12-20, `new-engine` @ `060cb4e`).** The supported launcher
> path is the manual map in `MSManualMap.cpp`: `mapdisguised` + `patchom` into the client
> (see [docs/ARCHITECTURE-2026-12-19-new-engine.md](../../docs/ARCHITECTURE-2026-12-19-new-engine.md)).
> On that route the injector stages through a private-DACL, high-integrity-label handoff
> rather than a world-readable temp file; every PE structure is bounds-checked against
> `SizeOfImage` and the file size and fails closed; TLS is installed; per-pid caches are
> keyed by pid and process creation time; and the `NtCreateSection` syscall number is read
> from the on-disk ntdll, not hard-coded. The standard-LoadLibrary description below is the
> older explicit-load route, still used by the synthetic controls and `--hook-capture`.

`prismshade-injector.exe {start|stop} <x64 PID> <absolute DLL path>` uses normal Windows
DLL loading and explicit `prism_runtime_start` / `prism_runtime_stop` exports. It validates
target architecture and DLL exports, locates the remote Windows loader module independently
of local ASLR addresses, and verifies the exact DLL path in the target module list.
On Windows 11 the process-machine query distinguishes an emulated AMD64 process from
native ARM64; older systems fall back only to an unambiguous native AMD64 result.
Before start, observed dynamic-code and binary-signature restrictions can decline delivery.
The injector never changes target mitigations. Stop remains available for cleanup.
Remote thread waits are bounded. Failure reports the observed error and ends the operation.
A module snapshot of the target is taken again, for at most two seconds, while Windows
reports the target's loader list as changing (`ERROR_BAD_LENGTH` or `ERROR_PARTIAL_COPY`),
which a graphics driver still loading its user-mode modules on another thread causes; each
`LOAD` lookup line records the retries it needed. Any other error ends the lookup at once.

`DllMain` records the module handle only. Graphics and worker initialization run through
an explicit entry outside loader lock. Repeated active starts are idempotent; stop disables
capture, joins the worker and releases resources. The DLL and hook trampolines remain
resident until target exit to keep in-flight callbacks valid. Startup after stop can reuse
the installed hooks; that restart still requires a Windows control.

Delivery remains separate from graphics observation. Only explicit tester commands load
the DLL; normal Roblox launch remains vanilla. The linked module-stomping injector is not
imported or integrated. This standard loader is cross-compiled, but Windows runtime and
Roblox delivery remain unverified. See [ADR 0032](../../docs/adr/0032-windows-depth-test-uses-standard-loading-and-cpu-readback.md)
and [TESTING.md](../TESTING.md).

## Persistent capture controller

`injector.exe` keeps a live console and tray menu and prepares capture for visible
Roblox sessions. It does not register login startup: the controller calls
`startup(false)` and removes a legacy `PrismShadeWindows` Run entry. The controller
launches the overlay automatically once on the current path; the older manual
open-and-reopen workflow is kept for the explicit-load routes. Both filename variants
have the same lifecycle. Closing/reopening the renderer preserves capture readiness.

Retained target and renderer creation identities reject PID reuse. The standard loader
revalidates target identity on its actual delivery handle. Shutdown requests renderer
closure and the explicit runtime stop entry; Roblox remains running. Only diagnostic
`--attach` launches use owned overlay child jobs. `--prepare <PID>` is the synthetic/manual
capture control without login registration. See [TESTING.md](../TESTING.md) and
[ADR 0035](../../docs/adr/0035-windows-capture-and-manual-overlay-have-separate-lifecycles.md).
