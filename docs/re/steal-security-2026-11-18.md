# xspyinj — their security protocol, and what this tree took from it

Source: `C:\Users\Kai\Downloads\xspyinj` (12 files, 118 KB, no binary). Copied to
`docs/re/reference/xspyinj/` so a later session does not need the Downloads folder.

## What it actually is

A loader, not a cheat. `Main.cpp`: read `NtCreateSection`'s prologue, resolve the
jump target, `VirtualProtectEx` -> write 15 bytes -> restore protection ->
`VirtualAllocEx` a `{LoadLibraryA, DllPath}` context -> the client's own section
creation fires the shellcode -> `RestoreBytes` puts `ntdll` back byte for byte.
The payload DLL lives in their own folder; nothing is installed into the client
directory and nothing of the client's stays patched.

## Their protocol, item by item

| piece | where | what it does |
| --- | --- | --- |
| anti-debug preflight | `Security.cpp`: `IsLocalProcessDebugged`, `IsRemoteProcessDebugged`, `HasHardwareBreakpoints`, `HasPebDebugIndicators` | refuses to run under a debugger: PEB `BeingDebugged`, `NtGlobalFlag & 0x70`, `Dr0..Dr3`, `NtQueryInformationProcess` |
| debugger window scan | `IsDebuggerWindowOpen` | enumerates windows for known debugger titles |
| watchdog thread | `StartMonitor` / `MonitorLoop` | re-checks on a timer while running, latches `WasDebuggerDetected` |
| self-integrity | `CheckHash` + `ComputeFileSha256` (bcrypt) | hashes its own file against a known digest |
| string obfuscation | `Oxorany.h` (MIT, llxiaoyuan) | compile-time encrypted string literals: the module and flag names never appear in the image |
| string-clean logging | `Logging.cpp` | messages carry step names only, never product names |
| export hygiene | — | no product word in any export or section name |

## What this tree adopted

```text
windows/platform/MSOxorany.h        vendored (MIT header kept intact)
stub exports renamed               PrismShadeStubTrampolineProbe -> MsDxProbeTrampoline
                                   PrismShadeStubSampleNow       -> MsDxProbeSampleOnce
self-test updated                  windows/tests/MSStubSelfTest.cpp
```

The stub is already staged under a non-product file name and sealed (`PSLD`), so the
file on disk is not a PE and carries none of the image strings. What was still loud
was the **export directory**: a loader reads it without executing anything, and two
export names carried the product. That is closed.

## What is not adopted yet, and why

- **Anti-debug of our own tool.** Theirs protects the injector from an analyst. Ours
  would too, but a debugger on the client already blocks the map
  (`MANUALMAP alloc-failed error=5`), so the injector is the only place it would
  matter and the injector is not what the client kills.
- **Self-hash.** Worth having once the payload stops changing every session.
- **Oxorany across the whole stub.** The flag names and module names are the next
  pass, not this one; the sealed stage already keeps the file clean, and the mapped
  image only exposes what a scanner reads at runtime.

## Does any of this fix the crash

No. Nothing in xspyinj touches d3d11, present, or depth, and none of their protocol
addresses a wild jump into a free page. The value is delivery (one temporary `ntdll`
hook, restored) and the obfuscation hygiene above. The ~115 s ceiling on patched
d3d11 pages is unchanged by any of it.
