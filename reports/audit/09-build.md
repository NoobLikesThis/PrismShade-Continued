# Audit 09 — Spoofed build and packaging

Read-only audit of `tools/build-spoofed.ps1` (543 lines) and `windows/CMakeLists.txt` (644 lines).
No code was edited and nothing was rebuilt. Where a claim could be checked against a file on disk it
was checked by reading bytes; those checks are named in the finding.

Scope reviewed:

| Item | Path | Role |
|---|---|---|
| Builder | `tools/build-spoofed.ps1` | configure, build, assemble kit, scrub, pack, embed, install |
| Build graph | `windows/CMakeLists.txt` | targets, outputs, protect/spoof/harden options |
| Guard | `tools/pe_guard.py`, `windows/hardening/MSIntegrity.cpp` | `.text` trailer and self-check |
| Packer | `tools/pe_pack.py` | `.text` XOR + decryptor entry |
| Metadata | `tools/pe_scrub.py`, `tools/pe_obfuscate.py` | debug dir, Rich, timestamp, section names |
| Embed | `tools/embed_payload.py`, `launcher/src-tauri/src/payload.rs` | `.pskit` section, PSA1 container |
| Installer | `tools/spoofed-installer.nsi`, `tools/sign-spoofed.ps1` | what is installed, signing order |
| Live outputs | `out/spoofed`, `out/windows-x64-spoof`, `out/windows-x64` | the 23 Nov 21:40 build |

Live-artifact checks performed (no rebuild): kit extracted from `out/spoofed/PrismShade.exe`,
decrypted with `out/payload.key` (12,782,284-byte PSA1 container, 12,782,230-byte zip, 64 entries), section tables,
relocation directories, rich-header offsets, string counts. `msprotect.py check` was run read-only
and reports "26 values up to date".

---

## Ranked summary

| # | Sev | Finding |
|---|---|---|
| K1 | High | Only 2 of 8 shipped images come from the spoof tree; the mapped payload `PrismShadeRuntime.dll`, the add-on, the proxy and the producer are copied from the plain build |
| K2 | High | `PrismShadeProducer.dll` is never built by the spoof tree and the kit ships the 17 Nov copy from the cargo output folder |
| P1 | High | The guard step runs no command at all (`build-spoofed.ps1:129-140`); no shipped image has a trailer |
| P2 | High | Guard placement is before kit assembly, so even a wired command could not touch the staged images |
| P3 | High | Kit images are signed before they are packed; `pe_pack.py` rewrites `.text` and appends a section, so any signature made there is invalid |
| G1 | High | `MSIntegrity::text_range` finds the code section by the name `.text`, which `pe_obfuscate.py` has already renamed — the guard could never arm even with a trailer present |
| S1 | High | `pe_pack.py` zeroes the relocation directory of the DLL it packs; the manual mapper allocates wherever `VirtualAllocEx` lands and then has 0 relocations to apply to 16 absolute slots |
| R1 | High | `pe_scrub.py` does not remove the Rich header on this toolchain: it searches for `DanS`, which the current linker does not emit; the encoded block and the `Rich` marker survive in every image |
| R2 | Med | The shipped launcher carries 276 `C:\Users\Kai\.cargo\registry\...` panic-location strings; `pe_scrub` only knows PE/CodeView fields |
| M1 | Med | `MSProtectData.h` is generated at configure and no target depends on it, so a literal edit plus an incremental build links stale ciphertext |
| C1 | Med | The build is non-reproducible by construction and records no inputs; `-SkipWindows` lets a stale tree ship |
| R3 | Med | Build date is written in plaintext in the PSA1 header (`build-20261123214023`) that ships inside `.pskit` |
| V1 | Med | Nothing verifies the finished kit: no manifest, no smoke run, `test-single-exe.ps1` and `verify_distribution.py` cannot pass against it |
| V2 | Low | Licences for ReShade/MinHook/ImGui that `package_windows.py` ships are absent from the spoofed kit |
| T1 | Low | `PrismShade-LogView.exe` is copied beside the installer but never installed nor named in the README |
| T2 | Low | `prismshade-injector.exe` is omitted from the kit while a launcher command requires it |

---

## 1. Kit composition and provenance

The builder declares 15 wanted names (`build-spoofed.ps1:213-230`) and resolves each one against a
candidate list whose first entry differs by file (`:250-263`):

* binaries → `out/windows-x64/artifacts` (the **plain** tree) first;
* ReShade and the ini files → `$Kit` (`out/launcher/target/release`) first.

Only two names are overwritten from the spoof tree afterwards: `PrismShadeRuntime.exe` (`:276`) and
`PrismShadeDepthStub.dll` (`:282`).

### K1 — the spoofed kit is mostly the plain build (High)

Kit contents, decrypted from the shipped `PrismShade.exe`:

| Image | Shipped size | Origin | Spoof | Protect | Hardened |
|---|---|---|---|---|---|
| `PrismShadeRuntime.exe` | 647,168 | spoof tree | yes | yes | no |
| `PrismShadeDepthStub.dll` | 51,200 | spoof tree | yes | yes (packed) | no |
| `PrismShadeRuntime.dll` | 64,512 | `out/windows-x64/artifacts` | **no** | **no** | **no** |
| `PrismShade.addon` | 534,016 | plain tree | **no** | **no** | **no** |
| `dxgi.dll` | 30,720 | plain tree | **no** | **no** | **no** |
| `PrismShadeProducer.dll` | 173,568 | cargo release dir | **no** | **no** | **no** |
| `PrismShadeLoaderControl.dll` | 19,456 | plain tree | **no** | **no** | **no** |
| `PrismShadeLoaderReject.dll` | 20,480 | plain tree | **no** | **no** | **no** |
| `prismshade-reshade.dll` | 5,596,160 | ReShade 6.x, upstream | n/a | n/a | n/a |

Sizes confirm the provenance: the runtime DLL is 60,416 bytes in `out/windows-x64/artifacts` and
64,512 in the kit, i.e. plus `pe_obfuscate.py`'s 4,096-byte junk section and nothing else. The spoof
tree contains no `PrismShadeRuntime.dll` at all.

`PrismShadeRuntime.dll` is the image the manual mapper drives into the client
(`MSWindowsController.cpp:443`, completeness check at `:1243`) and it exports the loader entry
(`MSManualMap.h:60`). It is the one image that runs inside someone else's process, and it is the one
image shipped without the spoof hooks, without literal protection and without the hardened flags.
The README claim "each image wipes its own PE headers from memory" is false for it.

`CMakeLists.txt:388-406` builds `PrismShadeRuntime` and never links `prismshade_spoof` or calls
`prismshade_windows_harden`, which is consistent with the source and inconsistent with the audit
claim in `docs/re/2026-11-22-spoofed-build.md:36-46`.

### K2 — the producer is stale by six days (High)

`build-spoofed.ps1:110` builds `overlay injector runtime PrismShadeDepthStub prismshade-logview`.
`PrismShadeProducer` is not in that list.

`CMakeLists.txt:531-533` also omits `PrismShadeProducer` (and `prismshade-logview`) from the
`RUNTIME_OUTPUT_DIRECTORY` loop, so the producer lands in the build root, not `artifacts/`. It exists
nowhere in `out/windows-x64-spoof`; the only copy on disk is

```
out/launcher/target/release/PrismShadeProducer.dll   168,960   17 Nov 2026 20:23
```

and the kit ships that one (plus 4,096 bytes of junk section). The 23 Nov distribution therefore
contains a producer image built from 17 Nov sources. This is the same failure class the script's own
comment at `:235-238` describes for the depth stub.

`PrismShadeRuntime.dll` has the same problem in smaller form: built 22 Nov 20:19, one day behind the
controller that maps it. No version or export check ties the two.

---

## 2. Packaging order

Current order, from the script:

```
copy kit → scrub → obfuscate → sign kit dir → pack stub → pack runtime
→ zip → copy viewer → copy launcher → scrub launcher → obfuscate launcher
→ embed .pskit → delete zip → sign launcher → makensis → sign setup → README
```

Working order for the stated design (guard, scrub, obfuscate, pack, sign, embed) is not what the
script does.

### P1 — the guard step is a no-op (High)

`build-spoofed.ps1:127-140`:

```powershell
if (-not $NoGuard) {
    Step "Sealing .text with a guard checksum"
    Push-Location $root
    try {
        # comment only
        if ($LASTEXITCODE -ne 0) { throw "pe_guard failed" }
    } finally {
        Pop-Location
    }
}
```

There is no invocation between `try {` and the `if`. `$LASTEXITCODE` here is whatever the previous
native command left (`cargo build`, or `cmake --build`), so the step can also fail spuriously on a
stale non-zero code. Evidence it never ran: every image in the extracted kit ends in zeros, not
`PSGUARD001`. Checked on `PrismShadeRuntime.exe`, `PrismShadeDepthStub.dll`, `PrismShade.addon`,
`PrismShadeRuntime.dll` and the pre-distribution artifacts. `docs/re/2026-11-22-spoofed-build.md:63-71`
states the opposite and cites `prismshade_spoof_selftest` as proof; the self-test guards its own
binary and proves the mechanism, not the pipeline.

### P2 — the guard block sits before the kit exists (High)

The block is at line 129; the staging folder is created at line 209 and the images are copied into it
at 234-282. Anything the block could have guarded would be `$spoofArtifacts` (2 images), not the
staged copies that ship. Guarding after the copy is also wrong with the current script order: scrub
and obfuscate rewrite the headers at 324-340, and rename every section.

### P3 — signing happens before packing (High)

`build-spoofed.ps1:344-347` signs `$staging` recursively; `:356-372` then XORs `.text` and appends a
section to two of those signed files. Authenticode covers the whole file, so both signatures are
invalid the moment `pe_pack.py` writes. A `-Pfx`/`-Thumbprint` build therefore produces a kit whose
two most interesting images carry a broken signature.

Two smaller points in the same area:

* `sign-spoofed.ps1:100` signs only `.exe` and `.dll`; `PrismShade.addon` is never signed.
* the kit directory is also the packer's input, so the script signs files that are deleted at
  `:450-452` and never seen by the recipient.

Correct order is: guard → scrub → obfuscate → pack → sign (kit) → zip → embed → sign (launcher).
Signing is the last thing that may touch a file, in both directions.

### What the order does get right

* launcher scrub/obfuscate (`:439-440`) precedes `.pskit` embedding (`:443`) and signing (`:457`);
* `embed_payload.py` is used instead of appending a blob, which is the right call for heuristics
  (`tools/embed_payload.py:6-9`);
* the stray-key scan (`:316-320`) runs over the staging folder before anything is zipped;
* the destination cleanup (`:203-207`) is restricted to names the script owns.

---

## 3. Guard construction

### G1 — the guard and the obfuscator disagree about section names (High)

`MSIntegrity.cpp:88-99` locates the code section by name:

```cpp
for (WORD at = 0; at < nt->FileHeader.NumberOfSections; ++at, ++section) {
   if (std::memcmp(section->Name, ".text", 5) != 0) continue;
```

`pe_obfuscate.py:78-83` renames every section to seven random lowercase characters. After that no
section is called `.text`, `text_range` returns false, and `arm()` returns true at `:128` — "no guard
in this build". The trailer would be ignored even if it existed.

The same applies to `pe_pack.py`: it correctly falls back to entry-point containment (`:105-108`)
because it knows names are gone, but `MSIntegrity` has no such fallback.

### G2 — a trailer cannot survive the pack (High, by design)

`pe_pack.py:122-125` XORs the file's code section. The guard's first test is a CRC over the file's
`.text`, so a guarded-then-packed image can never pass. The script's comment at `:133-135`
acknowledges this for the runtime and exempts it; but every image in the kit except the ini files is
either packed (2) or comes from a tree that was never guarded (6). The guard as designed can only
ever apply to the plain-tree images, and those are the ones with no trailer.

### G3 — the trailer is the shape `embed_payload.py` was written to avoid

`pe_guard.py:80-82` appends 28 bytes past the end of the image. `tools/embed_payload.py:6-9` says
plainly that appended data is what droppers look like and why `.pskit` became a section. The guard's
delivery method and the packer's delivery method are opposite bets. If the guard is restored it needs
to live in a section, or the `.pskit` rationale needs to win and the guard needs a different anchor.

### G4 — the self-test proves the wrong thing

`CMakeLists.txt:90-97` builds `prismshade_spoof_selftest` only in the spoof tree. `MSSpoofSelfTest.cpp`
guards its own binary with `pe_guard.py`, runs it, patches and expects the refusal. That validates
`pe_guard.py` + `MSIntegrity.cpp` as a pair. It does not run over the kit, it does not run after
obfuscate or pack, and the spoofed builder never invokes it (`ctest` is not in the script).

---

## 4. Stub packing versus the mapper

### S1 — packing the stub removes the relocations its mapping depends on (High)

`build-spoofed.ps1:356-362` packs `PrismShadeDepthStub.dll`. `pe_pack.py:119-121` clears
`DYNAMIC_BASE` and zeroes the base-relocation directory:

```python
struct.pack_into('<II', data, dirs + 5 * 8, 0, 0)                        # no relocations
```

Measured before and after: the built stub has a relocation directory at RVA `0xF000`, size 48,
**16 entries**; the shipped stub has RVA 0, size 0, and 6 sections where the built one had 4.

`MSManualMap.cpp:3141-3162` allocates with `VirtualAllocEx(process, nullptr, ...)`, i.e. wherever the
loader puts it, then computes `delta = remoteBase - ImageBase` and `apply_relocs` (`:591-600`) returns
immediately when the directory is empty:

```cpp
if (delta == 0) return;
if (relDir.VirtualAddress == 0 || relDir.Size == 0) return;
```

Nothing checks that the image actually landed at its preferred base, and nothing refuses the image
when `delta != 0` and the directory is empty. A DLL with 16 absolute pointers will work only when
`0x180000000` happens to be free in the client — likely, not guaranteed, and silent when it is not.
The right guard is a refusal in the mapper (empty reloc dir + non-zero delta = fail) or leaving the
stub unpacked.

The same treatment is applied to `PrismShadeRuntime.exe` (234 entries wiped, `DYNAMIC_BASE` off at
`build-spoofed.ps1:364-372`). For an EXE started by `CreateProcess` this relies on the loader honouring
the preferred base; mandatory-ASLR policy or a base collision then fails at load with no pack-side
check. Lower risk than the DLL, same root cause.

### S2 — the pack is a speed bump, and the docs say so

Single-byte XOR (`pe_pack.py:71-75`), key in the stub, `.text` left RWX (`:128`), entry moved to a new
section. `pe_pack.py:13-19` is honest about all of it. Two consequences worth recording for the next
audit: the RWX code section is the same invariant `reports/audit/03-manual-map.md` records as S1, and
the pack key is `Get-Random -Minimum 1 -Maximum 255` per image, so two builds a year apart can share a
key by accident with p ≈ 1/254 per image.

---

## 5. msprotect freshness

### M1 — the header has no build dependency (Med)

`CMakeLists.txt:37-50` runs `msprotect.py generate` inside `execute_process` at configure time and
adds the include directory. No target depends on
`${CMAKE_BINARY_DIR}/generated/MSProtectData.h`; there is no `add_custom_command`, no
`OBJECT_DEPENDS`, no `CMAKE_CONFIGURE_DEPENDS` on the sources it scans. An incremental build after a
literal edit recompiles what changed but does not re-run `generate`, so the binary can decode the old
ciphertext for a string that now reads differently.

The builder's check (`build-spoofed.ps1:113-118`) is a real control for the fresh-configure case and
is skipped entirely with `-SkipWindows`. It compares sources against the header, not the header
against the compiled objects, so it cannot see the incremental case either.

Current state: `msprotect.py --root . check` passes, 26 values. All 26 sit in
`MSWindowsOverlay.cpp` and `MSWindowsController.cpp`, which compile into `PrismShadeRuntime.exe` — the
one image that is genuinely protected. `PrismShadeRuntime.dll`, the add-on and the proxy are compiled
with `MS_PROTECT_ENABLED=0`.

### M2 — the check has no memory of the key it checked

`prismshade-logview` is compiled with `PRISMSHADE_LOG_KEY_HEX` (`CMakeLists.txt:447-450`) and
`build-spoofed.ps1:101-105` generates a fresh random key per configure. The key is not written
anywhere, not printed, and not stored next to the build. Re-running the builder overwrites the cache
with a new key, after which the previous build's logs are unreadable even with the previous
`PrismShade-LogView.exe`. The only durable artefact is the viewer itself, which ships outside the
kit and is not installed (see T1).

---

## 6. Scrubbing efficacy

### R1 — the Rich header survives (High)

`pe_scrub.py:71-83` needs two markers:

```python
marker = blob.find(b"Rich", 0x40, pe_offset)
start  = blob.rfind(b"DanS", 0x40, marker)
if start < 0: return False
```

On this toolchain `DanS` is not emitted. Checked on three independent images in the tree, including
CMake's own `CompilerIdCXX.exe`, which no project tool has touched:

```
out/windows-x64-spoof/CMakeFiles/.../CompilerIdCXX.exe   'Rich' at 216   'DanS' absent
out/windows-x64-spoof/Release/prismshade_spoof_selftest.exe  'Rich' at 224   'DanS' absent
out/windows-x64-spoof/artifacts/PrismShadeRuntime.exe    'Rich' at 248   'DanS' absent
```

Every shipped image still carries `Rich` plus the encoded entry block between offset `0x40` and the PE
header (`PrismShadeRuntime.dll`: marker at `0xF0`, PE at `0x100`). The scrub reports "already clean"
because the marker it looks for is missing, not because the data is gone. `docs/re/2026-11-22-spoofed-build.md:58-61`
claims the Rich header is cleared in every shipped image.

This is toolchain-dependent: with an older linker the same code works. The fix is to locate the
header by its position and the `Rich` marker from the end (or validate that the PE magic immediately
follows the block), not by `DanS`.

### R2 — build-machine paths in the outer image (Med)

`out/spoofed/PrismShade.exe` contains **276** occurrences of
`C:\Users\Kai\.cargo\registry\src\index.crates.io-1949cf8c6b5b557f\...`. They are Rust panic-location
strings: crate names, versions and the builder's home directory, in the image every recipient runs
first. `pe_scrub.py` handles PE fields and CodeView only; `tools/harden/build.ps1:68-69` runs
`pe_scrub.py --verify` precisely to catch this class, and the spoofed pipeline has no equivalent
gate.

The kit's text configs have the same smell, harmless but unnecessary: the shipped `ReShade.ini`
carries `IntermediateCachePath=C:\Users\Kai\AppData\Local\Temp\ReShade`.

### R3 — the encrypted payload carries its build time in the clear (Med)

The container header is authenticated, not encrypted (`payload.rs:19-25`, AAD is the version string).
A hexdump of the shipped `.pskit` payload starts:

```
PSA1 00 14 build-20261123214023 ...
```

So the date `pe_obfuscate.py` randomises in the PE header is printed anyway four bytes into the
payload, and the string is a stable anchor to grep for. Either drop the timestamp from the build id or
encrypt it.

### Order note on scrub/obfuscate

Scrub-then-obfuscate is the right way round: scrub zeroes the timestamp (`pe_scrub.py:40-44`),
obfuscate replaces it with a plausible one (`pe_obfuscate.py:124-126`). The two files do not conflict.
`pe_obfuscate.py` also renames before `pe_pack.py` runs, and the packer's entry-containment fallback
handles it — the one place where an order dependency was thought through.

---

## 7. Runtime target and launch contract

The merged image is coherent. `PrismShadeRuntime.exe` with no argument is the controller, `--overlay`
is the overlay, `--host` is the depth host (`MSRuntimeMain.cpp:11-23`), and the launcher uses exactly
those switches (`control.rs:20-51`). `kit::overlay_name` accepts `PrismShadeRuntime.exe` before the
two legacy names (`kit.rs:35-47`), and `inspect` accepts it as the injector (`:97`). A decrypted kit
passes the launcher's own completeness check (`lib.rs:49`): runtime, overlay name, `dxgi.dll`,
`PrismShade.addon` are all present.

### T1 — the log viewer is built, copied, and then dropped (Low)

`build-spoofed.ps1:413-420` copies `PrismShade-LogView.exe` beside the installer for a reason it
states ("the sealed logs will have no reader"). Then:

* the installer's only `File` line is `PrismShade.exe` (`spoofed-installer.nsi:249`);
* the README (`build-spoofed.ps1:512-532`) does not mention the viewer;
* `PrismShade-LogView.exe` is not signed (signing covers `$staging`, the launcher and the setup).

And `payload::discard()` deletes `%LOCALAPPDATA%\PrismShade\kit` on exit (`payload.rs:155-164`), so
the extracted images the viewer would be pointed at do not survive the session either.

### T2 — one launcher command needs a file the kit does not carry (Low)

`launcher/src-tauri/src/offsets.rs:179-181` hard-requires `prismshade-injector.exe` in the kit and
errors otherwise. The spoofed `$wanted` list does not include it. If that path is reachable from the
UI it fails with "missing from the kit folder" on every spoofed install.

---

## 8. Reproducibility

### C1 — non-reproducible by construction, and unrecorded (Med)

Every run differs, deliberately:

| Source | Change per run |
|---|---|
| `CMakeLists.txt:156-171` | `string(RANDOM)` stub export names |
| `build-spoofed.ps1:101-104` | 32-byte log key |
| `build-spoofed.ps1:359,367` | pack key per image |
| `pe_obfuscate.py:48-53,101,125` | section names, junk bytes, timestamp |
| `pe_pack.py:141` | decryptor section name |
| zip and obfuscate | entry timestamps |

That is a defensible policy. What is missing is the record: no manifest, no hash file, no log of the
configure line, the log key or the pack keys. `build-spoofed.ps1:535-543` prints two SHA-256 values to
the console and writes neither to disk; the previous console is the only build record. Two builds of
the same commit cannot be compared, and a support report cannot be tied to a binary.

`PRISMSHADE_BUILD_ID` is never passed, so every log line says `development` (`CMakeLists.txt:133-134`).

### C2 — `-SkipWindows` ships whatever is in the tree (Med)

With `-SkipWindows` the whole configure/build/check block (`:94-118`) is skipped, so the msprotect
check and the artifact-existence check for `eurotrucks2.exe`/`injector.exe` are skipped too. A
source change after the last build ships silently; only `PrismShadeRuntime.exe` and the stub are
absence-checked later (`:273-281`).

### C3 — provenance depends on other builds having happened

The kit's content is a function of `out/windows-x64`, `out/windows-x64/Release`,
`out/launcher/target/release` and `out/windows-x64-spoof` all being present and mutually consistent.
There is no check that they come from the same commit, and K1/K2 show the result: images from 17, 21,
22 and 23 Nov in one 23 Nov build.

---

## 9. Missing files and missing verification

### V1 — nothing checks the finished kit (Med)

The script ends with two `Write-Host` lines. It does not:

* run `PrismShade.exe --extract-kit <tmp>` and compare the listing to `$wanted`;
* run `prismshade_spoof_selftest`, `prismshade_stub_self`, `prismshade_proxy_self` or
  `prismshade_map_bench`, all built by the same tree;
* run `tools/test-single-exe.ps1` or `tools/verify_distribution.py`;
* re-run `pe_scrub.py` in verify mode over the final images.

`test-single-exe.ps1:13` requires `manifest.json` inside the kit; the spoofed kit has no
`manifest.json` and no mechanism to make one (`$wanted`, `:213-230`). `verify_distribution.py:12-20`
requires a different shape again (WebView2/vcruntime, `fonts/`, `reshade-shaders/Shaders/PrismShadeColor.fx`,
`manifest.json`), so neither verification path can be pointed at this output. A kit that shipped
without the add-on, or with a stale stub, would pass the builder and be discovered by a user.

### V2 — licence files absent (Low)

`package_windows.py:74-77` ships `LICENSE`, `MinHook-LICENSE.txt`, `ReShade-API-LICENSE.md` and
`ImGui-LICENSE.txt` beside the binaries. The spoofed kit ships a 5.6 MB ReShade build
(`prismshade-reshade.dll`) with no licence text of any kind and no product README. If the distribution
is meant to be shippable, this is the one item that is not a technical trade-off.

### V3 — README claims that the build does not deliver (Low, documentation)

`build-spoofed.ps1:521-527` lists five hardening claims. Against the shipped kit:

| Claim | Reality |
|---|---|
| overlay and controller refuse a debugger | true for `PrismShadeRuntime.exe` |
| threads hidden from debug events | true for `PrismShadeRuntime.exe` |
| kernel debug registers cleared | true for `PrismShadeRuntime.exe` |
| each image wipes its PE headers | false — the runtime DLL, add-on, proxy and producer never call `MSSpoof` |
| no debug dir, no PDB, no Rich header, no timestamp | PDB and debug dir true; Rich header false (R1); timestamp randomised, not absent |

---

## 10. Recommended order of work

1. Wire the guard or delete it. If kept: guard → scrub → obfuscate → sign only un-packed images, and
   teach `MSIntegrity` to find the code section by `IMAGE_SCN_MEM_EXECUTE`, not by name.
2. Move signing after packing, and cover `.addon`.
3. Add `PrismShadeProducer` and `prismshade-logview` to the artifacts output loop and to the spoof
   build's target list; fail the script when a wanted file is missing instead of warning.
4. Build `PrismShadeRuntime` in the spoof tree (link `prismshade_spoof`, `PRISMSHADE_PROTECT`), or
   stop describing the kit as spoofed.
5. Make the mapper refuse an image with an empty relocation directory and a non-zero delta; that is
   the real safety net for the packed stub.
6. Fix the Rich-header locator, and add a build-machine-path grep to the pipeline (the harden script
   already has one).
7. Add a post-build kit verification that extracts the payload, compares the listing to `$wanted`
   and runs the three self-tests.
8. Write a manifest (or at least a `.sha256` file) next to `PrismShade.exe`.

Nothing in this report was changed on disk.
