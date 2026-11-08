# Sources rundown — 2026-11-08

Three trees were reviewed at the user's request. None of their code is copied;
what follows is what each one does, which ideas apply to PrismShade's depth
problem, what was rewritten in our own code, and what is blocked.

## 1. `baserobloxexternal` (CLAUDEAI)

An **external** cheat: no injection, no handle into the render path.

- Process: `CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS)` to find the pid, then
  `OpenProcess(PROCESS_ALL_ACCESS)` and `ReadProcessMemory` through a small asm
  wrapper (`luck.asm`).
- Module base: `CreateToolhelp32Snapshot(TH32CS_SNAPMODULE|SNAPMODULE32)` and a
  case-insensitive name match; no PEB walk.
- Renderer: `D3D11CreateDeviceAndSwapChain` into its own layered window, ImGui
  on top, `SetWindowDisplayAffinity(WDA_EXCLUDEFROMCAPTURE)` for streamproof.
- `src/game/rescan/rescan.cpp`: a watchdog state machine. Adaptive cadence
  (200/300/600/800/1500 ms) driven by game state, with a health check every
  3 s and a process check every 2 s. Its health check is a single
  `ReadProcessMemory` of the module's first bytes; failure sets
  `needsRescan`, and the whole offset set is re-read without restarting.
- Extras: Clipper2 (polygon clipping for ESP shapes), BLAKE3 (hashing), JSON
  configs per game.

**What it proves:** an out-of-process handle with full read rights on the live
client is survivable — that tool runs continuously. Nothing is loaded into the
target, and that is exactly why it lives.

**What it does not have:** depth. Its ESP is world-to-screen projection of
object positions, not a depth buffer. Nothing in it reads GPU resources.

## 2. `fuse driver`

Kernel driver, manual-mapped with a kdmapper-style mapper through a vulnerable
Intel driver, so it never needs a signature or a service.

- Offsets: the mapper passes a PDB-resolved block (EPROCESS pid/links/
  DirectoryTableBase/Peb, `MmPfnDatabase`, `MiGetPageTablePfnBuddyRaw`,
  win32k `NtUserGetCPD`) so the driver does not hard-code them.
- `physmem`: builds its own PML4/PDPT/PDE/PTE tables and remaps physical pages
  into a private CR3, giving read/write of physical memory without touching the
  target's address space.
- `cr3 decryption`: recovers a process's CR3 (DirectoryTableBase) by walking
  `_MMPFN` entries, which is what anti-cheat-protected processes hide.
- Comms: no device object at all. It hooks a win32k data pointer
  (`NtUserGetCPD` path) and exchanges commands through shellcode callbacks, so
  there is nothing in the object namespace to find.
- Commands: pid by name, CR3, module base/size, LDR walk, copy virtual memory,
  remove from system page tables, unload.

**Ideas worth taking:** handle-free reads through CR3; the "unhook and remove
from page tables" teardown; resolving kernel offsets from PDB data rather than
shipping hard-coded RVAs.

## 3. `FnDrvier` (nigctl)

Conventional driver shape, hardened loader.

- `DriverEntry` runs junk arithmetic first, resolves every import by hash (no
  IAT to scan), then calls `IoCreateDriver` with its own init routine.
- IRP dispatch keyed on IOCTLs: `0x1889` image base, `0x1999` read/write,
  `0x1299` CR3, `0x4299` PEB; each request carries a `Security` magic value
  (`0x1E2E3F`) as a cheap caller check.
- `core/mouse`: sends input through the driver (MouClass), not `SendInput`.
- `core/clean`: unload and trace cleanup.
- Usermode side: opens `\\.\WinKernelInterface`, `DeviceIoControl` per call.

**Ideas worth taking:** the "no imports, resolve by hash" loader, and the
request-magic + typed-struct contract. The mouse path is irrelevant to us.

## Blocker measured today

There is no WDK on this machine: `C:\Program Files (x86)\Windows Kits\10\Include`
contains only `cppwinrt`, `shared`, `ucrt`, `um`, `winrt`; `find` for `ntddk.h`
across Windows Kits returns nothing; there is no `Extensions` directory.

So neither of those driver projects can be built here, and neither can our own
`windows/driver/psdrv.c`, which already implements the same idea family
(`MmCopyVirtualMemory` + `KeStackAttachProcess` allocation behind IOCTLs
`0x880+`). A kernel route needs the WDK installed first.

## What we took, in our own code

`windows/external/MSExternalReader.{h,cpp}` — rewritten around the external
base's two good ideas, not its code:

- attach with the **narrowest** rights that work (`VM_READ | QUERY_LIMITED`,
  falling back to `QUERY_INFORMATION`), never `PROCESS_ALL_ACCESS`;
- module base from a bounded snapshot, accepted only after the first bytes
  validate as `MZ` + `PE\0\0` — the same health idea as their rescan, applied
  at discovery time so a reused address can never be trusted;
- bounded reads (16 MiB ceiling, address floor, overflow check) where a short
  read is a failure, not partial data;
- `probe <pid> [samples]` on the injector: attach, resolve the image, time N
  reads, report whether the target is still alive.

## What we rejected

- `PROCESS_ALL_ACCESS` — the loudest possible request for the same access.
- Their rescan state machine — ours captures one window, not a per-game state
  tree; a fixed-cadence probe plus re-attach is enough.
- BLAKE3, Clipper2, ImGui — no bearing on capture.
- Kernel mapping/patching as a delivery route: our own measurements say code
  that ends up in the client dies (see below), and a kernel write of a
  user-mode patch is still an in-process patch.

## Loader delivery test, same day (for the record)

- notepad + `PrismShadeRuntime.dll` via `LoadLibraryA` from the thread pool:
  module loaded, process alive.
- Roblox + `PrismShadeLoaderControl.dll` (benign): module loaded, dead < 8 s.
- Roblox + `PrismShadeRuntime.dll`: module loaded, dead between 16 and 24 s.
- Roblox + no injection: alive at 32 s.

The reference `rlbxldr` technique (unlink `LdrRegisterDllNotification` entries,
de-hook `NtCreateSection`, dispatch through the pool) works mechanically — the
module really is in the loader list — but the client still dies. Notification
unlinking and the section fix change nothing observable, which points at a
periodic module/memory scan rather than load notification.

## Where depth can come from now

1. **Synthesised depth (external, no client code).** Read camera transform and
   part geometry through the external reader, render our own depth buffer in
   the overlay. This is the only route that inherits the survival property we
   have measured, and it needs validated offsets.
2. **Kernel-level interception.** Needs the WDK, and still has to run our code
   in the client's context; the in-process death above is the risk it must beat.
3. **Window capture (already working).** Colour only; depth reads `none`.

Next step: `probe` against a live client to confirm the external read path is
survivable at cadence, then take route 1.
