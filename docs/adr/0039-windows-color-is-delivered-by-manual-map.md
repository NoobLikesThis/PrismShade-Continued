# ADR 0039: Windows color is delivered by manual map

Status: accepted

Date: 2026-10-30

## Context

ADR 0038 records that the standard remote-thread `LoadLibraryW` delivery fails
against the official stock client with `0xC000071C` (`STATUS_INVALID_THREAD`)
before the loader thread even runs, and accepted the consequence: Roblox's
color path is window capture from outside the process, nothing is loaded into
Roblox, and no alternative loader is built. The same ADR's context paragraph
notes that the remote-thread delivery is "what its anti-cheat is for" and that
"the project's rules allow no alternative loader on failure."

That decision is preserved for the *standard* path: `prismshade-injector.exe
{start|stop}` still uses the loader module's standard `LoadLibraryW`, as
[ADR 0032](0032-windows-depth-test-uses-standard-loading-and-cpu-readback.md)
requires. This ADR adds a *second* explicit delivery — manual map — for the
in-process path. The two paths coexist and are selected by the caller; neither
is an "alternative on failure." The manual-map path is a distinct, explicit
delivery the launcher chooses up front, with its own preflight, its own
contract for the runtime to support manual maps, and its own tests.

The partner's MappingDLL (xclient / 0x750, provided 2026-10-30) is used as a
**reference** for the manual-map algorithm — section map, relocations, normal
and delay imports, TLS callbacks, security-cookie handling, and call the entry
point. It is **not vendored** into the tree: the README requires provenance
before reuse, the partner code uses obfuscated strings and MSVC-only CRT, and
the repo's CMake cross-compiles with both MSVC and MinGW. The manual-map code
in `windows/loaders/MSManualMap.{h,cpp}` is written in this repo's style,
shares `namespace prismshade::windows`, `Handle<>` RAII, and the strict-
warnings function.

## Decision

- Add `manual` as a subcommand of `prismshade-injector.exe`. The documented
  `start|stop` contract is unchanged and still uses the standard delivery.
  `manual` is a new, explicit delivery chosen by the caller, with its own
  preflight and its own contract.

- `manual` reads the PE image, `VirtualAllocEx` at the preferred base, writes
  headers and sections, applies relocations, builds the normal and delay IATs
  and runs TLS callbacks, and calls `prism_runtime_start` (or `stop`) by
  hijacking an existing target thread: `SuspendThread`, rewrite `Rip`/`Rcx`,
  `ResumeThread`, wait on a named event the entry sets, `SuspendThread`
  again, read `Rax`, restore context, `ResumeThread`. No `CreateRemoteThread`.
  The target thread resumes on its previous stack, in its previous state, so
  no new TEB is created and no new thread appears in the target's list — the
  failure mode ADR 0038 observed.

- To call the entry without a new thread, the manual-map code creates a named
  event with a well-known name derived from both the host and target PIDs.
  The entry point (added below) opens that event and sets it before
  returning. The host waits on it with a bounded timeout.

- `PrismShadeRuntime.dll` gains two exports:
  - `prism_runtime_manual_begin(HANDLE completionEvent, DWORD* resultSlot)` —
    sets the module handle explicitly (bypassing the PEB module list that
    `prism_runtime_start` would search), then calls `capture_start`.
  - `prism_runtime_manual_end(HANDLE completionEvent)` — calls
    `capture_stop`.
  - The existing `prism_runtime_start`/`prism_runtime_stop` are unchanged
    for the standard delivery; their `GetModuleHandleExW(... PIN ...)` call
    is now best-effort so a manually-mapped module (not in the PEB) does not
    fail the pin.

- "Keep the injector in place" (user toggle, persisted to the launcher)
  means *do not uninject when Roblox exits*. When the launcher is armed, it
  re-injects the next `RobloxPlayerBeta.exe` it sees, until the user disarms.
  Uninject-on-close is the default; the toggle is the override.

## Consequences

- The standard delivery and the manual delivery are independent and selected
  by the caller. The standard path's ADR 0032 contract and its "no
  alternative on failure" rule are preserved.

- The manual-map algorithm is new in this repo, written against the partner's
  reference, and must pass CTest on MinGW before it claims parity with the
  standard path on the synthetic host.

- The runtime DLL's public surface grows by two exports; the documented
  `start`/`stop` contract does not.

- The partner's MappingDLL stays in the partner's folder (referenced in this
  ADR and in `windows/loaders/README.md`); it is not added to the tree.
