# Audit 24 — Reverse-engineering cost of the shipped package

Read-only audit. Nothing was edited, built, signed or run. Every claim is read from
the source that produces the shipped file, except two constants recomputed from that
source with a short Python expression (marked *recomputed*).

Scope:

| Stage | File | What it is supposed to buy |
|---|---|---|
| scrub | `tools/pe_scrub.py` | no PDB path, no Rich header, no build date |
| obfuscate | `tools/pe_obfuscate.py` | section names, timestamp, a junk section |
| pack | `tools/pe_pack.py` | `.text` encrypted at rest, decryptor entry |
| strings | `tools/msprotect.py`, `windows/platform/MSProtect.h` | 26 literals in ChaCha20 |
| guard | `tools/pe_guard.py`, `windows/hardening/MSIntegrity.cpp` | file/memory `.text` compare |
| runtime checks | `windows/hardening/MSSpoof.cpp`, `MSVirtualMachine.cpp` | anti-debug, anti-patch, anti-hook, VM |
| stub hook | `windows/stub/MSDepthStub.cpp`, `windows/loaders/MSManualMap.cpp` | depth capture inside the client |
| delivery | `tools/build-spoofed.ps1`, `tools/embed_payload.py`, `launcher/src-tauri/src/payload.rs` | one file, PSA1 envelope |

---

## 1. The ranked answer

Effort is for someone who already knows the pipeline; a competent reverser with IDA
and no source is at the top of every range.

| # | Path | Yields | Effort | Skill |
|---|---|---|---|---|
| 1 | `PrismShade.exe --extract-kit <dir>` | every kit image on disk, PSA1 defeated by the product itself | 1 min | none |
| 2 | `dumpbin /exports PrismShadeDepthStub.dll` | the stub's hook entry points, by name | 2 min | none |
| 3 | Read the guard: the hypervisor test is computed and discarded | (d) half of it is free | 0 min | none |
| 4 | XOR the two `.rdata` arrays → msprotect key | 26 strings, all log/INI text | 10 min | low |
| 5 | One-byte XOR of a packed image, key read from the decryptor | full runtime / stub plaintext, offline | 5 min | low |
| 6 | Memory dump of the running host after unpack | same plaintext, no arithmetic | 5 min | low |
| 7 | Patch the bytecode VM result: one 8-byte constant or one branch | (d) done | 10 min | low |
| 8 | Find the hook: `[context]` points at a private page, not `d3d11` | the whole hook set and the stub image | 15 min | medium |
| 9 | Find the hook: diff mapped `dxgi`/`d3d11` `.text` against the file | the 12-byte cave thunk, the `Present` patch | 20 min | medium |
| 10 | Patch behaviour: `apply()` → `ret`, or the five predicates → safe | guard fully off, no integrity check notices | 30–90 min | medium |
| 11 | Re-sign the patched file with `build-signing.pfx` | a released-looking build | 5 min | none |

Items 1–7 together are under half an hour and produce a fully unpacked, fully
annotated copy of the runtime with every check mapped. Items 8–10 are the only real
work in the set, and item 10 is mostly *finding* the functions — applying the patch
is a handful of bytes.

---

## 2. What the pipeline actually leaves behind

Order in `tools/build-spoofed.ps1`: guard (129) → assemble (196) → scrub + obfuscate
(324–340) → sign (344) → pack stub (356) → pack runtime (364) → zip (404) → encrypt
kit (428) → scrub + obfuscate + embed the launcher (437–448) → sign (455) → installer.

### 2.1 The guard is never applied (High)

`tools/build-spoofed.ps1:129-140`:

```powershell
if (-not $NoGuard) {
    Step "Sealing .text with a guard checksum"
    Push-Location $root
    try {
        # ... comment only ...
        if ($LASTEXITCODE -ne 0) { throw "pe_guard failed" }
    } finally { Pop-Location }
}
```

There is no `pe_guard.py` invocation in that block, and none anywhere else in the
tree — `grep` finds the tool, its own docstring, and this one `throw`. The exit-code
test sees zero from the preceding `msprotect check` (`:116`) and passes.

So `MSIntegrity::arm()` takes the "no guard in this build" path
(`MSIntegrity.cpp:112-117`), `present` stays false, and every later `intact()` returns
true (`:143-152`). The file-versus-memory compare — the only mechanism in the kit
that anchors the running image to the shipped bytes — does not exist in the shipped
artifact.

### 2.2 Even if it ran, obfuscation would disarm it (High)

`MSIntegrity::text_range` locates the code section **by name**:
`std::memcmp(section->Name, ".text", 5)` (`MSIntegrity.cpp:90`). `pe_obfuscate.py:78-83`
renames every section before the kit ships. A guard trailer written at `:129` and read
after `:335` would find no `.text`, `text_range` returns false, and `arm()` returns
true at `:128`. Two independent reasons the guard is inert.

The script's own comment explains why the *runtime* is not covered (packed file
ciphertext versus plaintext memory), but misses that the trailer also cannot survive
the rename for the images it was meant to cover.

### 2.3 The guard trailer format, for the record

`[u32 crc32(.text raw bytes)][u64 size][b"PSGUARD001" + 6 zeros]`, 28 bytes appended
(`pe_guard.py:26-27`, `:79-81`). `arm()` reads the trailer, re-CRCs the file's `.text`,
then compares file bytes to memory at `VirtualAddress` (`MSIntegrity.cpp:119-151`).
Correct shape; never armed.

### 2.4 The pack key is in the decryptor it protects

`pe_pack.py:69-75` emits a 67-byte (EXE) / 73-byte (DLL) trampoline that declares
everything a reader needs:

```
53 51 52 41 50                          push rbx, rcx, rdx, r8
48 8D 1D 00 00 00 00                    lea rbx,[rip+0]
48 81 EB <u32 = stub_va+lea+7>          sub rbx, imm32      ; rbx = image base
[48 83 FA 01 75 xx]                     DLL only: cmp rdx,1 ; jne past decrypt
48 89 D9                                mov rcx, rbx
48 81 C1 <u32 = text_rva>               add rcx, text_rva   ; region
48 BA <u64 = span>                      mov rdx, span       ; length
B0 <key>                                mov al, key
30 01 48 FF C1 48 FF CA 75 F6           xor [rcx],al ; inc rcx ; dec rdx ; jnz
...
```

Key, region and length sit in one 40-byte window. The key is `Get-Random -Minimum 1
-Maximum 255` (`build-spoofed.ps1:359`, `:367`), i.e. 1..254 key space even if the
field were not readable.

`pe_pack.py` also turns the code section RWX (`:128`, `0xE0000020`), clears the
relocation directory and `DYNAMIC_BASE` (`:120-121`). Consequences below: the mapped
bytes equal the file bytes, so a memory dump and a file decrypt agree — and the code
page is writable for the life of the process.

### 2.5 The `.pskit` landmark is added after obfuscation

`build-spoofed.ps1:439-443` runs scrub, obfuscate, then `embed_payload.py`, which
writes a section named `.pskit\0\0` (`embed_payload.py:22`). The launcher's own
section names are randomised; the one section that holds the payload is plainly named,
at a fixed relationship to the end of the image. It costs one `dumpbin /headers`.

### 2.6 The payload seal key is committed, and the envelope opens itself

- `windows/loaders/MSSeal.h:5-16` states the payload key is committed at
  `tools/harden/keys/runtime.key` and gives the unseal command. Both
  `tools/harden/keys/runtime.key` and `dist/harden/runtime.key` are tracked by git.
  `kPayloadKey` is also a constant in the image that unseals (`:24-29`).
- The PSA1 envelope is defeated by the product: `--extract-kit <folder>` is documented
  in shipped `README.txt` and implemented at `launcher/src-tauri/src/lib.rs:549`. The
  key is `option_env!("PRISMSHADE_PAYLOAD_KEY")` (`payload.rs:35`) — a compile-time
  string in the launcher.
- `build-signing.pfx` is tracked at the repo root (`git ls-files`), and the kit is
  signed **before** zipping (`build-spoofed.ps1:344-347`). A patched, re-signed image
  is indistinguishable from a release to anything that trusts that certificate.

None of this is a secret from the person running the binary — `MSProtect.h:14-18` says
so plainly. It is listed because the same paragraph is usually read as "the shipped
kit is protected", and the shipped kit is the file on disk.

---

## 3. (a) Decrypt runtime code

Four routes, cheapest first. All four end at the same plaintext.

### A1 — let the product unpack for you (1 minute)

Run the installed `PrismShade.exe --extract-kit <folder>` (or just run the product once:
the kit is unpacked to `%LOCALAPPDATA%\PrismShade\kit` on first run, per the
`build-spoofed.ps1` header comment and shipped `README.txt`). PSA1 is AES-256-GCM with
the key in the launcher; the launcher is the tool that opens it.

Result: every image in the kit, including `PrismShadeRuntime.exe` and
`PrismShadeDepthStub.dll` — packed, but with headers, section table and entry point
intact.

### A2 — read the key out of the decryptor (5 minutes, offline)

No running, no client, no VM. Read the entry section, take the first 80 bytes, find the
`B0 ?? 30 01 48 FF C1 48 FF CA 75 F6` window, and everything is in front of it:

```python
import struct, sys
blob = bytearray(open(sys.argv[1], 'rb').read())
pe = struct.unpack_from('<I', blob, 0x3c)[0]
nsec = struct.unpack_from('<H', blob, pe + 6)[0]
opt = pe + 24
optsz = struct.unpack_from('<H', blob, pe + 20)[0]
entry = struct.unpack_from('<I', blob, opt + 16)[0]

for i in range(nsec):
    at = opt + optsz + i * 40
    vsize, va, rsize, raw = struct.unpack_from('<IIII', blob, at + 8)
    if va <= entry < va + max(vsize, rsize):
        break
stub = bytes(blob[raw:raw + 80])

sig = stub.find(b'\xB0')
while sig >= 0 and stub[sig + 2:sig + 10] != b'\x30\x01\x48\xFF\xC1\x48\xFF\xCA':
    sig = stub.find(b'\xB0', sig + 1)
key = stub[sig + 1]
text_va = struct.unpack_from('<I', stub, sig - 14)[0]   # 48 81 C1 <u32>
span    = struct.unpack_from('<Q', stub, sig - 8)[0]    # 48 BA    <u64>

for i in range(nsec):
    at = opt + optsz + i * 40
    vsize, va, rsize, raw = struct.unpack_from('<IIII', blob, at + 8)
    if va == text_va:
        for off in range(span):
            blob[raw + off] ^= key
        break
open(sys.argv[1] + '.plain', 'wb').write(blob)
```

Derived from `pe_pack.py:54-86`; the DLL form shifts by six bytes for the `cmp rdx,1`
gate, which is why the scan matches the loop bytes rather than a fixed offset. Verified
against the generated stub layout from that source (a 67-byte EXE stub with the key at
offset 40, a 73-byte DLL stub at offset 46).

The result is a normal PE: imports, exports, `.rdata`, entry point back at the original
RVA. No symbols — `pe_scrub.py` removed the PDB path and `msprotect` removed the
interesting literals — so the disassembler shows the algorithms and not their names.

### A3 — brute force (1 minute, no reverse at all)

254 keys. Wrong keys leave obvious garbage in the first decoded instructions; scoring by
a disassembler's decode success, or by the expected `48 8B`/`40 53`/`48 83 EC` prologue
family, converges on the first pass. `pe_pack.py` calls this out itself: "the key sits in
the stub".

### A4 — not decrypt at all, dump instead (5 minutes)

The decryptor runs before any of our code, and `pe_pack.py:115-121` guarantees the mapped
bytes equal the file's bytes (relocations emptied, ASLR off). So a dump of the process
after start contains exactly the plaintext A2 produces, with the extra caveat that the
host role wipes its own PE headers (`MSSpoof.cpp:300-377`) — the code pages are
untouched; only the header page goes.

Under a debugger the anti-debug in `apply()` fires first (`MSSpoof.cpp:477-489`), so the
practical form is an out-of-process dump by a tool that is not a debugger. That is
already the recommended shape for the kit's own logging, and the guard only blocks
`MiniDumpWriteDump` **inside its own process** by rewriting its own import thunk
(`MSSpoof.cpp:80-112`) — it does not touch anyone else's.

### A5 — the string layer (10 minutes, worth little)

`msprotect` derives its ChaCha20 key as `kKey[i] ^ kKeyMask[i] ^ (0xA5 + 31*i)`
(`MSProtect.h:154-164`, `msprotect.py:257-261`); both arrays are in `.rdata`, so the key
falls out in one pass. The generated spoof build holds 26 values, all log/INI text —
`EffectSearchPaths`, `KeyOverlay`, "CAPTURE paused", and so on. Nothing security-bearing
is in there. The *build tag* is recoverable too and names the commit, which is useful for
matching a leaked binary to a build — for the publisher, not the attacker.

---

## 4. (b) Find the stub hook

There are three mechanisms, and they leave different marks.

| Mechanism | Where | Mark |
|---|---|---|
| cloned context vtable | host clones 160 slots, writes detour addresses, flips the object's vptr (`MSManualMap.cpp:1121-1276`) | `[context]` is a private `PAGE_READWRITE` page, not `d3d11`'s `.rdata` |
| code-cave thunk in a signed module | `find_code_cave` scans loaded modules for 0x90/0xCC runs, writes `mov rax,detour; jmp rax` (`:856-953`) | 12 bytes inside `dxgi`/`d3d11` `.text` that differ from the file on disk |
| `Present` detour (`48 B8 <imm64> FF E0`, 12 bytes) | `MSDepthStub.cpp:2170-2290` | same diff, at the `Present` entry; a trampoline page nearby |
| `Dr0`/`Dr1` breakpoints | entry route (`MSDepthStub.cpp:173-230`) | visible in every thread's context registers |

### B1 — read the exports (2 minutes)

The stub's exports are generated per configure (`MSStubNames.h.in`) — `PS_STUB_ATTACH`,
`PS_STUB_OM_ENTRY`, `PS_STUB_SAMPLE`, and so on — but the file sits on disk in the kit
under its real name. `dumpbin /exports` gives every detour entry by name, and the
section table gives the image layout. The generated names protect against an observer
who only has memory; they protect nothing against a folder listing.

### B2 — find the flipped vptr (15 minutes)

The host allocates the clone with `VirtualAllocEx(..., PAGE_READWRITE)` in the client
(`MSManualMap.cpp:1226-1227`) and writes `[context] = clone + 1` (`:1245`, `:1268-1274`).
A real COM object's vptr points into a module's read-only data, so:

- read 8 bytes at the context object, `VirtualQueryEx` that pointer;
- `MEM_IMAGE` with a module base in `d3d11.dll` = untouched;
- `MEM_PRIVATE`, `PAGE_READWRITE`, not in the module list = the clone.

One query per object, no signature, no debugger, and it survives the export-name
randomisation entirely. The clone's contents then name every detour (slots 33, 34, 9, 53
per `:1235-1238`), and each detour address lands in the mapped stub image.

Caveat from the code itself: `:1158` records that this client "dispatches its draw slots
from a cached pointer", so a table scan finds the clone but proves nothing about which
slot is live. The thunks are the ground truth.

### B3 — diff the signed modules (20 minutes)

`find_code_cave` accepts any run of `0x90`/`0xCC` inside a loaded executable section
(`:892-895`). A detector is the inverse: read `dxgi.dll`/`d3d11.dll` `.text` from disk,
read the same range from the client, byte-compare. The cave appears as
`48 B8 <8 bytes> FF E0` where the file has padding; the `Present` patch appears as the
same 12 bytes at the `Present` RVA. Both are inside images the client itself can hash, so
the comparison needs no prior knowledge of the stub.

This also catches the re-arm thunk (`gRearmEntry`, audit 03 R4) — the same 12 bytes in
the same kind of place.

### B4 — read the debug registers (15 minutes)

`GetThreadContext(..., CONTEXT_DEBUG_REGISTERS)` on each client thread returns `Dr0`/`Dr1`
as the stub set them (`MSDepthStub.cpp:190-230`). Works cross-process for a same-user
process with `THREAD_GET_CONTEXT|THREAD_SUSPEND_RESUME`, or trivially from inside the
client. Hardware breakpoints are not hidable from the thread they are set on.

### B5 — the stub image itself

Manually mapped: no MZ in memory (headers are zeroed before the write,
`MSManualMap.cpp:3225-3232`), not in the module list, private pages, and — because
`pe_pack` marked the code section writable — one `PAGE_EXECUTE_READWRITE` region among
otherwise RX pages. `VirtualQueryEx` walks it in a loop; the RWX code page is the one
page an ordinary module never has.

`MSSpoof::erase_headers` does not run in the client (it runs in the host roles,
`MSWindowsController.cpp:1171` / `MSWindowsOverlay.cpp:658`), so the mapped stub is the
only image whose headers are gone — another pointer to it.

---

## 5. (c) Patch behaviour

The cheapest complete answer is a **file** patch, because nothing compares the file to
itself at run time once the guard is dead (§2.1) and the bytecode hash compares memory
with memory (§6.2). The order:

1. Unpack (A1 or A2).
2. Patch.
3. Run it. Repacking is optional — leaving the image unpacked removes one whole layer
   for the next analyst and costs nothing functionally. If the file must look shipped,
   re-run `pe_pack.py` with any key, or sign the unpacked file with the committed pfx.

For a memory patch, the work is the same minus the repack: `pe_pack` leaves the code
section RWX (`pe_pack.py:128`), so `WriteProcessMemory` lands without a
`VirtualProtectEx` — and a protection change is the one call a client-side guard watches
for.

### 5.1 The one-byte patch

`apply()` (`MSSpoof.cpp:466-516`) is the whole guard in one function: arm, five checks,
the sealed-program check, the bytecode check, hide-thread, clear-breakpoints,
block-dumpers, erase-headers, start watchdog. It returns `void`. Overwrite its first
byte with `C3` and:

- no anti-debug, no watchdog thread, no dumper block, no header wipe, no VM check, no
  integrity check;
- nothing in the product notices — every action in `apply()` is defensive, none of it is
  a dependency of capture, overlay or transport.

The cost is locating `apply`, not patching it. Two hints for that search:
`apply` calls eight distinct callees in one basic block, and the `where` argument is
dead (`(void)where`, `:515`), so the `"overlay"`/`"injector"` literals are folded away
and will not appear in `.rdata` — do not look for them.

### 5.2 The surgical patch, if `apply` must keep running

| Target | Patch | Effect |
|---|---|---|
| `debugger_attached` (`:177`) | `31 C0 C3` at entry | debugger branch never fires |
| `api_hooked` (`:213`) | `31 C0 C3` | hook branch never fires |
| `reverser_running` (`:148`) | `31 C0 C3` | process-name scan never fires |
| `in_virtual_machine` (`:251`) | `31 C0 C3` | hypervisor branch never fires (already dead, §6.1) |
| `integrity::intact` | `B0 01 C3` | always true |
| `bytecode_integrity` (`:117`) | `B0 01 C3` | always true |
| sealed-program compare (`:498`) | invert/skip the `jne`, or change the constant | VM result accepted |

All seven are leaf-ish, all are reached only from `apply`/`watchdog`, and the watchdog
re-evaluates the same predicates every 1400–2300 ms (`:431`) — so a patch applied to
memory must be permanent, not a one-shot at a breakpoint. A file patch is permanent by
construction.

### 5.3 What is *not* in the way

- `bytecode_integrity` hashes the first 256 bytes of the first executable section twice
  — once through the VM, once through a C loop over the same pointer (`:127-139`). Both
  sides read the patched bytes. It cannot see a code patch at all, anywhere, even in
  principle.
- Nothing hashes the file after start. `MSIntegrity` was the only candidate and it is
  inert.
- The watchdog's refusal is one function (`refuse`, `:407`) and its message does not say
  which check fired — but the five call sites are separate branches, so in a disassembly
  each check is `call <pred>; test al,al; jne <refuse>`, and patch targets are obvious
  once `apply` is found.
- `.text` is RWX after packing, and the mapped stub's code page is RWX by design (the
  mapper's `section_prot` gives EXEC|WRITE sections RWX — audit 03 S1).
- The one thing that does bite: if the artifact is signed and the consumer checks the
  signature, a patch needs resigning — and the pfx is in the tree (§2.6).

### 5.4 Effort

Finding `apply` in a stripped, unpacked image: 30–60 minutes with FLIRT-less IDA and
the callee set as a guide. Forty lines of Python to apply the patch, five minutes to
re-sign. A full "disable every guard" patch set is an afternoon; the one-byte version is
the same afternoon minus the surgery.

---

## 6. (d) Defeat the VM check

The phrase covers two different things in this tree, and they have different costs.

### 6.1 The hypervisor test costs nothing because it is not enforced

`in_virtual_machine()` (`MSSpoof.cpp:251-264`) reads CPUID leaf `0x40000000` and matches
four vendor substrings: `VBoxVBox`, `VMwareVM`, `KVMKVMKVM`, `prl hyperv`.

`apply()` computes it into bit 8 of `reasons` (`:480`) and then tests only `reasons & 0x7`
(`:485`) and `reasons & 16` (`:490`). **Bit 8 is never read.** The watchdog
(`:428-443`) does not call it at all. `diagnose()` returns it (`:461`) and only the self
test prints that.

So the check is decoration. Should a future build act on it:

- run under Hyper-V (`"Microsoft Hv"`), AWS Nitro (`"AWS Nitro"`), or any hypervisor that
  reports nothing at leaf `0x40000000` — none of the four strings match;
- or patch `in_virtual_machine` to `31 C0 C3` (§5.2) — it has exactly one caller and no
  inlined copy.

The comment at `:248-250` explains why the CPUID hypervisor bit alone was not used
(Memory Integrity sets it on ordinary machines) — the reasoning is sound, the result is
just never consulted.

### 6.2 The bytecode check is one equality against a constant

Two things run at `apply()`:

1. `vm::run(sealed_program, 10, 0x5EED5EED5EED5EED, value)` and
   `value != kExpectedResult` → refuse (`MSSpoof.cpp:494-501`).
2. `bytecode_integrity()`: VM-compute FNV over the first 256 bytes of the first
   executable section, compare with a C loop over the same bytes (`:117-142`).

`kExpectedResult` = `mix(0x5EED5EED5EED5EED)` (`MSVirtualMachine.cpp:33-51`). Recomputed
from the table in that file:

```
kExpectedResult = 0xBF5854E65631DD53
```

The comment above the table (`:10-16`) says the final step adds `0x94D049BB133111EB`; the
table and `mix()` both add `r3 = 0xBF58476D1CE4E5B9`. The comment is stale — recomputing
the comment's version gives `0x94D057344C7E0985`, which is *not* the shipped constant. A
reader who trusts the comment looks for the wrong number; the `.rdata` value is
`0xBF5854E65631DD53`.

Cheapest defeat, in order:

1. Overwrite the 8-byte constant in `.rdata` with the value the VM actually returns
   after whatever else you patched. One search, one write, no code patch.
2. Invert the conditional jump after the compare (`:498`). Two bytes.
3. Patch `vm::run` to `mov [rdx], <expected>; mov al,1; ret` — more work for less.

`bytecode_integrity` then passes regardless, because both of its sides read the same
memory (§5.3). The only way this check could ever catch a patch is if one side read the
file — it does not, and the structure of the function makes that unambiguous: the VM's
`Load8` window and the C loop are both handed `code`, the pointer to live memory.

### 6.3 Effort

Ten minutes including the search, once the image is unpacked (A1/A2). Zero if the target
is the hypervisor half, which was never wired to anything.

---

## 7. What would actually move the cost

Ranked by effect per line changed.

| # | Change | Effect |
|---|---|---|
| 1 | Invoke `pe_guard.py` in the guard block, and locate `.text` by entry point rather than name | restores the only file↔memory anchor; one script call, one function |
| 2 | Test `reasons & 8` if the VM check is meant to exist | turns dead code into a check, or delete it and stop claiming it |
| 3 | Remove `build-signing.pfx` and the `*.key` files from the tree; rotate | a patched image can no longer be resigned with the publisher's identity |
| 4 | Stop shipping `PrismShade-LogView.exe` (or its key) beside the installer | closes the free map of stage numbers that names every failing branch |
| 5 | Do not derive the PSA1 key from data in the shipped launcher | `--extract-kit` would stop being the cheapest path |
| 6 | Rename `.pskit` after embedding, or embed before obfuscation | removes the one named landmark in the launcher |
| 7 | Do not leave `.text` RWX after the decryptor runs | removes the free write window and the clearest stub signature |

Items 1 and 3 are the two that change the *class* of the artifact: today a patched build
needs no integrity work and no key material, because neither exists in the shipped file.
Everything else is a speed bump whose cost is already documented honestly by the tool
docstrings.

---

## 8. Checked, and what was not

Checked by reading, with line references above: the six pipeline tools, the build
script's step order, `MSIntegrity`, `MSSpoof` (both `apply` and `watchdog`),
`MSVirtualMachine` (table, `mix`, `run`, `fingerprint`), the stub's slot constants and
detour installers, the mapper's vtable clone and cave thunk, `MSSeal.h`, the launcher's
PSA1 path and `--extract-kit`, and `git ls-files` for key material.

Recomputed from source, not observed: `kExpectedResult` (`0xBF5854E65631DD53`) and the
pack-stub byte layout / key offsets (67-byte EXE, 73-byte DLL).

Not done: nothing was built, signed, packed, unpacked or run; no live client was touched;
no binary was disassembled. The effort estimates are engineering judgement, not
measurements — the ordering between them is the claim, not the minutes. The client's own
anti-cheat is out of scope and is not part of this pipeline; nothing here says anything
about it.
