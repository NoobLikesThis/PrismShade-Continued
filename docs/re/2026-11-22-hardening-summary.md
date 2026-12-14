# Hardening summary

Written 2026-11-22, for review. Everything the spoofed distribution does to make the
build harder to read, and what each piece is worth. Nothing here claims impossibility;
the limits are at the end and they are real.

Current after 2026-12-14 performance fix pass: log sealing is now incremental, not
re-encrypted per controller tick. `MSLogCrypto` exposes append-only `LogSealer` with
per-file offsets, 8 MiB chunks and 64 MiB `.plog` rotation to `.plog.1` (`LogView`
reads `.plog`). The controller's 500 ms thread uses `LogSealer` (no re-encrypting the
same bytes, no truncating open logs); start-up also append-seals to avoid racing live
depth logs, and exit seals remaining data; only closed plaintext logs are removed (open
writers are left sealed in place). Live `ReShade.plog` stayed
~10 KB in a 20 s session versus ~627 MB in 18 min before. The payload and in-memory
description below reflect the `.pskit` design; note that the spoofed single-exe reads,
decrypts, extracts and deletes the plaintext kit each launch (ADR 0048 is historical
on the earlier versioned-kit preparation design).

## 1. Payload encryption

The kit - overlay, controller, depth host and stub, injector, renderer, add-on,
ReShade, effect library, presets - is zipped, encrypted, and carried inside
`PrismShade.exe` as a read-only PE section.

**Container** (`tools`-side: `payload_crypt`):

```
"PSA1" | u16 version length | version bytes | 12-byte nonce | ciphertext + tag
```

- **AES-256-GCM.** Authenticated: a payload modified by one byte fails the tag instead
  of unpacking.
- **The build id is the authenticated data**, so a payload cannot be moved between
  builds.
- **Fresh nonce per build** from the OS source (`SystemFunction036`).
- The section is named `.pskit` and contains ciphertext: a section dump yields `PSA1`,
  not a zip.

**Key lifecycle:**

- generated per build into `out/payload.key`
- `out/` is git-ignored; the builder refuses to run if the key is outside `out/`
- the builder refuses to package a kit containing `.key`, `.pem` or `.pfx`
- the key is compiled into the launcher via `cargo:rustc-env`; it is never written to
  the kit, the installer or the portable zip
- `build-spoofed.ps1 -NoEncrypt` produces a build with no key at all: same program,
  plain archive

**In memory:**

- decrypted once, into one buffer
- unpacked straight from that buffer
- the buffer is overwritten in a `Drop` guard, so success, early return and error all
  wipe it
- no plaintext temporary file is written; extraction goes straight to the kit folder

## 2. Image obfuscation

`tools/pe_obfuscate.py`, applied to every shipped image after the metadata scrub:

- **every section name randomised.** The loader reads characteristics, not names;
  `.text` and `.rsrc` are the first anchors a reader reaches for
- **a junk section appended** - random name, 4 KB of random bytes, discardable
- **the linker timestamp randomised** into a plausible window, so builds cannot be
  ordered by date

Applied to: overlay, controller, injector, depth host, depth viewer, renderer, add-on,
producer, loader DLLs, the depth stub, ReShade's copy in the kit, and the launcher
before the payload section is embedded.

## 3. Metadata scrub

`tools/pe_scrub.py`, every image:

- **debug directory removed** - no pointer to a PDB
- **PDB path zeroed** where the CodeView blob sits
- **Rich header removed** - no compiler fingerprint, no per-object inventory
- **timestamp zeroed** (before obfuscation replaces it with a random plausible one)
- **checksum zeroed** (only drivers are checked)

Result: no symbols, no build date, no compiler signature in anything shipped.

## 4. Guard in the running process

Compiled only with `PRISMSHADE_SPOOF`, present in the overlay and the controller:

- **debugger refusal** before anything else runs: `IsDebuggerPresent`,
  `CheckRemoteDebuggerPresent`, PEB `BeingDebugged` and `NtGlobalFlag`, and
  `NtQueryInformationProcess` for debug port, debug object and debug flags. The ntdll
  calls are resolved with `GetProcAddress` at runtime, not through the import table.
- **inline-hook check** on the ntdll exports it calls: a jump that leaves ntdll is a
  detour and ends the process.
- **thread hidden from debug events** (`NtSetInformationThread`,
  `ThreadHideFromDebugger`).
- **kernel debug registers cleared** (`Dr0`-`Dr3`, `Dr6`, `Dr7`).
- **integrity guard**: the build appends `crc32(.text)` + size + magic; at startup the
  image reads its own file, verifies the checksum, then compares the bytes in memory
  with the bytes it read. A patched file fails the first, a live patch fails the second.
- **watchdog thread** repeating the debugger and integrity checks on a jittered
  1.4-2.3 s interval.
- **header rewrite** in the controller: the PE header page is zeroed after the loader
  is done, with only the minimum restored that lets the process create threads
  (`NumberOfRvaAndSizes`, image base, size of image, TLS directory, and
  `NumberOfSections = 0`). The overlay keeps its headers because ReShade loads into the
  same process and reads them.
- **strings XOR-sealed** at compile time, and one exit path for every refusal, so the
  outside cannot tell which check fired.

`prismshade_spoof_selftest` proves the guard end to end: a guarded binary reports
`armed=yes intact=yes`; the same binary with one byte flipped in `.text` reports
`armed=no` and refuses to start.

## 5. Launcher guard

Compiled only with `--features spoof`:

- debugger checks through kernel32 and ntdll (`NtQueryInformationProcess` port and
  object)
- refusal when the parent process is x64dbg, x32dbg, WinDbg, cdb, IDA, Ghidra, Process
  Hacker/System Informer, dnSpy, Cheat Engine, Frida, OllyDbg or Immunity Debugger
- re-checked on a jittered thread

## 6. Operational hardening

- **the installer replaces a broken install**: before writing a file it stops the
  running session, deletes the program folder and deletes `%LOCALAPPDATA%\PrismShade`
- **stale overlays self-heal**: a Start closes any overlay that is not this kit's file,
  or whose last session logged `RESHADE overlay-process load=0`, and opens a fresh one
- **payload identity** is a hash of its head and tail, so a stale extracted kit cannot
  survive a new build
- **signing is plumbed** (`tools/sign-spoofed.ps1`, `-Pfx`/`-Thumbprint`, correct
  signing order) and needs a certificate only the publisher can hold

## Limits, stated plainly

- **A program cannot keep encrypted data in memory and use it.** The launcher decrypts
  once, unpacks, and wipes the buffer; the files on disk are readable because ReShade
  loads them.
- **A key compiled into a binary can be recovered by someone who reads the binary.**
  The alternative is a server, and this tool runs offline.
- **Renamed sections and a junk section change how the file looks**, not how hard the
  logic is to follow. Control-flow flattening and API resolution by hash are the next
  real steps and are not in this build.
- **A signed binary is the only thing that changes how SmartScreen and antivirus treat
  the build.** Everything above is about a reader, not a scanner.
