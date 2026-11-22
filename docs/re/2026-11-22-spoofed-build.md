# The spoofed build

Written 2026-11-22. `tools/build-spoofed.ps1` produces `out/spoofed/`: one folder,
one `PrismShade.exe`, the whole kit inside it.

## What it is

A distribution shape, not a different program. Same features, same overlay, same
launcher; the difference is how much of it sits on disk and how much a curious
person gets for free.

**One file.** The kit is zipped and appended to the launcher's own image, past the
end of the PE. Windows ignores those bytes, so the executable still runs as
itself. On first run it unpacks to `%LOCALAPPDATA%\PrismShade\kit` and every kit
path in the app then points there. The trailer is:

    [stub image][payload zip][size as u64 LE][b"PRISMSHADEKIT001"]

`PrismShade.exe --extract-kit <folder>` writes the kit out without starting a
window; the build's own smoke test uses it.

**Spoofed images.** The overlay and the controller are compiled with
`PRISMSHADE_SPOOF`, which at startup:

- refuses the process when a debugger is attached - `IsDebuggerPresent`,
  `CheckRemoteDebuggerPresent`, the PEB's `BeingDebugged` and `NtGlobalFlag`,
  `NtQueryInformationProcess` for debug port, debug object and debug flags;
- asks the OS to hide the current thread from debug events
  (`NtSetInformationThread`, `ThreadHideFromDebugger`), which is what stops a live
  attach from breaking into the loop;
- clears the kernel debug registers, so a patcher's pre-set breakpoints are gone;
- wipes the first page of its own image in memory after the loader is done, so a
  dump taken afterwards has no section table, no imports and no entry point.

**Scrubbed files.** `tools/pe_scrub.py` clears the debug directory, the PDB path
behind it, the Rich header and the build timestamp in every image that ships -
including ReShade's `dxgi.dll`. What is left has no names, no dates and no
compiler fingerprint.

## What it is not

It is not impossible to reverse. Nothing is: a program that runs on someone else's
machine can be observed on that machine, and a determined reader with a kernel
debugger and a week will get through. What this removes is the cheap half - the
attach, the dump-with-headers, the PDB that hands over every function name, the
build date, the compiler signature.

That is the honest claim, and it is the one the build makes for itself.

## Building

    powershell -NoProfile -ExecutionPolicy Bypass -File tools/build-spoofed.ps1

    -SkipWindows     reuse the last spoofed C++ tree
    -SkipLauncher    reuse the last launcher build

The spoofed C++ tree lives in `out/windows-x64-spoof`, configured with
`-DPRISMSHADE_SPOOF=ON`. It is separate on purpose: the normal build compiles
`spoof::apply` to nothing, so development is never fighting its own hooks.

## Verifying it

    out/spoofed/PrismShade.exe --extract-kit %TEMP%\ps-kit
    Get-ChildItem %TEMP%\ps-kit

Every file the kit needs comes out: the overlay, the controller, the depth host
and stub, the addon, the renderer, `dxgi.dll`, the effect library, the presets.

To see the scrubbing: open any image in `dumpbin /headers` and look for an empty
debug directory, no `RSDS`, no `Rich`, and a zero timestamp.

To see the hardening: start `eurotrucks2.exe` under a debugger. It exits before it
creates a window and says so on stderr.
