# 19 Nov - the delivery shapes: six entries, one dead end, no samples

Client `RobloxPlayerBeta.exe` (WEAO-LIVE, version `2c6fd5e0`, stamp `0x4f25c703`).
Every cell is one manual cell: `manual-cell.ps1 -Seconds 150 -MapDelaySeconds 70`,
body stage 24 (table swap), `PRISMSHADE_BRINGUP=1`, `PRISMSHADE_PATCH_SWAPCHAIN=1`.

The delivery is a `TP_DIRECT` work item posted through the client's own completion
port (`POOL direct handles=~840 idx=40 matches=23..27 posts=1 ran=1`). What changed
across the session is only what the entry does once that worker calls it.

## The cells

| time | entry shape | stage seen | client | samples |
|------|-------------|-----------|--------|---------|
| 17:04 | `run_init` on worker, park tail | 49 | survived injector, slot9+slot53 hooked, `flip-verify match=1`, hung later | 0 |
| 17:12 | `run_init` on worker, return tail | 49 | dead 758 ms `0xC0000005` | 0 |
| 17:14 | same | 49 | dead 874 ms | 0 |
| 17:18 | return tail + guards (131/132/133) | peak 132 | dead 751 ms | 0 |
| 17:21 | same | peak 132 | dead 955 ms | 0 |
| 17:28 | `CreateTimerQueueTimer` entry, worker returns | 1 | dead 1.85 s | 0 |
| 17:31 | same + acceptance marker | peak **134** | dead 711 ms | 0 |
| 17:36 | `run_init` on worker, hold on named event | **4**, peak 132 | dead **91 s** `0xC0000409` | 0 |
| 17:50 | same, host signals event at 5 s | 4, peak 132 | dead **92 s** `0xC0000409` | 0 |
| 17:53 | private pool (`CreateThreadpool`) | **91** at first read | dead **396 ms** `0xC0000005` | 0 |

## What each measurement settled

**The inline patch is gone by construction.** Body stage 18-24 refuses three things
before they touch the client: `build_call_trampoline` returns before asking for an
RWX page (writes stage 132), the Present prologue patch point returns before writing
(stage 131), `arm_om_breakpoint` never arms Dr1 (stage 133). The host's table flip is
the only write left, and it does not land (`table-swap no-detour`).

**A thread of ours never starts.** `CreateThread` returns a live handle and never
runs the routine (measured 22:59, HANDOFF 15 Nov). Re-confirmed in code, not in a cell.

**A timer-queue callback is accepted and never runs.** Stage 134 proves
`CreateTimerQueueTimer(WT_EXECUTEINTIMERTHREAD)` returned success; the callback never
wrote even `run_init`'s first store (stage stayed 134), and the client was gone in
711 ms. So the API is taken and the thread is refused, same as `CreateThread`.

**The hold is not what kills the client.** With the worker held on a named event
forever the client ended at 91 s; with the host signalling that same event after
5000 ms it ended at 92 s, same `0xC0000409`. Releasing the delivery thread changes
nothing about the ending.

**The private pool is the fastest death.** `CreateThreadpool` +
`SetThreadpoolThreadMinimum(1)` + `CreateThreadpoolWork` + `SubmitThreadpoolWork`
reached a real bring-up stage (91) inside 400 ms and then went `0xC0000005` at
**396 ms** - the earliest death of any shape, and earlier than the borrowed-worker
routes it was meant to replace.

**Samples have never moved.** Every cell logs `capture no-request`,
`capture not-installed`, `table-swap no-detour`. `no-request` is the load-bearing
one: the cell runs the injector, not the overlay, so no capture request is ever
produced. Zero samples in these cells is not a depth-pipeline result.

## The entry as it stands

`windows/stub/MSDepthStub.cpp`, `DxCacheStartThread`:

1. validate `ManualMapArg`,
2. `stage = 1`,
3. `CreateThreadpool` + `SetThreadpoolThreadMaximum(1)` + `SetThreadpoolThreadMinimum(1)`
   + `CreateThreadpoolWork(init_pool_entry)` + `SubmitThreadpoolWork`, `stage = 136`,
   return - **this is the branch the next ticket tests**,
4. if the pool could not be built: `run_init(a)` on the delivery worker, then
   `OpenEventW(bridge + 0x900)` and `WaitForSingleObject(INFINITE)` on the host's
   release event, then return.

`windows/loaders/MSManualMap.cpp` creates `Local\ps-release-<pid>-<tick>`, writes the
name into the bridge at `+0x900`, and signals it 5000 ms after the entry reports
`started`.

Marker caveat, open: stage 136 is overwritten within microseconds by `run_init`'s own
stage writes on the pool thread, so 136 alone never proves the pool ran. A word
outside the stage field is needed before the next cell can be read as evidence.

## Open, in order

1. Prove or kill the private-pool branch with a marker `run_init` cannot overwrite;
   if the pool never ran, delete the branch and keep one delivery shape.
2. Run a cell **with the overlay up** so a capture request exists - that is the only
   way `samples` can move, and no cell so far has had one.
3. The 91-92 s `0xC0000409` ending is independent of the entries above and has not
   been explained.

## Rebuild and rerun

```bash
cd windows && cmake --build build-msvc --config Release \
  --target PrismShadeDepthStub prismshade-injector   # /WX: warnings are errors
# artifacts: windows/build-msvc/artifacts/{PrismShadeDepthStub.dll, prismshade-injector.exe}
powershell -NoProfile -ExecutionPolicy Bypass -File ./manual-cell.ps1 -Seconds 150 -MapDelaySeconds 70
# logs: manual-cell.log, manual-inject.log, manual-host.log
```
