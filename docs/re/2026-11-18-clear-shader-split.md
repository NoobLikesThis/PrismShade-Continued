# 18 Nov 2026 — clear as view source, copy on slot 9, cave nearest-first

Session record. Everything below is a measurement from `fixes-run.ps1` cells in this
tree, with the log line that produced it.

## What changed

| change | where | why |
| --- | --- | --- |
| relay starts at the clear (index 2), then the shader (index 3) | `MSDepthStub.cpp`, `install_om_detour_inner`, `publish_relay_patch` | the OM entry is the crash; clear is cold; slot 9 is where the reference issues the copy |
| OM and UAV entries never handed over | same | `gRelayEntry = first ? 3 : 4`, so indices 0 and 1 never publish |
| copy removed from the clear detour | `hook_clear_depth_body` | clear holds the view only; a copy issued there died 477 ms after entry |
| copy on slot 9, throttled to 4/s | `hook_set_shader` | 60/s stalls the picture ("crashed but stayed open, then timed out") |
| cave search: nearest reachable, 48-byte run | `find_code_cave` / `install_cave_thunk(nearTarget)` | the cave is the target of a 5-byte `E9`; a run 2 GB away cannot be reached, and the first run the snapshot offered was in `gdi32full` 127 MB out |
| flat surface when nothing is captured | `MSExternalDepth.cpp`, `PRISMSHADE_FLAT_DEPTH` (0..1, default 0.5) | keeps the stream running without re-joining |
| `HasSceneDepth` gate, coverage rule | `docs/re/friend-design-2026-11-18.md`, `failure-map-2026-11-17.md` | 100% coverage is a failure |

## The cave moved

```
before  cave thunk=0x7ffb583e4015 cave=0x7ffb58330000     gdi32full, 127 MB from the entry
after   cave thunk=0x7ffb50b00015 cave=0x7ffb50930000     d3d11, 0x1d0015 from its own base
```

Both are `MEM_IMAGE` padding inside an RX section, so the query-time shape is the
same. The difference is distance: the entry at `d3d11+0x158950` and the cave at
`d3d11+0x1d0015` are 0.5 MB apart, well inside rel32.

## The cells

```
cell A  clear patched, no copy on it            alive 124 s   clear=1296 held=1293   exit 0xC0000409
cell B  clear patched, copy on the clear        dead 15.8 s   stage 108 -> 84        0xC0000005
cell C  clear + slot 9 patched, copy on slot 9  dead 16.5 s   stage 108 -> 130 -> 84 0xC0000005
```

Cell C detail, with the new cave:

```
MANUALMAP om relay: cave thunk=0x7ffb50b00015 cave=0x7ffb50930000
MANUALMAP om relay: trampoline image=24 stolen=12 steps=4 patch=12 entry-flip=1
MANUALMAP watch t=130465us stage=108
MANUALMAP om relay: trampoline image=22 stolen=10 steps=3 patch=5 entry-flip=1
MANUALMAP watch t=245092us stage=84
MANUALMAP fault n=1 code=0xc0000005 rip=0x7ffb1e6cf030 info0=0x8
MANUALMAP watch client-gone t=704705us stage=84
```

Both entries landed, the cave is now reachable and in d3d11's own image, and the
client still exits with the same fault at the same address:

```
rip 0x7ffb1e6cf030   = 0x7ffb1e6c0000 + 0xf030
page MEM_FREE at t=0us and at the fault, 0x42d1000..0x5860000 across, no allocation base
```

The address does not change with the detour site — OM entry, clear entry, clear plus
shader, 5-byte or 12-byte patch. That is the strongest evidence yet that the fault is
not a code path of ours going wrong, but something the client does once *any* of its
d3d11 code pages has been rewritten. The next split is therefore: patch one page and
restore it after N ms (`PRISMSHADE_RESTORE_MS`), which the record already shows
survives a whole session at 2 s.

## Night: delivery route, measured cell by cell

| cell | shape | result |
| --- | --- | --- |
| A | manual map, clear entry patched, nothing copied | alive 124 s, `clear=1296 held=1293` |
| B | manual map, copy on the clear | dead 15.8 s, stage 108 -> 84 |
| C | manual map, clear + slot 9, copy on slot 9 | dead 16.5 s, same rip |
| D | loadlib, real `LoadLibraryA` of the stub | **alive 60 s**, `loadlib ok base=0xc000071c` |
| E | loadlib + `MsDxProbeAttach` export | alive 70 s, `attach=1 result=0xC000071C` |
| F | loadlib + bring-up builder (`PRISMSHADE_BRINGUP=1`) | alive 180 s, `no-export`, samples 0 |
| G | loadlib, handle + `GetLastError` parked in the client | `parked-handle=0x0 lasterror=0`, exit 0xC000071C |
| H | `LoadLibraryW` as the remote thread start | same 0xC000071C, handle 0 |
| I | load posted to the client's pool (`ZwSetIoCompletion`) | `no-pool pair 31 5` — no pair found |
| J | pool pairing by scanning `TP_POOL` for the port offset | `no-pool pair 32 5` — candidate pool never read |

What D through J prove together: **a thread we create in this client never runs** (two
call shapes, one status, nothing parked), and the pool dispatch never reaches
`NtSetIoCompletion` because the factory's `StartParameter` does not name a `TP_POOL`
on this build. The client lives through every one of these — 180 s, responding,
3:19-4:12 CPU — so none of them touches the client's state at a level it objects to.


## Night: worker-factory pairing, measured

| cell | probe | result |
| --- | --- | --- |
| K | dump, duplicate with SAME_ACCESS | every factory query refused `0xC0000003`, five handles, nothing printed |
| L | duplicate with `WORKER_FACTORY_QUERY_INFORMATION` (0x0008) first | `cls=7 status=0xC0000004` - class 7 is the one this build answers |
| M | size walk 0x18..0x100 | `0xC0000004` at every size, `size=0x0` |
| N | zero-length call to read the required length | `0xC0000005` - it writes the length anyway, so zero-length faults |
| O | size walk 0x08..0x800 | still `0xC0000004` at every size |

What the dump names: the client owns 5 worker factories and 23-32 completion
ports, io type index 40, factory type index 35, and `NtQueryInformationWorkerFactory`
class 7 is the class it answers - but it refuses every buffer extent tried between
8 bytes and 2 KiB, so `StartParameter` was never readable and the pool pointer
never came out. The TP_POOL port scan therefore still never runs, and the dispatch
still stops at `no-pool`.

Two things this rules out for the next cut: it is not the access right (0x0008 was
requested and the query reaches the class check), and it is not a small struct
that a 0x18 buffer would satisfy. What is left is that the buffer has to be the
exact native layout - the call wants the struct definition, not a length.


## Has this been fixed before? Yes - on a different client build

`HANDOFF.md` carries the receipt: `MANUALMAP tpio-dispatched` then
`MANUALMAP stub-started` (lines 53-54, 106-107, 263-264, 307-308), and the
2026-11-07 session records "This is the only mechanism proven to execute code in
this target." That was against `RobloxPlayerBeta` version `f0ea5da9412f4e35`.

The pairing code from that session is still in git HEAD and is the same shape used
now: `NtQueryInformationWorkerFactory(factory, 7, &info, sizeof(WorkerFactoryInfo))`
with `static_assert(offsetof(WorkerFactoryInfo, StartParameter) == 0x50)`, then
`ReadProcessMemory(pool + 0x40)` for the port. So on the old build the struct was
accepted at its declared size and `StartParameter` sat at `0x50`.

On `2c6fd5e0` the same call returns `STATUS_LENGTH_MISMATCH` for every extent
tried (8 bytes to 2 KiB), which means the struct layout changed: `sizeof` is a
different number now and `StartParameter` has moved with it. The port offset at
`+0x40` is therefore also stale.

## The direct route: measured 2026-11-19

The first cut posted a `TP_DIRECT` with `Callback` at +0 and `Context` at +8 and
reported `tp-no-port`. Three separate faults produced that one tag, and all three
are now measured rather than assumed:

1. The layout was wrong. `Callback` is at +0x38, behind a `TP_TASK` header
   (callbacks pointer, NUMA fields, list entry), with the lock at +0x20 and the
   completion list at +0x28 - xspyinj `Dependencies/Thread/Thread.h`. A callback at
   +0 would have been read as the task header even on a correct port.
2. Nothing could be duplicated. `manual_map_load_library` opened the target without
   `PROCESS_DUP_HANDLE`, so the type-index scan matched 23-27 completion ports and
   every `DuplicateHandle` failed with an error the old loop discarded. `poolprobe`
   opened its own handle with that right, which is why the identical snapshot
   duplicated the same handles there. The open now requests the right and the
   dispatch reopens the process by pid as a fallback.
3. The type index was rebuilt per handle: an 848-entry snapshot meant 848
   handle-table queries for a value that belongs to the type table. It is computed
   once now.

Cell 16:12 (`loadlib-cell.ps1 -Seconds 150 -MapDelaySeconds 70`):

    POOL direct handles=797 idx=40 matches=27 ports=27 dup-err=0 reopen=0
    POOL direct posted=1 ran=1 marker=0x0 last=0x0
    MANUALMAP loadlib pool-posted=1 stage=tp-ran 1 1
    MANUALMAP loadlib cave=0x7ffb5739c000 module=0x0
    client alive after 150s responding=True cpu=00:01:41 samples=0

The pool runs our page: the first posted port dispatched, and the cave stub's counter
moved. Delivery works. The load does not.

## The load itself: cell 16:17

`NtCreateSection`'s ntdll export is a jump thunk (`ff 25 00 00 00 00 b0 bf`) whose
slot points at a normal prologue `41 57 41 54 56 57 55 41`, not at a syscall stub, so
the old E9-only unhook never applied and the new thunk-following code still finds no
`4C 8B D1 B8` body to rewrite. With the load posted from a pool worker the client
exits `0xC0000005` one second after the injector returns; the result/error slots read
as zero because they are read from a process that is already gone.

Next: the crash is in the load path, not in the dispatch. Either the hook at the
export-thunk target is the loader block and has to be restored at the slot instead of
patched, or the module arrives by the manual-map route (alive 124 s) and its entry is
dispatched by this now-working TP route instead of by LoadLibraryW.

## Export thunk: tried, and why it does not matter

`ntdll!NtCreateSection` on `2c6fd5e0` is `E9` at the export, then `ff 25` with an
inline slot, then a normal prologue (`41 57 41 54 56 57 55 41`). Following the pair
and rewriting the slot was added; the scan that finds the real stub (`4C 8B D1 B8 4A
0F 05 C3`, SSN taken from our own ntdll) is in the same block. The load still dies:
the injector's own poll sees the client gone and the module never appears, because a
module loaded by the client's loader is a module in its loader list. That list is
what the client checks, not the syscall. No unhook fixes an enumeration.

## Manual map, re-added and hardened

`manual <pid> <dll>` is the delivery path again, with `manual-cell.ps1` as the driver
(`PRISMSHADE_BODY_STAGE=24`, `PRISMSHADE_BRINGUP=1`, swapchain patch on). What was
added on top of the existing mapper:

- metadata scrub in the shadow image before one byte lands: debug directory (PDB
  path), import descriptor DLL names, relocation blocks, and the export names the
  mapper already erased
- `IMAGE_LOAD_CONFIG.GuardFlags`/`GuardCFFunctionTable`/`GuardCFFunctionCount`
  cleared, so a guard-checked call through the image cannot fail as a CFG violation
  in a map that registers no bitmap
- headers zeroed before the sections are written and wiped again after the entry
- per-section protections only: `.text` RX, `.rdata` R, `.data` RW, nothing RWX
- entry dispatched through the client's own pool (no thread created); a 25-byte
  wrapper bumps a marker in the dispatch page and then jumps to the stub, so the
  port walk stops at the first port that actually ran it
- stub page written once and then dropped to `PAGE_EXECUTE_READ`
- non-null `ApcContext` on every posted completion, so a stray one is not read as
  "port closed" by an unrelated IOCP loop; the walk is capped at four posts when the
  stub cannot report

Measured, three cells:

    map-only            alive 120s  result=1        samples=0
    entry, patch=0      alive 150s  entry-result=0  stage=6  samples=0
    entry, patch=1      dead at 12s 0xCFFFFFFF      slot9+slot53 hooked, flip verify match=1

Stage 6 is `patchSwapchain == 0`: that run is a mapper test by construction and can
never sample. With the patch on, the entry runs, the capture hooks install and the
flip verifies, then the client terminates itself with `0xCFFFFFFF` twelve seconds in
- the death is the swapchain table write, not the map. The map, the entry and the
dispatch have all survived every guard so far.

## Table-swap only: the patch is gone, the client still ends

Body stage 18-24 now refuses every client write by construction: `build_call_trampoline`
returns before asking for an RWX page (132), the entry patch point returns before
writing (131), and `arm_om_breakpoint` never arms Dr1 (133). The host's flip is the
only write left. Measured:

    17:18  peak stage 132  dead at 751 ms 0xC0000005  samples=0
    17:21  peak stage 132  dead at 955 ms 0xC0000005  samples=0
    17:04  park tail      survived the injector, slot9+slot53 hooked, flip match=1, hung later

The tail is the variable that moved: with `Sleep(INFINITE)` (park) the client stays
up and the capture installs; with the return tail it is gone in under a second every
time. So returning from a `TP_DIRECT` callback is not safe on this client, and the
park is what hangs it later. Neither tail is a live shape yet - the worker has to be
handed to a thread the client created itself, not parked and not returned.

## What is still open

- the window shape: one page, restored on a clock, versus one page left patched
- sampling has never reported `samples > 0` in a live cell, so no frame has carried
  real depth since the 15 Nov clear capture
- 100% coverage on the fallback surface is not depth — see the coverage table
