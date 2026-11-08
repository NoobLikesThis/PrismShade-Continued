# ADR 0049: The manual map must stay ahead of the remaining Hyperion detection surfaces

Status: proposed
Date: 2026-11-06

## Context

The friend-supplied write-up (`C:\Users\Kai\Downloads\message.txt`, authored for the
Hyperion / BE-class scanner discussion) enumerates seven detection surfaces it claims the
injection path must answer, ordered by severity:

1. `CreateRemoteThread` is a neon sign — the single most-detected primitive.
2. VAD footprint — `VirtualAllocEx(MEM_COMMIT | MEM_RESERVE | PAGE_EXECUTE_READWRITE)`
   leaves a "private" RWX region flagged by scanners that walk the VAD tree.
3. PE headers left in memory — `IMAGE_DOS_SIGNATURE` at the start of a private allocation
   is an instant flag.
4. `HookBypass` reading from the hooked process's copy rather than a clean disk copy.
5. `NtOpenProcess` hook in the external shim is fragile and loud — a system-wide hook surface.
6. String obfuscation — XOR with a static key (0x55 char / 0x3737 wchar) is trivially
   reversible.
7. `OpenProcess(PROCESS_ALL_ACCESS - 0x1)` remains a monster handle.

Each item carries its own fix. The write-up also ranks them.

Separately, the injector itself has been through a long diagnostic/fix arc: the manual-map
mapper (NtCreateSection + NtMapViewOfSection, thread hijack, PE header erasure, security
cookie, event signalling) was repaired, and the latest runs get cleanly through the manual map
and into the stop loop before the shutdown crash.

## Decision

Adopt the friend's ordered list as the detection hardening roadmap for the manual-map /
injection path, and close out the remaining surfaces in the friend's priority order before
final validation.

## Plan

| Order | Flaw | Repo state | Action |
| --- | --- | --- | --- |
| 1 | CreateRemoteThread → thread hijack | done | Keep the `pick-thread` / `thread-hijacked` path. |
| 2 | VAD footprint | done | Keep the `NtCreateSection + NtMapViewOfSection (SEC_*)` mapped-VAD fix. |
| 3 | PE headers in private memory | done | Keep the post-map `SizeOfHeaders` erasure. |
| 4 | HookBypass reading hooked copy | partial | Verify `apply_hookbypass` source is a disk / KnownDll read, not live-copy restore. |
| 5 | `NtOpenProcess` hook | open | Drop the system-wide hook; single self-process hook via direct syscall stub. |
| 6 | XOR static key | open | Rotate per-string keys. |
| 7 | `OpenProcess` all-access | open | Minimal access mask; short-lived handles. |

## Consequences

- The manual-map path is already hardened against flaws 1–3; the remaining work is the
  lower-ranked surfaces plus re-validation.
- `final-log.txt` is currently absent from the repository root despite being the handoff's
  designated live-diagnostic file.
