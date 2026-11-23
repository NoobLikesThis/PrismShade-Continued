# Audit 03 — Manual map and loader delivery

Read-only audit of `windows/loaders/*.cpp` and `windows/loaders/*.h`.
Static read only: nothing was built, nothing was run against a live target.
Every finding names the file and line it lives on.

Scope reviewed:

| File | Lines | Role |
|---|---|---|
| `MSManualMap.cpp` | 6910 | the mapper: PE layout, relocs, imports, sections, entry, hooks |
| `MSManualMap.h` | 139 | `ManualMapArg` layout and the public delivery surface |
| `MSNtSyscall.cpp/.h` | 398 / 99 | direct syscall stub builder |
| `MSLoaderInject.cpp/.h` | 595 / 24 | LoadLibrary route + DLL-notification mute |
| `MSTpDispatch.cpp/.h` | 855 / 26 | thread-pool dispatch (`NtSetIoCompletion`, TP_DIRECT) |
| `MSSeal.h` | 80 | payload unseal |
| `MSWindowsInjector.cpp` | ~1000 | commands, architecture/mitigation preflight |
| `MSDebugHold.cpp/.h` | 67 / 19 | debug-object soak holder |
| `MSOffsetDump.h`, `MSLoaderPreflight.h`, `MSWindowsLoader.h` | — | records and preflight helpers |

---

## Ranked summary

| # | Sev | Finding |
|---|---|---|
| M1 | High | A second `start` on a live pid maps a second image and orphans the first |
| M2 | High | Cached base is reused on `start` with no image-identity check |
| M4 | High | `resolve_imports` binds imports against the **injector's** DLLs, not the target's |
| S1 | High | `section_prot` emits RWX; the "no RWX" invariant is false for packed payloads |
| S2 | High | Protections land before the entry, so a self-unpacking DLL faults on its own `.text` |
| S3 | High | Protection walk is unbounded: a crafted section table flips pages outside the mapping |
| N1 | High | The "every primitive goes through the syscall layer" claim is false |
| N2 | High | SSNs come from the on-disk ntdll with no cross-check — one servicing shift calls wrong services |
| L1 | High | `MSLoaderInject` hard-codes `NtCreateSection` SSN `0x4A` |
| H2 | High | Every failure path leaks the private, bridge, trampoline, stub and clone allocations |
| R1 | High | The per-pid records are unguarded `std::map` globals in a threaded host |
| R4 | High | `manual_map_rearm_clear` writes into a pid with no creation-time check |
| H5 | Med | Temp-file handoff is trusted: any local process can redirect the runtime's argument page |
| H6 | Med | The loader route writes the **unsealed** PE to `%TEMP%` and never deletes it |
| H7 | Med | `TerminateThread` on a stuck `LoadLibraryW` can leave the target's loader lock held |
| M7 | Med | Out-of-range sections are skipped silently; the image still runs with holes |

---

## 1. Manual map correctness

### M1 — a second `start` stacks a second image (High)

`MSManualMap.cpp:3127`

```cpp
if (!start) {
   const auto cached = remoteBases.find(targetPid);
   ...
}
```

The cache is consulted only on `stop`. `start` never asks whether this pid already carries a
map, and the success path unconditionally overwrites the record:

```cpp
// MSManualMap.cpp:5560
remoteBases[targetPid] = CachedBase{ ... };
```

A repeated `start` therefore maps a fresh view, runs a fresh entry, installs a second Present
hook and a second OM relay, and drops the pointer to the first image. The first image stays
resident and executable with no record, so nothing can ever unmap it and `stop` will only
address the second. On a target that is already sensitive to a standing mapped image, this
doubles the surface for no gain.

Fix: at the top of `map_internal`, when `start` is true, refuse if a record exists and its
creation time still matches (`return false` with a named stage), or unmap the old one first.
Silently replacing is the one option that must not exist.

### M2 — the cached base is not proven to still be ours (High)

`MSManualMap.cpp:3128-3138`

The reuse check compares the process creation time, which proves the *process* is the same.
It does not prove the view at `cached->second.base` is still committed, still ours, or still
the image we mapped. `image_identity` (`:2645`) already exists and is used by the offsets
path to read a PE timestamp and `SizeOfImage` from a remote base; it is not called here.

A start that reuses a stale base writes the payload, the control block and the entry stub
into whatever now occupies that address. Failures are not detected — `write_remote` will
happily succeed into another allocation.

Fix: before reusing, `RemoteQuery` the base, require `MEM_COMMIT`, require
`AllocationBase == base`, and require the record's own stamped identity to match
(store `SizeOfImage` + `TimeDateStamp` alongside `creation`).

### M3 — `stop` with no valid cache maps and enters a second copy (High)

`MSManualMap.cpp:3143-3158`, `:5562-5567`

When `stop` finds no cache, or finds it stale, control falls through to `VirtualAllocEx` and
maps the image so it has something to call `DxCacheEnd` in. That is a *second* mapping
created at teardown time, entered on a target thread, purely to run a stop export — and
`mappedNow` is then true, so the `else` branch at `:5566` (`if (!mappedNow) VirtualFreeEx`)
does not free it. The image is left resident.

Fix: `stop` must refuse when there is no valid record. That is not a degraded stop, it is
the correct answer: nothing was mapped by this process, so there is nothing to call.

### M4 — imports bind to the wrong process's modules (High)

`MSManualMap.cpp:552-588`

```cpp
HMODULE mod = LoadLibraryA(dllName);          // :560
...
fn = GetProcAddress(mod, ibn->Name);          // :578
...
iatThunk->u1.Function = reinterpret_cast<ULONGLONG>(fn);   // :584
```

`LoadLibraryA` runs in the **injector**. The handle returned, and every address
`GetProcAddress` produces, is an address in the injector's address space. Those values are
then written into the target's IAT and called by the target.

This is correct only when every imported module in the target is byte-identical to the
injector's copy *and* mapped at the same preferred base. Both assumptions fail routinely:

- a system DLL updated between the injector's load and the target's (or a redirected copy);
- a target that already had a module loaded at a different base than the injector picks;
- a target-only dependency (a client-specific DLL not present in the injector at all) —
  in which case `LoadLibraryA` fails and the whole map is refused for a dependency that
  exists in the target.

The codebase already has the right primitive: `remote_export_address` (`:1354`) resolves an
export out of the *target's* module. It is used for `ntdll`, `kernel32`, `d3d11` and `dxgi`,
and `resolve_imports` is the one place that does not use it.

Fix: `remote_module_base(dllName)` in the target, then `remote_export_address`, and refuse
when the remote module is absent rather than loading locally.

Three adjacent gaps in the same function:

- **Bound imports.** `desc->OriginalFirstThunk ? desc->OriginalFirstThunk : desc->FirstThunk`
  (`:568`) assumes `FirstThunk` holds RVAs when `OriginalFirstThunk` is zero. For a bound
  image (`TimeDateStamp != 0`) the thunks hold build-machine VAs, which are then read as
  `IMAGE_IMPORT_BY_NAME` RVAs. A packer or a build with `/BIND` trips this.
- **Delay-load imports.** `IMAGE_DIRECTORY_ENTRY_DELAY_IMPORT` is never resolved. The target
  runs `__delayLoadHelper2`, which calls `LoadLibrary`/`GetProcAddress` inside injected code
  — precisely the call the guard terminates the thread over.
- **TLS.** `IMAGE_DIRECTORY_ENTRY_TLS` is never called. Packers commonly do their unpacking in
  the TLS callback, so a protected payload will map successfully and then do nothing.

### M5 — no optional-header magic check (Medium)

`:3096` validates `Signature` and `FileHeader.Machine` but never
`OptionalHeader.Magic == IMAGE_NT_OPTIONAL_HDR64_MAGIC`. `NumberOfSections` and
`SizeOfImage` bounds catch most malformed input afterwards, but the header is trusted before
those checks run (`:3101`).

### M6 — the mapped entry RVA is never range-checked (Medium)

`:3204` → `:3214`

`find_export_rva` (`:632`) returns whatever the export function table holds. There is no
check that the result is `< SizeOfImage`, and forwarders (`rva` pointing inside the export
directory) are not rejected — `remote_export_address` *does* reject them at `:1397`, so the
two lookups disagree about the same file.

`remoteEntry = base + entryRva` can therefore name an address outside the image, and the entry
stub calls it (`:4244`).

### M7 — an out-of-range section is skipped and the image still runs (Medium)

`:3185-3186` and `:3239-3240` both `continue` when a section does not fit. The image is then
mapped with a hole where that section should be, protections are not applied to it
(`:1307`), and the entry still runs. A truncated or deliberately malformed file should be
refused at the header stage, not half-mapped.

### M8 — the exception directory is passed unchecked (Medium)

`:3279-3295`

`excDirRva`/`excDirSize` come straight from the disk header and are handed to
`RtlAddFunctionTable` with `count = size / 12`. Nothing verifies the range lies inside
`SizeOfImage` or inside a written section. A malformed file gives the target's unwinder a
table over arbitrary memory.

### M9 — metadata scrub order is right, but partial (Low)

`scrub_image_metadata` (`:731`) correctly runs after `resolve_imports`, and correctly zeroes
the debug directory, import DLL names, and relocation blocks. It does not touch the export
name strings when `erase_export_directory` bails out early (`:690-696`: the directory is
out of range, so only the data-directory entry is cleared — the names stay). Not exploitable,
just an inconsistency in what "scrubbed" means.

---

## 2. Section protections vs packed DLLs

### S1 — RWX is reachable and the comment says it is not (High)

`MSManualMap.cpp:41` claims "no RWX", `:813` repeats it. The implementation:

```cpp
// :814
if (executable && writable) return PAGE_EXECUTE_READWRITE;
```

A packed or protected payload routinely marks a section `MEM_EXECUTE | MEM_WRITE` (the
unpacker stub's own section). That section becomes RWX and stays RWX for the session. The
guarantee in the header is false for exactly the payload class this audit was asked about.

Decide which it is: either refuse `EXEC|WRITE` sections, or make the comment say what the
code does.

### S2 — protections land before the entry, so unpacking cannot happen (High)

`:4171` applies per-section protections. `:4490` dispatches the entry.

A self-unpacking DLL writes decrypted bytes into its own `.text` (now `PAGE_EXECUTE_READ`)
on first entry. The first store faults. The only way out would be `VirtualProtect` from
inside the target, which the guard kills — the file's own comments record that
(`:3516-3518`, `:826-831`).

So the loader supports *unpacked on disk* payloads only. That is a legitimate design
constraint for the shipped runtime, but it is not stated anywhere, and the header comment
implies the opposite.

### S3 — the protection walk has no upper bound (High)

`:1303-1317`

```cpp
const DWORD vsize = section->Misc.VirtualSize ? ... ;
const DWORD pages = (vsize + 0xFFFU) & ~0xFFFU;
protect_remote(process, base + section->VirtualAddress, pages, section_prot(...));
```

No check that `VirtualAddress + pages <= SizeOfImage`. The section-copy loop has exactly that
check (`:3239`); the protection loop does not. `NtProtectVirtualMemory` will protect from the
given base for the given length across allocation boundaries in the target, so a section table
claiming `VirtualAddress = SizeOfImage - 0x1000`, `VirtualSize = 0x100000` flips protection on
the slack page (which holds the live entry stub at `remoteBytes + imageSize`) and on whatever
follows.

Fix: clamp to `SizeOfImage` exactly as the write loop does, and refuse the whole map if a
section does not fit.

### S4 — page-shared sections: last writer wins (Medium)

Sections are section-aligned in well-formed images, so `align(VirtualSize)` never crosses into
the next section and the loop is equivalent to the loader. A packer that emits a
non-page-aligned `VirtualAddress` makes two sections claim one page; the second
`protect_remote` wins, so a code page can end up `PAGE_READONLY`. Refuse non-page-aligned
`VirtualAddress` rather than silently mis-protecting.

### S5 — the slack stays writable (Medium)

The whole view is `VirtualAllocEx(..., PAGE_READWRITE)` (`:3148`) and only mapped sections are
re-protected. The gap between the last section and `SizeOfImage`, plus the two slack pages,
stays `PAGE_READWRITE`. A normal load would not have a private RW region glued to the image
tail. Since the stub page lives there it has to be writable at some point — but it is
`PAGE_EXECUTE_READ` after `:4166`, and the region *between* the last section and the slack
could be `PAGE_NOACCESS` at no cost.

### S6 — `PAGE_NOACCESS` for a section with no access bits (Low)

`:823`. A section with `Characteristics & (READ|WRITE|EXECUTE) == 0` becomes `PAGE_NOACCESS`
in the target, where the loader would map it readable. Cosmetic, but it is a crash if it ever
happens.

---

## 3. Export lookup

### E1 — two copies of the same parser, already divergent (Medium)

`MSManualMap.cpp:632` `find_export_rva` and `MSNtSyscall.cpp:67` `read_export_rva` do the same
job. They already differ: the syscall copy checks `in_bounds(size, nameRva, 1)` before touching
the name, the mapper copy clamps with `min(128, size - nameRva)`; the mapper copy caps counts
at 65536, the syscall copy at the same value but different ordering. Two parsers over
attacker-controlled data means two places to get it wrong. Collapse to one.

### E2 — `erase_export_directory` is only half effective (Medium)

`:685-724` zeroes the module name, every export name, and the directory struct, then clears the
data-directory entry **in the shadow header**. For the manual-map route the header is zeroed
anyway (`:3228`), so the directory entry write is redundant. For the section route
(`manual_map_section`, `:6143`) the header is the kernel's and is never erased, so the
directory entry stays live while its contents are zeros in the target — a zeroed export
directory at a valid RVA is a scanner signature in its own right.

### E3 — `find_export_rva` reads `wanted[c]` without a length (Low)

`:663`. Safe today: both call sites pass a NUL-terminated literal or `PS_OBF` string. It is a
latent out-of-bounds read the moment someone passes a counted buffer.

### E4 — remote export names are read with one fixed-size read (Low)

`remote_export_address` `:1391` reads 127 bytes from `base + nameRvas[i]`. A name that ends
within the last 127 bytes of a page fails the read and is skipped — a correct export silently
missed. Retry with a shorter read (or page-clamped length).

---

## 4. Syscall layer

### N1 — coverage claim vs. reality (High)

`MSNtSyscall.h:8-16` and `MSManualMap.cpp:48-49` both claim every memory, process and thread
primitive crosses the direct-syscall layer. It does not. Direct Win32 calls in the mapper
alone:

| API | Uses (approx) |
|---|---|
| `ReadProcessMemory` | 60+ |
| `WriteProcessMemory` | 20+ |
| `VirtualAllocEx` / `VirtualFreeEx` | 15+ |
| `VirtualProtectEx` / `VirtualQueryEx` | 20+ |
| `CreateRemoteThread` | 1 |
| `CreateToolhelp32Snapshot` / `Module32*` | 8 |
| `OpenProcess` / `OpenThread` | 6 |
| `DuplicateHandle`, `DebugActiveProcess` | dispatch, debug hold |

`ProcessSuspension` (`:1007-1016`) resolves `NtSuspendProcess`/`NtResumeProcess` by
`GetProcAddress` — the exact user-mode surface the layer exists to avoid. `MSTpDispatch` uses
`NtQueryInformationProcess`, `NtQueryObject`, `NtSetIoCompletion`, `NtQueryInformationWorkerFactory`
and `DuplicateHandle` straight off the import table.

This is a documentation defect more than a functional one — the operations still work — but it
is the difference between "no user-mode hook sees the operation" and "most of them do", and
the anti-cheat analysis in the comments is written as if the former were true.

### N2 — SSNs from the on-disk file with no validation (High)

`MSNtSyscall.cpp:142-185`. The numbers are read from `%SystemRoot%\System32\ntdll.dll` on disk
and used verbatim. They are correct only while the disk file and the mapped image are the same
build. Windows servicing can leave the on-disk file updated and the loaded image old until
reboot; a staged update, a WOW64 redirection, or a system directory that has been touched by
anything at all shifts every number by one. The failure mode is not an error return — it is a
*different syscall* being invoked with the intended syscall's arguments.

Nothing verifies this: no call to the loaded `ntdll`'s own stub to compare numbers, no
`IsProcessorFeaturePresent`/version gate, no probe of a harmless syscall before use.

Cheap mitigation: call one stub (e.g. `NtClose(nullptr)`) and require
`STATUS_INVALID_HANDLE`; on anything else, refuse to initialize.

### N3 — all-or-nothing initialization (Medium)

`:174-182`. One missing export or one unrecognized prologue returns `false` and disables the
whole layer, including the eleven stubs that resolved fine. Falling back per-symbol to the
loaded `ntdll` address would degrade rather than break.

### N4 — no shadow space in the emitted stubs (Medium)

`:192-203`. `mov r10, rcx; mov eax, ssn; syscall; ret` with no `sub rsp, 0x28`. Correct for NT
calls in practice (the kernel does not read the shadow), wrong the moment one of these stubs is
reused for a Win32 wrapper. Worth a comment so the next person does not extend it.

### N5 — dead surface that reads like coverage (Medium)

`NtClose`, `NtCreateSection`, `NtMapViewOfSection`, `NtUnmapViewOfSection` are declared,
implemented and essentially unused: `map_internal` uses `VirtualAllocEx` (`:3148`), and
`manual_map_section` (`:6148-6151`) resolves the same two calls by `GetProcAddress`. The mapper
header comment (`MSManualMap.cpp:37`) still describes the `NtCreateSection` route as step 2.
Delete the dead wrappers or use them.

### N6 — `kFailure` is indistinguishable from a real refusal (Low)

`:36`, `:274`. `STATUS_UNSUCCESSFUL` when the layer never initialized looks exactly like a
kernel refusal. `initialize()` should be checked once by the caller and reported as a distinct
stage.

---

## 5. Error handling

### H1 — `GetLastError()` after an `Nt*` call reports nothing (High)

`write_remote` (`:152-163`) discards the NTSTATUS into a `DEBUG` line and returns `bool`.
Every caller then logs `GetLastError()`:

```cpp
// :3165-3167, and ~40 more
if (!write_remote(...)) {
   log("MANUALMAP write-section-failed section=%u error=%lu\n", i, GetLastError());
```

`NtWriteVirtualMemory` does not set the Win32 last error, so those `error=%lu` values are
whatever the *previous* Win32 call left behind. The one number that explains the failure is
printed only by the `DEBUG` line, which goes to stderr in a different format.

Fix: have `write_remote`/`read_remote`/`protect_remote` return or out-param the NTSTATUS, and
log that.

### H2 — allocations leak on every failure path (High)

`bail()` (`:3164`) frees the view and nothing else. Live allocations at the time of the first
plausible failure:

| Allocation | Size | Freed by |
|---|---|---|
| `privateData` (`:3268`) | 8 KB | nothing |
| bridge page (`:3314`) | 1 MB | nothing |
| trampoline (`:3660`, `:3677`) | 32 KB | nothing |
| context clone (`:5327`) | 544 B | nothing |
| `ownStub` / `fakePage` (`:4433-4436`) | 2 × 4 KB | nothing |
| code cave (`:932`) | 12 B in a signed module's `.text` | nothing |

None of these are freed by `stop` either. `stop` frees the view and erases the record; the
1 MB bridge, the trampoline page, the private argument page and any cave thunk in `dxgi` stay
committed until the target exits. On a client that runs for hours that is a standing footprint
and a standing detection surface.

### H3 — two teardown paths are compiled out (High)

```cpp
// :5535
static volatile LONG kClearSlackAfterEntry = 0;
// :5552
static volatile LONG kDropViewOnFailure = 0;
```

Both comments describe what *would* happen. Neither can run. `:5544-5554` returns `false` for
a failed start and leaves the entire mapping resident, which the comment at `:5546` states
plainly — but the comment above `bail()` still promises the opposite. Pick one behaviour and
make the two comments agree.

### H4 — `log()` is the only observability and it is a console (Medium)

`:110-117`. ~200 call sites, unbuffered `stdout`/`stderr`, no sink indirection, no severity, no
file. Several format strings carry stray escapes (`"MANUALMAP exec-region ... %s\x0a"` at
`:4193`). A GUI or service build has no console and loses everything. The `MANUALMAP watch`
spin at `:4755-5076` exists purely because the log is the only record — that loop is a
debugger written as a printf.

### H5 — the temp-file handoff is a trust boundary (Medium)

Three files in `%TEMP%`, keyed by pid only:

- `prismshade-maparg-<pid>.txt` (`:3994`) — the address the runtime reads to find its argument
  page.
- `prismshade-bridge-<pid>.txt` (`:3355`, `:6109`, `:6315`) — bridge base read back by
  `manual_map_bridge_address` (`:6838`).

Problems:

1. `%TEMP%` for the current user is writable by that user's other processes. Anything running
   as the same user can pre-create or rewrite `prismshade-maparg-<pid>.txt` and point the
   runtime at a page it chose. That is arbitrary argument struct delivery into the client.
2. No creation-time or PID-reuse guard on either file. A stale file from an earlier process
   with the same pid is accepted as current.
3. `manual_map_bridge_address` parses with `std::strtoull` and checks only `end != nullptr &&
   *end != 0` (`:6849-6852`) — a file containing `zz` parses as 0 and is then rejected, but
   `"0x41414141 junk"` is accepted with `end` past the junk and the size field parsed from
   whatever follows. No digit validation, no format check, no length check.
4. Neither file is ever deleted.

Given the runtime *only* learns where its argument page is from this file, this is the weakest
link in the delivery chain.

### H6 — the loader route leaves the unsealed payload on disk (Medium)

`MSLoaderInject.cpp:343-370`. When the payload is sealed, it is unsealed and written to
`%TEMP%\ps-loader-<pid>\<name>`, and that path is what `LoadLibraryA` is given. Nothing removes
it — not on success, not on failure, not at process exit. The entire point of the seal
(`MSSeal.h:4-15`) is that no PE exists on disk; this route puts one there permanently.

The same route narrows the path at `:434` (`imagePath.string()`) and passes it to
`LoadLibraryA`. A non-ANSI-representable user profile path fails with no distinct stage.

### H7 — `TerminateThread` on a stuck loader call (Medium)

`MSWindowsInjector.cpp:77-84`:

```cpp
if (waited == WAIT_TIMEOUT) TerminateThread(thread.get(), 0);
```

The thread is inside `LoadLibraryW`/`LoadLibraryA`. Terminating a thread that holds the
loader lock leaves that lock held forever: the target does not fail, it hangs, and every
subsequent module operation in the client deadlocks. A bounded wait is right; killing the
thread is the one way to turn a timeout into a permanent hang.

### H8 — the notification restore ignores failure (Low)

`MSLoaderInject.cpp:221-234`. Every `write_remote` result is discarded. A failed restore
leaves the client's DLL-notification list unlinked — its own load monitor silently off — with
no log line and no stage. The mute window is also the entire 10-second module wait (`:528`),
so an anti-cheat notification queue sees nothing for that whole period.

### H9 — bisect routes leak on several branches (Low)

`install_context_capture` (`:1050-1301`) frees the clone only on explicit failure
(`:1242`, `:1272`); the `noFlip` return at `:1259` leaves both the clone and both cave thunks
live. `wrapper_spy` (`:2072`) returns at `:2141` with the page committed. These are behind
flag files, not on the default route, but the bisect switches are exactly what gets used when
something goes wrong.

---

## 6. One map per pid

Four separate records, all keyed by `DWORD pid`:

```cpp
// MSManualMap.cpp:92-102
std::map<DWORD, CachedBase>  remoteBases;    // base + creation time
std::map<DWORD, std::uintptr_t> progressWords;  // no identity
std::map<DWORD, BridgePage>  bridgePages;    // no identity
// :175-181
DWORD gRearmPid; void *gRearmEntry; unsigned char gRearmPatch[12], gRearmOriginal[12];
```

### R1 — no synchronization at all (High)

`grep -E "std::mutex|lock_guard|unique_lock|CreateMutex|std::atomic"` over
`windows/loaders/` returns nothing. The host is a console **and** tray controller with
background work (`README.md:29-35`), so `start`, `stop` and `watch` can be in flight
concurrently. `std::map` mutation during a concurrent read is a data race, and the failure mode
is not a wrong answer — it is a corrupted map.

### R2 — `start` does not refuse, it overwrites (High)

Covered as M1. Recorded here because it is the core of the one-map invariant: the record is
written unconditionally on success and the previous entry is dropped without teardown.

### R3 — two of the three maps have no process identity (High)

`CachedBase` carries `creation` (`:86-88`) and is checked on reuse (`:3131`). `progressWords`
and `bridgePages` carry a bare address. After Windows recycles the pid:

- `manual_map_progress_address(pid)` (`:6858`) returns a pointer into a **stranger's** address
  space, and the caller reads it as a stage word.
- `manual_map_bridge_address(pid)` (`:6823`) returns a 1 MB region in a stranger's address
  space, and the reader treats it as depth frames.

Neither map is erased when a `start` fails partway, so a failed start leaves records for an
image that never ran.

### R4 — `manual_map_rearm_clear` writes by pid, unchecked (High)

`:6871-6892`

```cpp
if (!gRearmReady || pid == 0 || pid != gRearmPid) return false;
HANDLE process = OpenProcess(PROCESS_VM_OPERATION | PROCESS_VM_WRITE | PROCESS_VM_READ, FALSE, pid);
...
protect_remote(process, gRearmEntry, ..., PAGE_EXECUTE_READWRITE, &previous);
write_remote(process, gRearmEntry + 2, gRearmPatch + 2, 10);
write_remote(process, gRearmEntry, gRearmPatch, 2);
```

`gRearmPid` is a pid and nothing else — no creation time, unlike `CachedBase`. If the target
exits and the pid is reused, `pid != gRearmPid` passes, and this writes a 12-byte jump into the
new process's code at an address that used to be the old process's `d3d11` entry. It does not
read back the bytes at `gRearmEntry` to confirm they still match `gRearmOriginal` before
patching.

Also single-slot: two live target pids, one rearm state. The second map wins and the first can
never be re-armed.

### R5 — `stop` erases before it knows the outcome (Medium)

`:5562-5576`. `remoteBases`, `progressWords` and `bridgePages` are all erased before `:5590`
returns, and the erase happens regardless of whether `DxCacheEnd` returned `ERROR_SUCCESS` at
`:5543`. A failed stop leaves a live image with no record, so no later stop, watch or read can
find it.

### R6 — the record does not name the payload (Medium)

`CachedBase` holds base and creation time. It does not hold the DLL path, the image
`TimeDateStamp`, `SizeOfImage`, or the export that was used. A `start` of a *different* DLL
against a pid that already has a base reuses that base and writes the new image over the old
one (M2), then `stop` calls whatever export the new image happens to carry. There is no point
at which the code can answer "which image is mapped in this pid".

---

## What is right

Worth recording so the fixes above stay proportionate:

- Header parsing is bounded: `e_lfanew` range (`:3087-3094`), section count and `SizeOfImage`
  ceilings (`:3101-3108`), 64 MB file cap (`:126`).
- Relocations refuse a directory that points outside the image (`:599-600`) and bound every
  block against the remaining bytes (`:605-607`).
- Headers are zeroed **before** they cross the process boundary in the private route
  (`:3226-3232`), so no `MZ`/`PE` signature is ever resident.
- Export erasure, metadata scrub, CFG clear and cookie seeding all happen in the shadow image
  before it is written — the ordering is correct (`:3217-3223`).
- `ManualMapArg` carries `structSize` and the stub gates on it, which is the right way to
  survive a host/runtime version skew.
- The entry tail is located by pattern rather than by a hard-coded offset (`:4265-4282`), and
  the code refuses to dispatch when it is not found. That comment records a real bug and the
  fix is the right shape.
- `CachedBase`'s creation-time check (`:3131`) is the correct idea — it is applied in one of
  four places that need it.
- The entry wait drops out when the target exits (`:4618`) instead of sitting out the timeout.
- `NtProtectVirtualMemory` is used for the section protections rather than `VirtualProtectEx`,
  and the trampoline page is allocated writable-only and flipped around each write (`:3660`,
  `:3671-3676`) — the "no standing RWX in the client" rule is genuinely followed on the
  trampoline and the syscall stub page.
- `MSDebugHold` sets `DebugSetProcessKillOnExit(FALSE)` before anything else (`:53`), which is
  the correct order.

## Style and build hygiene (Low)

- `MSManualMap.cpp` includes `<cwchar>` twice (`:24`, `:27`) and `<tlhelp32.h>` twice
  (`:11`, `:1892`).
- Two separate `namespace prismshade::windows {` blocks close and reopen at `:6867-6869`.
- `:4382` logs `"stub-image entry=%llu"` with a literal `0`.
- `:456-464` contains an empty `if` branch with only a comment
  (`// present relay: not the entry the re-arm writes`) followed by a bare `else` — the
  condition is inverted relative to its comment and the block does nothing on one side.

## Not verified

- Nothing was compiled; there is no build check behind any of this.
- No live target was used, so every claim about runtime behaviour is read from the code and
  from the comments in it, not observed.
- `MSWindowsInjector.cpp` was read selectively (~340 of ~1000 lines); the findings attributed
  to it are the ones in the sections read.
