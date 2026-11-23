# 19 — Security audit: trust boundaries, injection privileges, path handling, ACLs, memory safety

**Date:** 2026-11-23
**Scope:** C:\Users\Kai\Windows-prism-shade at `6bcf557` (190 dirty working-tree entries)
**Mode:** read-only static review. No code changed, nothing compiled or executed.
**Focus requested:** client data, kit files, logs, payload; injection privileges; path handling; ACLs; memory safety in new code (VM `Load8`, packer consumers); DoS via malformed files.

**Limits of this audit.** Static reading only. Claims marked *verify* need a run on a machine before they are treated as facts. The manual mapper's evasion properties against Hyperion were not re-tested; only its parsing and memory safety were reviewed. `windows/addon/MSEffectFiles.cpp` and the ReShade shader pipeline were read only at the call sites named below, not line by line.

---

## Summary

| # | Severity | Finding | Where |
|---|----------|---------|-------|
| 1 | Critical | VM step budget is far too small: `fingerprint()` cannot hash 256 bytes, so the spoofed build's own integrity gate fails and it exits at startup | `windows/hardening/MSVirtualMachine.cpp:112`, `windows/hardening/MSSpoof.cpp:128,503` |
| 2 | Critical | Self-signed code-signing key committed to the repo, with a known password, and a script that installs it into `LocalMachine\Root` + `TrustedPublisher` | `build-signing.pfx`, `sign-fresh.ps1` |
| 3 | Critical | Kernel driver source does not compile: nested function definition plus a duplicate `psd_dispatch_ioctl`. Any `.sys` in the tree cannot be reproduced from source | `windows/driver/psdrv.c:110-123` |
| 4 | High | The launcher elevates first and then executes/consumes user-writable state (kit dir, `Settings.json`, `journal.json`, kit `ReShade.ini`, payload marker). Medium-integrity → high-integrity escalation path | `elevation.rs`, `control.rs`, `payload.rs`, `dlss5.rs`, `shaders.rs`, `roblox.rs` |
| 5 | High | Manual-map image build trusts `SizeOfHeaders` against a `SizeOfImage`-sized buffer: heap overflow on a crafted PE | `windows/loaders/MSManualMap.cpp:3173-3189` |
| 6 | High | Import resolution walks the import directory and thunk arrays with no upper bound: OOB read and OOB IAT write on a crafted PE | `windows/loaders/MSManualMap.cpp:552-588` |
| 7 | Medium | `dlss5::remove()` deletes/copies arbitrary absolute paths named by `%LOCALAPPDATA%\PrismShade\dlss5\journal.json`, in an elevated process | `launcher/src-tauri/src/dlss5.rs:591-605, 681-701` |
| 8 | Medium | Shader install can write the preset to any absolute `PresetPath=` found in a user-writable kit `ReShade.ini` | `launcher/src-tauri/src/shaders.rs:193-209, 259-283` |
| 9 | Medium | Malformed `depth.bin` header sizes drive unchecked allocations in the renderer (crash/DoS) | `windows/render/MSRendererMain.cpp:420-426`, `MSDepthCodec.cpp:228,235` |
| 10 | Medium | Payload zip extraction has no uncompressed-size or entry-count cap (disk-fill / zip bomb), and the in-place kit marker is trusted from a user-writable folder | `launcher/src-tauri/src/payload.rs:193-217, 430-461` |
| 11 | Medium | Neural runtime is fetched from a third-party GitHub release and verified only against that release's own digest — no pinned hash | `launcher/src-tauri/src/dlss5.rs:296-327` |
| 12 | Low | `%TEMP%\prismshade-bridge-<pid>.txt` is trusted as a pointer/size into the client | `windows/overlay/MSOverlayFeed.cpp:285-307` |
| 13 | Low | Elevated relaunch re-quotes its own arguments without escaping embedded quotes | `launcher/src-tauri/src/elevation.rs:20-27` |
| 14 | Low | Injector `launchsection` concatenates extra arguments into an unquoted command line | `windows/loaders/MSWindowsInjector.cpp:741-751` |
| 15 | Low | Log seal is AES-CBC with no MAC: tamperable without detection | `windows/platform/MSLogCrypto.cpp:136-194` |
| 16 | Low | VM fault state is a process-global, non-atomic `Fault` | `windows/hardening/MSVirtualMachine.cpp:45-49` |
| 17 | Verify | Release build must carry `--features custom-protocol`, or the window loads `http://localhost:1422` and that page gets IPC | `launcher/src-tauri/Cargo.toml:16-17`, `tauri.conf.json:9` |

Positives worth keeping in the record: the control pipe's DACL and peer checks are correct (finding P1 below); zip entry names are validated in both `shaders.rs` and `payload.rs`; `roblox::allowed()` canonicalises and shape-checks before spawning; the VM's `Load8` window check is sound (P2); recordings and collection archives are bounded.

---

## 1. Critical — the VM's step budget makes the spoofed build refuse itself at startup

`MSVirtualMachine.cpp:112`:

```cpp
const std::uint64_t budget = static_cast<std::uint64_t>(count) * 64 + 64;
```

The fingerprint program (`MSVirtualMachine.cpp:63-96`) is 16 instructions, so the budget is `16*64+64 = 1088` executed instructions. One loop iteration costs 10 instructions (`Compare`, `JumpIfZero`, `Move`, `Add`, `Load8`, `Xor`, `Multiply`, `MoveImmediate`, `Add`, `Jump`). The loop runs `size` times, so the ceiling is about **108 bytes**, after which `run()` exits the loop and faults with reason 7.

`MSSpoof.cpp:117-141` hashes the first **256 bytes** of the first executable section:

```cpp
const std::size_t size = section->Misc.VirtualSize < 256 ? section->Misc.VirtualSize : 256;
...
if (!vm::fingerprint(code, size, computed)) return false;
```

256 bytes needs 2562 steps. It always fails. `apply()` treats that as tampering (`MSSpoof.cpp:503`) and calls `refuse()`, which terminates `PrismShade.exe` and `injector.exe` (`MSSpoof.cpp:407-421`). The unit test at `windows/tests/MSVirtualMachineTests.cpp:108` only hashes 9 bytes, which is why this never showed up.

**Impact:** every `--features spoof` build exits at startup on every machine. It is also an availability weapon: the same path fires if the checked section ever grows or if `fingerprint` is reused on anything larger than ~108 bytes.

**Fix sketch:** budget must scale with the program's *work*, not its length — e.g. pass the loop bound in (or compute `budget = count * 64 + size * 16`) and cap only runaway branches by tracking backward edges, not total steps. Add a test that fingerprints 4 KiB against the C loop.

---

## 2. Critical — signing key and a machine-wide trust anchor in the working tree

- `build-signing.pfx` is **tracked by git** (2645 bytes), and `sign-fresh.ps1:11` exports it with the literal password `prismshade`.
- `sign-fresh.ps1:6-8` adds the certificate to `LocalMachine\Root` and `LocalMachine\TrustedPublisher`.

Anyone with a copy of this repository can sign a binary that verifies as "PrismShade Builder" on any machine where that script was ever run, and can add their own root CA if they can re-run it elevated. The self-signed root also means every Authenticode check on the build is effectively decorative.

**Impact:** supply-chain impersonation of PrismShade builds; permanent trust-store poisoning on the dev machine. The key's presence in the repo contradicts the stated packaging rule that refuses `.key`/`.pem`/`.pfx` in a kit (`tools/build-spoofed.ps1:317`) — the rule protects the kit, not the repository.

**Fix sketch:** revoke/delete the cert from both stores, delete the PFX from the index and history, rotate, and keep signing material outside the tree. Sign releases with a hardware- or service-held key, not a self-signed root.

---

## 3. Critical — the kernel driver source is not compilable

`windows/driver/psdrv.c:110-123` opens `psd_dispatch_ioctl`, defines an entire second function body inside it, then defines `psd_dispatch_ioctl` again at file scope:

```c
static NTSTATUS psd_dispatch_ioctl(PDEVICE_OBJECT device, PIRP irp)
{
static BOOLEAN psd_caller_is_elevated(void)
{ ... }
static NTSTATUS psd_dispatch_ioctl(PDEVICE_OBJECT device, PIRP irp)
{
```

`tools/driver/build-driver.ps1:89` builds this file with MSVC `/TC`, which rejects both the nested function definition and the duplicate definition. Two consequences:

1. Any `psdrv.sys` in the tree was built from different source and cannot be audited or reproduced. Given what the driver does, that is a trust problem in itself.
2. Whatever "elevated caller only" gate was reviewed is not necessarily the gate in the shipped binary.

**Impact:** unverifiable ring-0 component; the documented access control cannot be confirmed against the artifact.

**Fix sketch:** split the gate into a real function above the dispatcher, rebuild, and record the resulting `.sys` hash per release. Treat "driver does not build from HEAD" as a release blocker.

---

## 4. High — the elevated launcher consumes user-writable state

`ensure_elevated()` (`lib.rs:30`) relaunches with `runas` before Tauri starts, and every child inherits that token. After elevation the launcher treats the following as trusted:

| Input | Location | Effect |
|---|---|---|
| `kit_dir` (`Settings.json`) | `%APPDATA%\...\Settings.json` — user-writable | `control::start_watcher` / `open_overlay` spawn `<kit>\PrismShadeRuntime.exe` or `<kit>\overlay.exe` **elevated**, with no signature or hash check (`control.rs:13-38, 40-68`) |
| `%LOCALAPPDATA%\PrismShade\kit` marker + `injector.exe` | user-writable | `payload::kit()` trusts the `.payload` stamp and reuses a planted kit (`payload.rs:193-217`) |
| `journal.json` | `%LOCALAPPDATA%\PrismShade\dlss5` | arbitrary absolute-path delete/copy on `dlss5_remove` (finding 7) |
| kit `ReShade.ini` `PresetPath=` | kit folder | arbitrary absolute-path preset write (finding 8) |
| `roblox_target` | `Settings.json` | `roblox::allowed()` accepts any `*strap*.exe` whose ancestor folder is named e.g. `Fishstrap`, anywhere under `%LOCALAPPDATA%` (`roblox.rs:157-162`) — then spawns it **elevated** |

A medium-integrity process running as the same user can therefore write `%LOCALAPPDATA%\Foo\Fishstrap\evilstrap.exe`, set `robloxTarget` in `Settings.json`, and wait for Start or auto-boot. The launcher validates the *shape* of the path, not the binary. The same class of attack works through `kit_dir`: point it at a folder containing `injector.exe` and the elevated launcher starts it.

**Impact:** medium → high integrity code execution; the UAC prompt only has to be accepted once per launch, and the payload is then launched by a signed-looking, already-elevated parent. Note the launcher also *re-elevates on every start*, so this is not a one-shot.

**Fix sketch:** the elevated process must not execute unsigned binaries from user-writable paths. Either run the kit unelevated and elevate only the specific operations (the injector), or verify a signature/hash against a manifest before spawning, and drop `roblox::allowed`'s ancestor-name heuristic for an exact expected parent (`<LocalAppData>\<Bootstrapper>\`).

---

## 5. High — heap overflow building the manual-map image

`MSManualMap.cpp:3173-3189`:

```cpp
std::vector<std::uint8_t> virt(imageSize, 0);
{
   const DWORD headerBytes = (headerSize < image.size()) ? headerSize
      : static_cast<DWORD>(image.size());
   std::memcpy(virt.data(), image.data(), headerBytes);
```

`imageSize` is `SizeOfImage`, validated only as non-zero and ≤ 256 MiB. `headerSize` is `SizeOfHeaders`, validated against the *file* size, not against `SizeOfImage`. A PE with `SizeOfHeaders > SizeOfImage` (and a file large enough) writes past the end of `virt` before any section is copied. Everything after that (`IMAGE_FIRST_SECTION(virt.data() + e_lfanew)`, section copies, relocations, imports) then operates on a corrupted heap.

The payload is read from disk and unsealed (`map_internal` → `read_file` 64 MiB cap, `unseal_payload`), so the trigger is a crafted/sealed payload file, not only a malformed kit DLL. The same buffer is the input to findings 6.

**Impact:** heap corruption in the injector process — crash at best, controlled write at worst. Cheap to fix, so it should not wait for a threat model.

**Fix sketch:** reject `SizeOfHeaders > SizeOfImage`, reject `SizeOfHeaders < sizeof(IMAGE_NT_HEADERS64) + e_lfanew`, and clamp `headerBytes` to `min(headerSize, imageSize, image.size())` before the copy. Clamp each section's `VirtualSize + VirtualAddress` against `imageSize` before `rva_ptr` (currently done for the write loop but not for `apply_relocs`' block walk, which relies on `dir.Size`).

---

## 6. High — unbounded import-directory walk and IAT writes

`MSManualMap.cpp:552-588` has no end pointer at all:

```cpp
auto *desc = rva_ptr<IMAGE_IMPORT_DESCRIPTOR>(image, impDir.VirtualAddress);
for (; desc->Name != 0; ++desc) {
   ...
   auto *origThunk = rva_ptr<IMAGE_THUNK_DATA64>(image, ...);
   auto *iatThunk  = rva_ptr<IMAGE_THUNK_DATA64>(image, desc->FirstThunk);
   for (; origThunk->u1.AddressOfData != 0; ++origThunk, ++iatThunk) {
      ...
      iatThunk->u1.Function = reinterpret_cast<ULONGLONG>(fn);   // OOB write
```

`impDir.Size` is read but never used, and neither `Name`, `OriginalFirstThunk` nor `FirstThunk` is checked against `imageSize`. A crafted import descriptor whose thunk array never reaches a zero runs off the buffer, calling `GetProcAddress` on arbitrary out-of-bounds "names" and writing 8 bytes per iteration into memory past the image. Contrast `apply_relocs` (`:591-626`), `find_export_rva` (`:632-683`) and `erase_export_directory` (`:685-724`), which are properly bounded — this function is the outlier.

**Impact:** OOB read plus bounded-but-arbitrary-length OOB write in the injector, driven by a file. Same trigger as finding 5.

**Fix sketch:** bound the descriptor loop by `impDir.VirtualAddress + impDir.Size`, require `Name`/`OriginalFirstThunk`/`FirstThunk` to be in range, and bound the thunk loop by the containing section end (or by `(impDir.Size - consumed) / sizeof(IMAGE_THUNK_DATA64)`), refusing on the first out-of-range entry.

---

## 7. Medium — DLSS journal drives elevated file delete/copy by absolute path

`dlss5.rs:436-473` loads `journal.json` with `serde_json` and keeps every `target` as a free string. `remove()` (`:681-701`) then:

```rust
for entry in journal.entries.iter().rev() {
   let target = PathBuf::from(&entry.target);
   match &entry.backup {
      Some(backup) if Path::new(backup).is_file() => { let _ = fs::copy(backup, &target); }
      _ => { let _ = fs::remove_file(&target); }
   }
}
```

`journal.remember` (`:450-472`) has the same shape on install: `fs::copy(target, backup)` and later copy back. No containment check against the kit or `%LOCALAPPDATA%` anywhere.

**Impact:** in the elevated launcher, a user-writable JSON names any absolute path: delete any file the elevated user can delete, or overwrite it with the contents of a file the attacker also controls. Same-user attacker + one UI action ("Remove DLSS 5").

**Fix sketch:** refuse any journal entry whose target is not under the kit dir or the DLSS root, and store paths relative to a fixed root. Validate on load, not only on write.

---

## 8. Medium — preset writes follow an absolute path from the kit

`shaders.rs:193-209`:

```rust
let Ok(config) = fs::read_to_string(kit_dir.join("ReShade.ini")) else { return default; };
for line in config.lines() {
   if let Some(value) = line.strip_prefix("PresetPath=") {
      let candidate = std::path::Path::new(value);
      return if candidate.is_absolute() { candidate.to_path_buf() } else { kit_dir.join(candidate) };
```

`enable_installed` (`:259-283`) then reads that file as text, appends `Technique@file.fx` tokens, and writes it back. The kit folder is usually extracted to a user-writable location, so the file whose path is chosen here is attacker-chosen text, written by an elevated process.

**Impact:** arbitrary-file clobber (content is the target's own text plus appended tokens, so it is a corruption primitive rather than a clean write). Also a way to make a "successful" install invisible or to corrupt a user file outside the kit.

**Fix sketch:** only accept `PresetPath` values that canonicalise inside `kit_dir`; fall back to the default otherwise. Same rule already applied in `captures::delete`.

---

## 9. Medium — malformed take headers drive unchecked allocations

`MSRendererMain.cpp:420-426` reads `header.depthWidth`/`depthHeight` straight from `depth.bin` and does:

```cpp
reduced.resize(static_cast<std::size_t>(depthWidth) * depthHeight);
```

There is no upper bound; the pair is only checked for `>= 2`. `depthcodec::decode` then allocates `std::vector<std::uint32_t> levels(pixels)` and each `unpack` allocates `rawSize` read from the stream, again unbounded (`MSDepthCodec.cpp:228, 235`). The colour path has a 7680×4320 cap (`:369`); the depth sidecar has none.

**Impact:** a crafted `%USERPROFILE%\Videos\PrismShade Captures\<take>\depth.bin` aborts or OOMs `prismshade-render.exe` on render. Local DoS only — `std::bad_alloc` is uncaught in `main`, so the process dies rather than the desktop.

**Fix sketch:** cap depth dimensions (e.g. 7680×4320) before any allocation, and cap `rawSize` at `pixels * 5 + slack` (the encoder's own `bound()` is already the right contract). Wrap renderer `main` in a catch for `std::exception`.

---

## 10. Medium — payload extraction has no size or cardinality cap; kit marker is trusted from a user-writable folder

`payload.rs:430-461` streams each zip entry to disk with no uncompressed-size limit and no entry count limit; a 200 MiB payload can expand to fill the volume. `adopt_user_effects`/`harvest` (`:276-307, 379-428`) then walk the extraction tree and move files with `fs::rename`.

The reuse path is the more interesting one (`:193-217`):

```rust
let wanted = format!("{}-{:016x}", bytes.len(), payload_signature(&bytes));
if folder.join("injector.exe").is_file()
   && fs::read_to_string(&stamp).map(|mark| mark.trim() == wanted).unwrap_or(false)
{ return Some(folder); }
```

The signature is FNV over the first and last 64 KiB plus the length (`:230-246`) — not a cryptographic check — and the marker lives in `%LOCALAPPDATA%\PrismShade\kit`. A same-user process can plant a kit and a marker (or just replace `injector.exe` after a legitimate extraction, since the marker is not re-checked against the files) and the elevated launcher will run it. This is the concrete instance of finding 4.

**Impact:** zip-bomb disk fill; escalation as in finding 4.

**Fix sketch:** cap total expanded bytes (e.g. 512 MiB, mirroring `shaders.rs:12`), cap entry count, and use a keyed MAC (or SHA-256 of the full payload, not head/tail) for the marker. Re-verify on every start or drop the "reuse" shortcut.

---

## 11. Medium — the neural runtime has no pinned digest

`dlss5.rs:296-327` asks the GitHub API for the latest release of `jlrouzies-fr/OptiScaler-DLSSNR-PreSR-Multipass`, picks the first `.zip` asset, downloads it, and compares it to `asset.digest` — the same release's own metadata:

```rust
if let Some(digest) = &asset.digest {
   let expected = digest.strip_prefix("sha256:").unwrap_or(digest);
   if !expected.is_empty() && sha256_hex(&bytes) != expected.to_ascii_lowercase() {
```

That detects transit corruption and nothing else. A compromised or renamed repo, or a new release, is accepted and copied into the kit as `OptiScaler.dll`, then loaded by the game. By contrast the feeder (`FEEDER_SHA`) and both NVIDIA runtimes (`RUNTIME_SOURCES`) are pinned.

**Impact:** supply-chain code execution in the game process via a third-party release.

**Fix sketch:** pin the release tag and the asset SHA-256 in source, exactly as `download_runtimes` does. Treat "no digest" as refusal, not as acceptance.

---

## 12. Low — `%TEMP%` bridge file is trusted as a client pointer

`MSOverlayFeed.cpp:285-307` opens `%TEMP%\prismshade-bridge-<pid>.txt`, parses a hex address, then `OpenProcess(PROCESS_VM_READ)` on the target and reads at `base + offset`. Any same-user process can write that file (it is not ACL-restricted beyond the user profile) and steer the overlay's reads to an arbitrary address inside Roblox. Values are only used as depth/thumbnail data, so this is a UI-spoof/DoS primitive, not a read primitive — and the overlay is not cross-process arbitrary.

**Impact:** falsified depth, overlay crash, misleading diagnostics.

**Fix sketch:** write the file with an explicit DACL equal to the current user only (the control pipe already has the SDDL pattern at `MSControlPipe.cpp:79`), or pass the address through the pipe instead of a file.

---

## 13. Low — elevated relaunch quoting

`elevation.rs:20-27` wraps an argument in quotes only when it contains a space, and never escapes an embedded `"`. `ShellExecuteW` with `runas` passes the parameter string to the child, whose `CommandLineToArgvW` then re-splits it. An argument containing `"` can therefore split or merge the child's arguments.

**Impact:** argument confusion in your own elevated relaunch. No shell is involved, so this is not command injection.

**Fix sketch:** use the standard double-the-backslashes-before-a-quote routine, or pass no arguments across the boundary (the launcher needs none).

---

## 14. Low — injector `launchsection` command line

`MSWindowsInjector.cpp:741-751` concatenates arguments `4..n` after the exe path with no quoting:

```cpp
std::wstring commandLine = L"\"" + std::wstring(arguments[2]) + L"\"";
for (int index = 4; index < count; ++index) { commandLine += L" "; commandLine += arguments[index]; }
```

Operator-run bench tool; the child is the target client. Not a remote trigger.

**Fix sketch:** quote each argument per `CommandLineToArgvW` rules.

---

## 15. Low — logs sealed without authentication

`MSLogCrypto.cpp:136-194` uses AES-256-CBC with a random IV per record and no MAC. `decrypt_file` trusts the length prefixes and the final padding byte. Anyone who can write the `.plog` can flip ciphertext bytes or splice records; the result is garbage or a truncated read, not forged plaintext, but there is no tamper evidence.

**Impact:** diagnostics can be corrupted silently; no integrity claim is possible.

**Fix sketch:** switch to AES-GCM (or append an HMAC per record) and reject on tag failure. Low priority because the key is compiled into the same binary anyway.

---

## 16. Low — VM fault state is global and racy

`MSVirtualMachine.cpp:45-49` stores `Fault gFault` in a plain global; `run()` resets it at entry and writes on fault, `last_fault()` returns a reference. Two threads calling `run()`/`fingerprint()` concurrently race, and the reported fault can belong to another caller.

**Impact:** diagnostics only today (`MSSpoof` is single-threaded at the call sites), but the public API invites concurrent use.

**Fix sketch:** `thread_local Fault`, and return by value.

---

## 17. Verify — release build must embed the frontend

`Cargo.toml:16-17` notes that without `custom-protocol` a release binary loads `devUrl` (`tauri.conf.json:9`, `http://localhost:1422`) instead of the bundled `frontendDist`. If a shipped build lacks the feature, any local process that binds port 1422 before launch serves the window, and that page inherits the Tauri IPC surface (create/remove kit, DLSS install, `taskkill`, `explorer` launches) *inside an elevated process*. The Tauri CLI normally adds the feature for `build`, but `tools/build-spoofed.ps1:182` passes `--features spoof` explicitly, so it is worth confirming on the actual artifact.

**Check:** run the shipped exe with the network stack monitored, or dump the binary for `localhost:1422`. If present in a release, this is high severity.

---

## P1 — Positive: control-channel ACLs and peer identity

`MSControlPipe.cpp:72-136` gets this right and is worth preserving as the pattern:

- pipe name is `\\.\pipe\PrismShadeControl-v1-<user SID>-<session>` (`:59-70`);
- DACL is `D:P(A;;GA;;;<sid>)` — current user only (`:79`);
- `PIPE_REJECT_REMOTE_CLIENTS` and `FILE_FLAG_FIRST_PIPE_INSTANCE` (`:84-86`);
- both directions re-check peer SID, session, creation time, and full image path (`:104-117, 130-134`);
- the client opens with `SECURITY_SQOS_PRESENT | SECURITY_IDENTIFICATION` (`:96-97`).

The driver's device is the opposite end of the same idea: `FILE_DEVICE_SECURE_OPEN` is set (`psdrv.c:216-217`), but the IOCTLs use access `0` (`FILE_ANY_ACCESS`, `psdrv.h:33-38`) and rely only on `SeTokenIsAdmin` (`psdrv.c:114-121`). Prefer `FILE_WRITE_ACCESS` so the I/O manager checks the handle too, and check for an enabled elevation (integrity level / `TokenElevation`) rather than group membership. *Verify* the filtered-token behaviour on the target OS before deciding whether this is currently exploitable from a non-elevated admin process.

## P2 — Positive: VM `Load8` confinement

`MSVirtualMachine.cpp:174-181` is correct for the stated contract:

```cpp
const auto address = static_cast<std::uintptr_t>(registers[instruction.src] + instruction.immediate);
const auto low = reinterpret_cast<std::uintptr_t>(memory);
if (memory == nullptr || address < low || address - low >= memorySize) { fault(pc, 5); return false; }
```

Unsigned wraparound lands below `low` and is refused; `memorySize == 0` is refused; every register index is checked before the switch (`:116`); every jump target is range-checked (`:161, 170`); the register file is on the stack. The only defects are the budget (finding 1) and the global fault (finding 16).

## P3 — Positive: archive and path validation

- `shaders.rs:313-352` refuses symlink entries, `..`, drive/absolute components, reserved DOS names, trailing dots/spaces, control characters, case-colliding destinations, >30000 entries, >512 MiB expanded, >64 MiB per file, and size mismatches against the central directory.
- `payload.rs:168-180` rejects non-normal path components; `entry.enclosed_name()` is used again at `:435`.
- `captures.rs:154-182, 241-252` canonicalises and requires containment for both render and delete.
- `roblox.rs:119-163` canonicalises and shape-checks before spawn (weakness noted in finding 4).

## P4 — Positive: bounded consumers

`MSRecording.cpp:58-69` refuses frames over 64 MiB and requires an exact read. `MSWindowsPipe.cpp:32-59` chunks transfers, refuses zero/over-long completions, and honours a stop event. `MSOverlayFeed.cpp:104-114` validates the depth header's process id and payload length before use. `find_qsvc`-style unbounded scans in `MSManualMap.cpp` (`find_qword_addresses`, `scan_swapchain_*`, `scan_vtable_fingerprint`) are capped by the 6 GiB scan budget and bounded output arrays — heavy, but not unbounded.

---

## Recommended order of work

1. Fix the VM budget and add a 4 KiB fingerprint test (finding 1). Until then the spoof build does not start.
2. Remove the PFX and the root-store install; rotate anything already signed (finding 2).
3. Repair `psdrv.c` and record the driver hash per release (finding 3).
4. Bound the manual-map header copy and the import walk, then fuzz the mapper with truncated/malformed PEs (findings 5-6).
5. Decide the elevation model: either the launcher stops elevating, or every path it executes or deletes from is contained and verified (findings 4, 7, 8, 10).
6. Pin the neural runtime digest; cap payload extraction (findings 10-11).
7. Cap depth dimensions and catch `std::exception` in the renderer (finding 9).
8. Confirm `custom-protocol` in the release artifact (finding 17).

No files under `windows/`, `launcher/`, or `tools/` were modified by this audit.
