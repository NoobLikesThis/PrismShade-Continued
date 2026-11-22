# The spoofed build

Written 2026-11-22. `tools/build-spoofed.ps1` produces `out/spoofed/`: one folder,
one `PrismShade.exe`, the whole kit inside it.

## What it is

A distribution shape, not a different program. Same features, same overlay, same
launcher; the difference is how much of it sits on disk and how much a curious
person gets for free.

**One file.** The kit is zipped and carried inside the launcher's own image as a
read-only section, `.pskit`. On first run it unpacks to
`%LOCALAPPDATA%\PrismShade\kit` and every kit path in the app then points there.

The section, not a blob glued past the end of the PE, and that was a decision made
by VirusTotal: the first installer built with appended data scored 8/65, every one
of them a packed-dropper family (`Gen:Variant.Application.Lazy`). A section is what
a program with a resource looks like, and the trailer reader stays in the code so an
older build still finds its kit.

`PrismShade.exe --extract-kit <folder>` writes the kit out without starting a
window; the build's own smoke test uses it.

**Spoofed images.** The overlay and the controller are compiled with
`PRISMSHADE_SPOOF`, and at startup they:

- refuse the process when a debugger is attached - `IsDebuggerPresent`,
  `CheckRemoteDebuggerPresent`, the PEB's `BeingDebugged` and `NtGlobalFlag`, and
  `NtQueryInformationProcess` for debug port, debug object and debug flags. The
  ntdll call is resolved by `GetProcAddress` at runtime, not through the import
  table, so patching the import changes nothing;
- inspect the first bytes of the ntdll exports they call and refuse when one has
  been replaced by an inline hook (`E9`, `FF 25`, `CC`);
- ask the OS to hide their threads from debug events
  (`NtSetInformationThread`, `ThreadHideFromDebugger`), which is what stops a live
  attach from breaking into the loop;
- clear the kernel debug registers, so pre-set breakpoints are gone;
- verify their own `.text` against the guard checksum the build wrote, and then
  against the bytes actually in memory: a patched file fails the first, a patch
  applied while running fails the second;
- wipe the first page of their own image in memory once the loader is done, so a
  dump taken afterwards has no section table, no imports and no entry point;
- start a watchdog that re-runs the debugger and integrity checks at an uneven
  interval, because the person this defends against attaches after the window is
  up, not before.

The three refusal strings are XORed at compile time, so `strings` does not hand
over the list of what to patch. There is one exit path for every reason, so the
outside cannot tell which check fired.

**The launcher** carries its own guard, compiled only with `--features spoof`: the
same debugger checks through kernel32 and ntdll, a refusal when the process that
started it is one of the usual tools (x64dbg, WinDbg, IDA, Ghidra, Process Hacker,
dnSpy, Cheat Engine, Frida, OllyDbg), and a thread that re-checks on a jittered
interval. A normal build does not contain the module at all.

**Scrubbed files.** `tools/pe_scrub.py` clears the debug directory, the PDB path
behind it, the Rich header and the build timestamp in every image that ships -
including ReShade's `dxgi.dll`. What is left has no names, no dates and no
compiler fingerprint.

**Guarded text.** `tools/pe_guard.py` appends the trailer the images check
themselves against:

    [crc32 of .text][size as u64][b"PSGUARD001" + six zero bytes]

It replaces an existing trailer rather than stacking another, so a rebuild is
safe. `prismshade_spoof_selftest` proves the mechanism: guarded binary reports
`armed=yes intact=yes`, the same binary with one byte flipped in `.text` reports
`armed=no` and the overlay refuses to start.

## What it is not

Not impossible to reverse. Nothing is: a program running on someone else's machine
can be observed on that machine, and a reader with a kernel debugger and enough
time gets through. What this removes is the cheap half:

| free for a reader, before | now |
| --- | --- |
| attach and break in | threads hidden, debug port checked each interval |
| NOP one `if` | four independent checks, one exit path, integrity over `.text` |
| patch the import | ntdll resolved at runtime, hook bytes checked |
| read names from the PDB | no debug directory, no PDB path in any image |
| date and compiler from the header | timestamp zeroed, Rich header removed |
| dump and disassemble | PE headers wiped in memory after load |

That is the honest claim, and it is the one the build makes for itself.

## Building

    powershell -NoProfile -ExecutionPolicy Bypass -File tools/build-spoofed.ps1

    -SkipWindows     reuse the last spoofed C++ tree
    -SkipLauncher    reuse the last launcher build

The spoofed C++ tree lives in `out/windows-x64-spoof`, configured with
`-DPRISMSHADE_SPOOF=ON`. It is separate on purpose: the normal build compiles
every hook to nothing, so development is never fighting its own guards.

## Verifying it

    out/spoofed/PrismShade.exe --extract-kit %TEMP%\ps-kit
    Get-ChildItem %TEMP%\ps-kit

Every file the kit needs comes out: the overlay, the controller, the depth host
and stub, the addon, the renderer, `dxgi.dll`, the effect library, the presets.

To see the payload, `dumpbin /headers PrismShade.exe | findstr pskit`.

To see the scrubbing, run `dumpbin /headers` on any shipped image: empty debug
directory, no `RSDS`, no `Rich`, zero timestamp.

To see the guard, guard the self test and flip a byte in its `.text` - the build
does exactly that and expects the refusal.

To see the debugger refusal, start `eurotrucks2.exe` under one. It exits before it
creates a window and says so on stderr.
## Defender

Asked with `tools/check-defender.ps1`, which scans with `-DisableRemediation` so a
detection is reported instead of quarantined:

    out/spoofed (the single file)      clean
    the extracted kit (17 entries)     clean

Defender previously recorded an `injector.exe` from this tree on 7 Nov
(`ThreatID 251873`), and the current signatures no longer flag the artefact. A scan
sees files, though: the part that can still draw a behaviour alert is an actual
injection into a live client, which no rebuild can promise anything about. If a
distribution is ever blocked, add the folder as an exclusion and say so in the
release notes rather than pretending the scan measured more than it did.
## The installer

The build also produces `PrismShade-Setup.exe` in the same folder - one click, same
single file. It installs to `$PROGRAMFILES64\PrismShade`, writes the Start menu and
desktop shortcuts, registers an uninstaller, and asks for the elevation the app
needs anyway. Nothing else is laid down: the kit still unpacks itself on first run,
so an install is one executable and one shortcut.

Compiled by `tools/spoofed-installer.nsi` with the `makensis` the launcher build
already fetched, which is why `build-spoofed.ps1` needs no extra tooling. The
uninstaller removes the program, the shortcuts, the registry keys and the unpacked
kit under `%LOCALAPPDATA%\PrismShade`.
## The kit is not a choice in this build

A self-contained install that lets someone point it at another folder is not
self-contained; it is one settings file away from running the old kit. So:

- `kit_status` reports the unpacked payload, never a stored folder;
- `set_kit_dir` refuses - the window cannot move the kit in this build;
- Settings shows the row as "Built in" with no button;
- the welcome tour already skipped its kit step for a bundled build.

A normal folder install keeps the chooser, because there the folder is the kit.
## Signing

There is no certificate here, and one cannot be made on this side: a code-signing
certificate is issued by a CA after identity verification, and its private key has
to belong to whoever ships the file. That is the only thing that turns "unsigned"
into "signed by PrismShade" on a stranger's machine.

The parts either side of it are here:

    powershell -File tools/sign-spoofed.ps1 -SelfTest
    powershell -File tools/sign-spoofed.ps1 -Pfx C:\path\codesign.pfx -PfxPassword ...
    powershell -File tools/sign-spoofed.ps1 -Thumbprint 0123ABCD...
    ... -SelfTest

`build-spoofed.ps1 -Pfx ...` signs in the right order on its own: the kit images
before they are zipped (they are what gets unpacked and run), the single-file
launcher after the payload section is embedded (embedding changes the image), and
the installer last.

`-SelfTest` proves the plumbing with a throwaway self-signed certificate: sign,
then verify. Verification says "certificate chain processed, but terminated in a
root certificate which is not trusted" - which is exactly the answer a self-signed
cert produces, and exactly what a real certificate replaces with a CA chain.

What that costs, in the order worth considering:

- **Azure Trusted Signing** - about ten dollars a month, identity verification once,
  signatures trusted by Windows. The cheap legitimate route.
- **OV code-signing certificate** - Certum and Sectigo sell these to individuals;
  SmartScreen builds reputation over downloads rather than trusting it at once.
- **EV certificate** - a hardware token, several hundred a year, and SmartScreen
  trusts it immediately. That is what a distributor buys.

Until one of those exists, VirusTotal will keep a couple of engines on any unsigned
installer, and that is not something a build script can fix.
## The overlay hosts ReShade, so it keeps its headers

`apply()` takes the header wipe as a parameter now: on in the controller, off in the
overlay. ReShade is loaded into the overlay's process and reads the host module's
headers; a rewritten header turned into `E_INVALIDARG` from D3D11 the moment the
overlay came up. The controller hosts nothing else and keeps the wipe.

## What a kit needs beside the overlay

The distribution's file list was missing three things the development kit has always
had - `prismshade-reshade.dll`, `ReShade2.ini`, `reference20v113C3.ini` - and it was
copying `dxgi.dll` from the artifacts folder, where that name is the kit's own
proxy, over the real ReShade install. Both are fixed: ReShade and the presets come
from the kit, binaries come from the build.
## Antivirus, honestly

PrismShade is an injector with an anti-debug guard. That combination is flagged by
heuristic engines on sight, unsigned, whoever wrote it. Nothing in this repository
changes that: a signature is the only thing that does, and a signature needs a
certificate that only the publisher can hold.

What the build offers instead, in the order worth trying:

**A portable folder.** `build-spoofed.ps1 -Portable` writes `PrismShade-portable.zip`:
the kit as loose files beside `PrismShade.exe`, no payload section, no NSIS, nothing
that unpacks itself. Self-extracting stubs are what installer heuristics look for;
this shape has none of them.

**A plain profile.** `build-spoofed.ps1 -NoGuard` builds without the spoof hooks -
no anti-debug, no header wipe, no guard checksum - from the ordinary build tree. It
is the same program with the parts that read as malware behaviour removed. Use it
when someone's antivirus refuses the stealth build; the features do not change.

**Submissions.** A false-positive report against the exact file hash is free and it
works: <https://www.microsoft.com/wdsi/filesubmission> for Defender, and each vendor
that flagged it has its own form. Eight of sixty-five engines is a clean case - no
behaviour, one installer, one shader pack.
