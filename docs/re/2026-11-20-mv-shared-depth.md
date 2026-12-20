# MV 2.7.1 — how their real depth works, measured

Date: 2026-11-20. Build under study: `MV 2.7.1 version-2c6fd5e09aaf4cfa`,
client `WEAO-LIVE-WindowsPlayer-version-2c6fd5e09aaf4cfa`.

Everything below is measured on this machine unless a line is marked *inferred*
or *not proven*. Every number can be reproduced with the scripts named at the
bottom.

## 1. The shape of it

MV is two processes:

| process | binary | role |
|---|---|---|
| producer/host | `eurotrucks2.exe` in the MV folder | owns the overlay window, creates the shared surfaces, composites |
| game | `RobloxPlayerBeta.exe` | renders; opens the shared surfaces and copies its depth into one |

The game exposes nothing. MV creates a **shared keyed-mutex texture** and a
**named control section**, the game opens both, copies its depth-stencil into
the shared texture once per frame, and MV samples it. No capture API, no
duplication, no readback over a pipe.

## 2. The objects

Found live in both handle tables:

```
client  handle 0xf20  access 0xf0007  SECTION  \Sessions\1\BaseNamedObjects\MVFrameMap-<id>-<clientpid>
host    handle 0xd00  access 0x2       EVENT    \Sessions\1\BaseNamedObjects\MVFrameDone-<id>-<clientpid>
```

- `MVFrameMap` — 4 KB, `SEC_COMMIT`, pagefile-backed, **read/write in the client**.
- `MVFrameDone` — event, host side.
- Name suffix carries the client pid in hex (`-0001C8F4` = pid 116980,
  `-0001ACB0` = pid 109744), so a stale mapper cannot attach to a new client.

## 3. The control block

Read live with `OpenFileMapping` (read-only) at 60 Hz for 600 frames:

```
+0x00  magic      0x4d564652  "MVFR"
+0x04  hdr_size   0x8
+0x08  version    3.1.2
+0x0c  seq        frame counter, +1 every presented frame (599/599, 60.1 Hz)
+0x10  width      1920
+0x14  height     1080
+0x18  constant   41
+0x1c  variable   28 -> 140 across a session
+0x28  6 x u32    resource ids: 0x40004a02 0xc0004b02 0xc00051c2 0xc00056c2 0xc0001f82 0x80006282
+0x70  u64        counter+timestamp pair, changes every frame
+0x78  u32        small value cycling 0x00-0xFF, wraps (ring/queue index)
+0x90..0x98       constant clock figures
```

The six ids are **not NT handles**: `DuplicateHandle` on each, and on each
16-bit low half, fails with invalid-handle (6) in both processes. They are
internal resource table indices.

## 4. The surfaces — format proof via ETW

Method: `logman start ... -pf providers.txt` with
`Microsoft-Windows-Direct3D11 {DB6F6DDB-...}` and `Microsoft-Windows-DXGI
{CA11C036-...}`, restart the pair under the trace, `tracerpt` to CSV.

Every 1920x1080 surface created with a shared flag, by pid, in a clean
client+MV start:

```
CLIENT  9 x R8G8B8A8_UNORM   MISC_SHARED_KEYEDMUTEX
        3 x R32_FLOAT        MISC_SHARED_KEYEDMUTEX
MV      3 x R8G8B8A8_UNORM   MISC_SHARED_KEYEDMUTEX
        3 x R32_FLOAT        MISC_SHARED_KEYEDMUTEX
```

Order inside every pair: colour (`R8G8B8A8_UNORM`) first, depth (`R32_FLOAT`)
second.

Sizes explain why the section census could never separate them:

```
1920 * 1080 * 4 = 7,912,960 = 0x7E9000  -> committed as 0x800000 (8 MiB)
```

Both formats are 4 bytes/pixel, both commit to 8 MiB, so the section handles
are indistinguishable by size. **`R32_FLOAT` is the depth surface,
`R8G8B8A8_UNORM` the colour surface.**

Caveat that cost a detour: `CreateTexture2D` is also emitted by
`OpenSharedResource` in the *opening* process, so pid attribution alone does
not prove who owns the allocation. Killing MV settles it — see §6.

Section census with MV attached (client 116980): `2 x 0x800000` plus one
`0x8000`. Fresh client with no MV: one `0x870000` (2048x1080x4) and no 8 MiB
sections at all.

## 5. Why it does not crash

Measured by killing MV mid-session (`Stop-Process`) with the client presenting:

```
before  client holds 0x800000 (MV-shared) + 0x870000 + 0x10000000 + small
kill    MV gone
+5 s    client Responding = True, window intact, 8 MiB sections gone,
        2 x 0x870000 (its own) remain, process still running
```

Four mechanisms, all visible in that measurement:

1. **MV owns the allocation, the client only opens it.** Peer death invalidates
   the client's wrapper resource, which is released; nothing dangles.
2. **Refcount, not pointer.** The client's own targets survive; it re-creates
   its own 2048x1080 pair and keeps running.
3. **Bounded waits.** Frame handoff is a keyed mutex + event, and the overlay's
   own panel reports the wait: `game waited 0.12 ms on its last frame`. A
   timeout returns an error and the caller skips a frame. An `INFINITE` wait
   would have frozen the client on kill; it did not.
4. **Instance-scoped names.** `MVFrameMap-<id>-<clientpid>`, session-local, so
   attach/detach and client restarts cannot collide.

Stealth side (measured, ten attach/detach cycles): client modules 121 → 121
plus `MSVCP140`, `VCRUNTIME140`, `VCRUNTIME140_1`, `D3DCOMPILER_47`; zero
executable private pages at every sample; zero inline patches in
`RobloxPlayerBeta.exe` and in the client's `d3d11.dll`; no MV strings; no pipes.

## 6. What is still unknown

1. **The per-frame copy.** Somebody must copy the game's depth-stencil into the
   shared `R32_FLOAT` surface 60 times a second, inside the client. Two
   independent 10-minute watches (module list, executable private pages,
   protection flips at 20 ms) found nothing resident. *Not proven* how the copy
   runs.
2. **How the client's device is found.** `OpenSharedResource` needs the client's
   `ID3D11Device`. Either a `D3D11CreateDevice` hook at startup, a swapchain
   vtable walk, or an early injection. Never caught in the act.
3. **The id table.** What the six resource ids map to, and the 3.1.2 protocol
   rules for them.

## 7. Next steps

1. Arm a **thread-creation watcher at 5 ms** on the client, restart MV, capture
   the remote thread's start address. That address names the loader stub and
   resolves unknowns 1 and 2 at once.
2. Repeat with the menu open under load — the copy path may only exist while
   something draws.
3. If no thread appears, the conclusion is that they inject and detach faster
   than a 5 ms user-mode sample; plan the clone on a resident module with a
   hardening pass instead of matching their footprint.
4. Capture the client's own device creation under ETW to pin the two 8 MiB
   handles to formats by creation order (already partially done: colour first,
   depth second, 1 ms apart).

## 8. What we shipped from it

`windows/bridge/MSSharedDepth.cpp` now publishes depth exactly their way:

- shared surface created with `D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX`,
- `IDXGIKeyedMutex::AcquireSync(0, 2 ms)` before `CopyResource`,
  `ReleaseSync(0)` after,
- a failed acquire is a skipped frame, never a block,
- surface re-created on resolution/format change, released when the device goes.

`windows/overlay/MSOverlayRender.cpp` consumes it the same way: opens the
texture, takes the keyed mutex with a bounded wait before sampling, releases
after the draw, and drops the surface when the handle changes or the open
fails.

## 8b. Footprint hardening (same day)

Six changes so the build stops announcing itself.  All built and tested.

| tell | before | after |
|---|---|---|
| PE signature in target | `MZ`/`PE` headers readable at the mapped base | `SizeOfHeaders` bytes (capped 64 KB) zeroed after mapping, before entry - `MANUALMAP header-wiped bytes=<n>`; measured 1024 on the shipped image, three confirmations (`pre-dispatch`, `pre-entry`, `headers-wiped ok=1`) |
| product name in named objects | `Local\PrismShadeRehunt-<pid>`, `Local\PrismShadeBreak-<pid>` | `Local\obj-<pid>-a`, `Local\obj-<pid>-b` (both sides derive from pid, so they still rendezvous) |
| window class | `PrismShadeHookProbe` | `D3DProbeWindow` |
| payload file name | `PrismShadeDepthStub.dll` in the loader and in target memory | `graphics_cache.dll` (`OUTPUT_NAME` in CMake, strings updated) |
| thread + pipe + log in the client | publisher worker started unconditionally | compiled out unless `PRISMSHADE_ALLOW_PIPE_PUBLISHER` (dev option, default OFF); both `publisher_start()` and `color_publisher_start()` return false when the bridge is the publisher. Verified: no depth pipe exists in the session, no publisher thread, no `capture-*.log` |
| injector handle | wide mask held for the life of the call | still wide (mapping needs it) but RAII-scoped per call: `Handle process(...)` at all three sites releases on return |

Verified: payload and injector contain **0** occurrences of `prismshade`
in both ASCII and UTF-16; `prismshade_stub_self_test` passes against the
renamed `graphics_cache.dll` (record 640x360, consumer opened, trampoline
probe ok); contract, depth-packet and colour-packet tests pass.

Still a flag by comparison: a private executable region exists at all, where
theirs measured zero executable pages. Closing that needs the transient-call
mechanism in §6/§7, not more scrubbing.

## 9. Reproducing this

| script | what it measures |
|---|---|
| `refs/mvunpack.py` | runtime page snapshot of the packed loader |
| `refs/xver_map.py` | old↔new build string anchors (95 anchors) |
| `refs/scan_resolved.py` | live import resolution |
| `refs/capture_d3d2.ps1` | D3D11/DXGI ETW around an MV restart |
| `refs/capture_pair.ps1` | clean client+MV pair under the same trace |
| `refs/framemap_sample.py` | 60 Hz decode of `MVFrameMap` |
| `refs/count_sections.py` | Section handles with sizes |
| `refs/probe_handles.py` | object type/name/size for a handle value |
| `refs/mapped_regions.py` | MEM_MAPPED views and their object names |
| `refs/image_diff.py` | inline hooks: live sections vs on-disk files |
| `refs/catch_payload.py` | suspend-on-trigger memory dumps |
| `refs/watch_new_sections.py` | timestamped first sighting of section handles |
| `refs/live_inject.ps1` | fresh client + first live inject attempt |
| `refs/live_inject2.ps1` | restart client, 80 s settle, inject, 20 s of presents |
| `refs/live_inject3.ps1` | same with 140 s settle (client inside a game) |
| `refs/inject_live4.ps1` | injects into an already-running client, background log |

Key artefacts on disk: `refs/mvpair.etl/.csv` (pair trace),
`refs/mv.etl/.csv` (MV-only trace), `refs/dump-caught*` (suspended dumps),
`refs/mv-overlay.png` (overlay proof), `refs/inject-live*.log` (live inject logs).

## 10. Live injection campaign (measured, same day)

Payload: `graphics_cache.dll` (the stub), mapped with `prismshade-injector manual <pid> <dll>`.
Every run below is a real Roblox client, entry dispatched through the thread-pool path
(`POOL direct posted=1 ran=1`, `pool marker=2 (ran)`), and every run ended with
`LOAD stage=manual-map result=1` and the client still `Responding=True`.

Loader work is green and repeatable:

```text
MANUALMAP mapped private-base=... size=57344
MANUALMAP pdata fn=0x7ffb5a950a90 table=... count=76
MANUALMAP release event=Local\ps-release-<pid>-<n>
MANUALMAP present-signature 48 89 5c 24 10 48 89 74
MANUALMAP dxgi-build remote-stamp=a95b76fb local-stamp=a95b76fb build-match=1
MANUALMAP swapchain-scan stats regions=2366 bytes=2891800576 hits=1
MANUALMAP header-wiped bytes=1024
MANUALMAP headers-wiped ok=1
LOAD stage=manual-map result=1
```

Capture is red in every run so far. The three independent symptoms:

```text
MANUALMAP first-om qpc=0 flip-qpc=0 delta-ms=-1 never-called
MANUALMAP detour-counts om33=0 om34=0 clear=0 held=0 samples=0 ok=0 shader=0
MANUALMAP om relay probe read=1 bridge=... seq=1 bytes=0
```

i.e. the Present detour is never entered, so the bridge never receives a frame.
**Bridge depth bytes measured: 0 on every run.**

What was ruled out, one measurement at a time:

| hypothesis | measurement | result |
|---|---|---|
| wrong payload | inject `PrismShadeRuntime.dll` | `MANUALMAP export-not-found name=DxCacheStartThread` - those exports live in the stub |
| wrong Present address | `present-derived ... build-match=1`, prologue `48 89 5c 24 10` | address correct |
| wrong slot (Present vs Present1) | vtable dump of the live object | slot 8 = `dxgi.dll+0x84c0` (Present), slot 22 = `dxgi.dll+0x89a0` (Present1) - both real; both are now patched in the copied table |
| d3d11 address delivered as Present | `hook-target[0..4]` logged with module+RVA | `[0]=dxgi.dll+0x84c0`, `[1..4]=d3d11.dll+0x153xxx` - delivery was always correct; the old `%u` log line mislabelled it |
| the chosen object is not the presenting one | `present-object[0]` is the only object pointing at any dxgi swapchain table | client presents through an instance the sweep does not find |

## 11. Present-path and factory probes (same day, later)

Two follow-ups were built to stop guessing which object presents.

**Present-path probe.** Every qword equal to the live Present/Present1 address is treated
as a candidate slot-8 entry; `hit - 0x40` is taken as the table base and verified by
re-reading slot 8. All four tables found are dxgi rdata (`dxgi.dll+0xd42a0`, `+0xd4668`,
`+0xd48d8`, `+0xd51b8`). **No game-module table presents**, so there is no Roblox
wrapper in the present path - the client calls dxgi directly.

**Window probe.** `EnumWindows` -> largest visible window owned by the pid:

```text
MANUALMAP render-window hwnd=0x10609ee tid=159580 area=2073600 class=WINDOWSCLIENT title=Roblox
```

**Factory probe.** Tables in dxgi rdata whose slot 9 and slot 10 both point into dxgi code
are factory tables; objects pointing at them are the factories to hook so new chains are
adopted at creation. Measured on a live client:

```text
MANUALMAP factory-table[0]=0x7ffb54762e08 slot9=0x7ffb546b8920 slot10=0x7ffb546ba8f0
MANUALMAP factory-object[0]=0x18007bdbdf0 table=0x7ffb54762e08
MANUALMAP factory-object[1]=0x18007bdbdf8 table=0x7ffb54762fa8
MANUALMAP factory-object[2]=0x18007bdbe80 table=0x7ffb547630b8
MANUALMAP factory-object[3]=0x18007bdbe88 table=0x7ffb547630f0
```

Factory objects sit in `RobloxPlayerBeta.exe`'s range (`0x18007bd...`) and hold dxgi
factory tables - that is the wrapper layer the swapchain sweep misses. The payload side
is in place: `capture_provide_factories` copies each factory table, points slots 9/10 at
`create_swapchain_detour` / `create_swapchain_hwnd_detour`, and `adopt_created_chain`
vtable-hooks the returned chain before its first Present.

**Blocked here:** the loader died between `factory-object[3]` and `factory-path total=`
(no `LOAD stage=manual-map` line, injector process gone, client untouched). Cause under
investigation: the factory table array is `tables[4]` while the collection logged more
than four candidates, so a stack overrun in the injector is the leading explanation.
No bridge reading exists for this run.

## 12. Open items

1. Fix the factory probe's table capacity (bounds the array by what the loop admits,
   log `factory-path total=` before the object scan) and rerun.
2. Prove adoption-at-creation: a `factory-adopted` counter must become non-zero, then
   `first-om` must leave `never-called` and `om relay probe` must read `bytes>0`.
3. Only then does the depth-format proof in §4 get a second, independent confirmation
   from our own bridge.
4. Still unknown from §6: how the client's device is located inside MV's flow, and the
   meaning of the six resource ids in `MVFrameMap`.

## 12b. Slot readout fix, single swap path, FF 25 scan (live)

- Slot 13 garbage (`2846195000936`) was the thunk address written at `bridge+0x7C0`, overlapping the fifth slot (`0x7A0 + 4*8`). Thunk moved to `0x7D0`; readout now `9..13 = 0,0,0,0,0`.
- Duplicate swap path removed: the stub no longer scans its own image; only the loader polls and writes.
- Added `patch_delay_thunks`: scans `RobloxPlayerBeta.exe` and `.dll` code for `FF 25 disp32`, resolves the RIP-relative qword slot, and swaps it only if it holds `dxgi!CreateDXGIFactory1` (`0x7ffb546a03e0`). Data write, no instruction bytes.
- Live result: `factory-pointer-poll swapped=0`, no `factory-thunk` lines in either module; `factory-counters tables=8 hooked=8 adopted=0 attempts=0`; bridge bytes 0; client `Responding=True`, window present.
- Conclusion: the client does not keep the dxgi export in a data pointer and has no `FF 25` thunk for it in either module at injection time.

## 12c. Shared bridge layout, duplicate scan removed, MV route answered

- `windows/bridge/MSBridgeLayout.h` now owns every factory-page offset. The fault
  record at `0x760` and its register snapshot at `0x7A0` had been silently landing
  on the factory counters (`0x780`) and the slot counters (`0x7A0`/`0x7C0`) - that is
  where the "slot 13 garbage" and the counter oddities came from.
- Two collisions found while moving it: `0x780` was both the fault thread id and
  `factory-counters[0]`; `0x900` was both the release-name block and the new counter
  base. Final layout: counters `0xB00` (4 x u64), slots `0xB20` (5 x u64), thunk
  `0xB50` (u64); fault record `0x760`-`0x7F8`, stack `0x800`, release name
  `0x900`-`0x980`.
- The host-side data-pointer scan (`swap_factory_pointer_in_module`) is deleted. The
  `FF 25` slot patch is the only swap path.
- Live verification: `factory-slots 9..13 = 0,0,0,0,0`,
  `factory-counters tables=8 hooked=8 adopted=0 attempts=0`,
  `factory-pointer-poll swapped=0`, bridge bytes 0, client `Responding=True` with a
  window.
- MV's client half does not intercept chain creation: an in-client DLL reads the
  swapchain pointer from client memory at per-build offsets, validates it, takes the
  device off it, and hooks the immediate and deferred context vtables. ReShade is
  presentation only. Corrected section in `docs/re/mv-route.md`.

## 12d. DEADLY: every write MV's shape needs, measured on this client

Three live runs, all with the same outcome — the window is gone while the process
stays up. Treat each of these as fatal, not as a tuning problem:

| write | where | result |
|---|---|---|
| swapchain vptr swap (`PRISMSHADE_PATCH_SWAPCHAIN=1`) | client's own chain object | window gone |
| deferred context vtable slot 9 patch | d3d11 read-only vtable page | window gone |
| RTTI + holder discovery added to the injection path | reads during manual map | window gone (same shape) — **not isolated** |

The third row is not proof that reading kills: that run also carried the deferred
hook and the discovery block at once, so the cause is unattributed. What is certain
is the read-only `dump` command survived repeatedly, so discovery belongs there and
not in the mapper's run until it is isolated on its own.

**What is rolled back:** `hook_deferred_context`, its bridge slot `0xB58`, the loader
log, the RTTI/holder/handoff block in the manual-map path, and `refs/run_swapchain.ps1`.
`windows/loaders/MSManualMap.cpp` is at HEAD plus the shared-layout constants only.

**Workaround that survived:** `prismshade-injector.exe dump <pid>` — read-only, writes
an offsets folder, client alive at the end. Live output for this build:

```
MANUALMAP dump client=RobloxPlayerBeta.exe base=0x7ff734630000 size=0x9368000 stamp=4f25c703
MANUALMAP dxgi-build remote-stamp=a95b76fb remote-size=1323008 local-stamp=a95b76fb
MANUALMAP present-derived 0x7ffb546984c0 build-match=1
MANUALMAP dump wrapper base=0x22c2e417b80 table-rva=0x704e048 field=0x80 score=24
alive=True
```

**Our offsets were wrong for this build.** The header carried `0x19530` as the
expected Present RVA (a ReShade-era dxgi). The live module resolves Present at
`dxgi+0x84c0`, and the dump agrees:

```
present_rva            0x84c0
swapchain_object       0x22c703c2020
swapchain_vtable_rva   0xd42a0
swapchain_present_index 8
```

So the per-build feed is `present_rva 0x84c0`, `swapchain_vtable_rva 0xd42a0`, chain
vtable slot 8 — not the old constants. Anything comparing against `0x19530` will
report a false mismatch on this client.

## 12e. Crash-free path, chosen from the record

Everything that enters the client has died: thread, timer callback, private pool,
context table, chain vptr, deferred vtable, Present prologue. The only contact that
has never killed it is `dump <pid>` — read-only, no map, no write.

So the next depth route is built around that boundary:

1. **`dump` supplies the numbers** (already working): `present_rva 0x84c0`,
   `swapchain_vtable_rva 0xd42a0`, `swapchain_object`, client stamp `0x4f25c703`.
2. **The host publishes a read-only capture request** into the bridge page the stub
   already owns (`pw::BridgeCaptureOffset`, slots 0-5) and arms the mode word at
   `0xA58 = 2`. That path calls `attach_context(swap, false)` — `GetDevice` and
   `GetImmediateContext` only — then `arm_read_only_sampler()`, which copies the
   bound depth view on its own threadpool timer. No client object is written.
3. **What is still missing is the host half of step 2**: the loader never writes
   `0xA00/0xA08` (DSV anchor + heap candidates) or `0xA58`. Until it does, the
   sampler is never armed and `samples=0`. That is the next build, and it is
   read-only on the client side by construction.

MV research next step (from `2026-11-20-mv-loader-trace.md` §6): their injector step
is absent from the artefacts we hold, so the useful move is to dump the MV loader
*after* it reports an attach and compare the client's private executable memory with
a baseline dump. That is the only way to see the module that finds the chain by
offset — everything else about their client half is already read.

## 12f. Read-only sampler: armed live, client gone

The host half was built and run. With `PRISMSHADE_READONLY_SAMPLER=1` the injector
resolved the `ID3D11DepthStencilView` vtable from a local WARP device, translated its
RVA onto the client's d3d11, scanned the client's private heaps read-only for objects
wearing it, and published anchor + candidates + `0xA58 = 2`. The payload then took the
`attach_context(swap, false)` path and armed `arm_read_only_sampler()`.

**The client's window went away.** This run carried one change, so unlike §12d the
cause is attributed: the sampler arm path itself — `GetDevice`/`GetImmediateContext`
on the live chain plus the private-pool timer — is fatal on this client.

Two earlier sampler attempts also died before arming, which is what the diagnostics
were for: `D3D11CreateDevice(HARDWARE)` fails in the elevated session, WARP works, and
a typeless depth texture needs an explicit `D3D11_DEPTH_STENCIL_VIEW_DESC` or
`CreateDepthStencilView` is refused. Those are host-side and harmless; the fatal step
is in the client.

**Rolled back:** the arming call and `arm_read_only_sampler` host helper are deleted;
`PRISMSHADE_READONLY_SAMPLER` no longer exists. The FF 25 in-image patch stays, gated
behind `PRISMSHADE_FF25_PATCH=1` and off by default, so no default run can touch it.

**State of the record:** every in-client contact measured so far is fatal — thread,
timer, private pool, context table, chain vptr, deferred vtable, Present prologue, and
now the read-only attach + sampler timer. The only contact that has never killed the
client is `dump <pid>`, which maps nothing and writes nothing. Any depth route that
needs code or a timer inside RobloxPlayerBeta is closed by measurement; the remaining
family is external — read the frame the client presents (desktop duplication / capture
of the window) or obtain depth from a producer that already runs in the client by the
client's own choice.

## 12g. MV, measured live on this build (2026-11-21)

The matching artefact `MV 2.7.1 version-2c6fd5e09aaf4cfa` exists in Downloads and was
run against the same client version. No elevation was needed for either process.

```
pid 107108   mv-running=True   client alive=True   window=10951400
modules-before=112 modules-after=116
new-modules=MSVCP140.dll,VCRUNTIME140.dll,VCRUNTIME140_1.dll,D3DCOMPILER_47.dll
client threads=79
```

What that settles:

1. **The client payload is not a listed module.** After MV attaches, the client's
   module list grows by four *dependency* DLLs and nothing else; no MV-named module,
   no addon DLL. The payload is mapped and unlinked, exactly the footprint §5 measured.
2. **The four new modules are the tell.** MSVC runtime plus `D3DCOMPILER_47` means the
   in-client payload compiles shaders and was built with MSVC - it loads its own deps
   from disk, which is why they appear in the module list while the payload does not.
3. **ReShade is not in the client.** `MV .../ReShade.log` names
   `eurotrucks2.exe` (MV's own host, PID 55700) as the loaded process and
   `MV .../dxgi.dll` as the module. ReShade 6.8 lives in MV's overlay, confirming the
   18 Nov correction and contradicting the older "ReShade is the client's dxgi" line.
4. **Depth is shared while MV is attached.** The client holds four Section handles; one
   is exactly `0x800000` (depth-sized, unnamed) and one `0x870000` = 2048x1080x4 (its
   own colour). MV's overlay consumes the first.
5. **The client survives all of it** - window present, 79 threads, no new visible
   threads beyond the dependencies loading.

So MV's client half is: an unlinked in-client image that loads MSVC + D3DCompiler,
hooks the context it needs, and publishes a depth-sized section. That is the shape to
copy, and the missing piece remains how its entry runs without the thread creation this
client refuses - the doc's §7 next step (5 ms thread watcher) is still the way to see
it, and it needs a run with elevation.

**Our own attempt at the same footprint failed:** copying `out/launcher-kit/client`
(ReShade 6.8 `dxgi.dll`, `ReShade.ini`, addon, preset, shaders) into the client folder
and launching produced a client with no window (`MainWindowHandle=0`), so that
deployment was removed again. ReShade as the client's dxgi is closed on this build,
consistent with the hard rule in `friend-design-2026-11-18.md`.

## 12h. The payload, found: an unlinked image section, and the real hook (2026-11-21)

A second live run, this time with a region census instead of a module census. Client
pid 111868, MV pid 48580, `MVFrameMap` section present, window intact for the whole
run. The payload is at **`0x7ffaaf400000`**, `MEM_IMAGE`, not in the module list, and
its `.rdata` holds `MVFrameMap-`, `[Depth Candidate]`, `[Hooks] Deferred context
vtable` and `[Render Thread] ... TIME_CRITICAL`.

The earlier censuses missed it for two reasons, both in the tooling: the walk stopped
at the first unqueryable gap, and its address bound (`1 << 46`) is below the module
range on x64 (`0x7ffa...` = 140 TB). With the bound at `0x7fffffffffff` the image is
the first hit. `refs/mv_payload_locate.py`, `refs/mv_scan_all.py` and
`refs/mv_grab_image.py` are the corrected tools; `refs/mvpayload/image.bin` is the
reassembled 1.8 MB allocation.

What the disassembly settles (full write-up in `docs/re/mv-route.md`):

- delivery is an **image section**, not a private allocation: `MEM_IMAGE`, section
  protections, headers intact - the same VAD type as a listed module;
- the payload starts its **own thread** (`_beginthreadex`) and sets it TIME_CRITICAL;
- the hook is **one 8-byte write into d3d11's live vtable page** at `vtable + 0x108`
  (slot 33, `OMSetRenderTargetsAndUnorderedAccessViews`), done under a temporary
  `VirtualProtect`, plus the same slot on a deferred context's table obtained with
  `CreateDeferredContext` and released at once. The object's vptr is never touched;
- the detour reads `r9` (the DSV), takes `GetResource` + `QI ID3D11Texture2D` +
  `GetDesc`, scores `bind & 0x40`, and copies into its own shared `R32_FLOAT` surface.

Our install was the opposite of that in the one place that matters: `attach_context`
copied the table and swapped the object's vptr, which is the write this client ends
on. It now uses MV's shape - `patch_live_slot()` writes slot 32 and slot 33 of the
live table, plus slot 33 of a deferred table, and only falls back to the copied table
if the page refuses the protection change.

The same disassembly exposed an off-by-one in this tree: `OMSetRenderTargets` is
slot 32, the UAV variant 33, `ClearDepthStencilView` 52. The tree had 33 / 34 / 53,
so `om34` was counting `OMSetBlendState` (never given a depth view, which is why it
was always 0) and the "clear" detour was on `GenerateMips` (whose second argument is
a shader resource view). Corrected in the stub; the same constants in
`windows/proxy/MSDxgiProxy.cpp` and `windows/loaders/MSManualMap.cpp` still carry the
old numbering and were left alone because neither is the live path.

[Corrected 2026-12-20: the off-by-one was in this reading, not the tree.
`ID3D11DeviceContext` puts `OMSetRenderTargets` at 33, the UAV variant at 34,
`ClearDepthStencilView` at 53 and `GenerateMips` at 54. The stub's 33/34/53 was right;
the 32/33/52 tree this paragraph describes does not exist at `060cb4e`, and the stub now
carries `static_assert`s anchored on slot 53.]

**Verified:** the stub builds, and `prismshade_stub_self_test` - rebuilt, because the
old binary predated the current `ManualMapArg` - passes against the new install:
`STUB entry ok stage=5`, `record 640x360`, `consumer opened`, `trampoline probe`.
That test drives a real hardware D3D11 context through the patched live vtable slot
and gets a depth record back, so the install path is exercised, not just compiled.

**Not verified:** the same change against the live client. That needs an injector run
(elevation), and it is the next step: map `graphics_cache.dll` with the section route
(`manual_map_section`, which produces the `MEM_IMAGE` footprint above rather than the
default private commit), then read `om33`/`samples` from the bridge.

### 12h.1 The three live runs (2026-11-21, user present for UAC)

| run | route | result |
|---|---|---|
| A | `manual`, no `PRISMSHADE_PATCH_SWAPCHAIN` | mapped at `0x266ad9d0000`, entry `stage=6`, client alive with its window, nothing installed (the stub's map-only branch) |
| B | `manual`, `PATCH_SWAPCHAIN=1`, `BODY_STAGE=24` | client exited `0xC0000141` 376 ms after entry, `stage=75` = `start_paced_producer`'s timer queue |
| C | `mapsection` + bring-up | refused before entry: `0xC000001F` for a read-only view of an executable image section, then `0xC0000022` for an RWX section create |

What each run taught:

- The map-only run is clean: private delivery, headers blanked, client keeps its
  window. That is the third independent confirmation of §12d's rule.
- Run B never reached the new install. The stub went to the producer route, which
  starts a timer queue inside the client - the exact contact §12f measured fatal -
  and the client died at that stage, not at a vtable write. The argument page's
  `bodyStage` is the thing to read back before the next run, not assumed.
- Run C is a delivery detail, now fixed: an image section has to be created and
  viewed `PAGE_EXECUTE_READ` (RWX is refused with `STATUS_ACCESS_DENIED`), and the
  writable sections then get `PAGE_READWRITE` from the host before the entry runs.
  `manual_map_bringup_section()` does that, resolves `DxCacheStartThread` as
  `base + export RVA` (a section view has no module-list name), commits the bridge
  and calls the entry with `patchSwapchain=1, bodyStage=24`.
- The final section-route attempt was not executed: the elevation prompt timed out.
  That run is the one that actually tests MV's install end to end.

### 12h.2 Run D: the OM route was reached, and the detour body is what kills it

`stage=75` in runs B and D is **not** the producer.  `start_paced_producer` sets 75 at
line 1508, but `install_om_detour_inner` sets it too (line 2267), and the later set is
the one that survives: the watch reads the word after the entry thread has already
gone further.  Run D (client 3696, launched with `PRISMSHADE_OM_ONLY=1` so the body
stage could not be misread, `patchSwapchain=1`, `bodyStage=24`) therefore did reach
MV's install:

```
MANUALMAP om entry=0x7ffb50a88950 clear=0x7ffb50acbcd0 seeded=1/1
MANUALMAP watch t=0us stage=75
MANUALMAP watch client-gone t=391126us stage=75
WATCH exited code=0xc0000141
```

75 means: the object's table was readable, `table[32]` held an entry, and that entry
was neither null nor already ours.  The next step after that breadcrumb is the Dr1
arm on every thread - the same arm that ended the 19 Nov cells - and the client died
391 ms in, before any record was published (`steps=0`, no `om33`).

So the install point is right and reachable.  This section first read the death as a
body fault; 12h.3 disproves that - a bare forward dies the same way, and write-and-
restore survives.  The client rejects the changed slot value, not the write and not
the body.

### 12h.3 The minimal body, and what the client actually rejects (2026-11-21)

Four runs, all `patchSwapchain=1`, one slot, no sampling, no producer, no Dr1.  The
switch is `PRISMSHADE_OM_ONLY`, set in the client's own environment at launch, because
the argument page could not be trusted to deliver a body stage.

| `OM_ONLY` | body stage | what was in slot 33 | result |
|---|---|---|---|
| 2 | 25 | `hook_om_record`: stores the DSV, counts, forwards | died, `0xC0000141`, 422 ms |
| 3 | 26 | invalid: `attach_context` took the full path, page refused, vptr fallback ran | died, 443 ms (explained by the fallback) |
| 4 | 27 | hook written, then the original pointer written back - bytes identical | **survived the whole 45 s watch** |
| 5 | 28 | `hook_om_bare`: forwards only, no record body at all | died, `0xC0000141`, 457 ms |

The bisect is clean and it says something different from 12h.2:

- The page write, the `VirtualProtect` pair and the private copy are **not** the
  trigger.  Write-and-restore left the page private and the client lived 45 s.
- A **changed slot value** is the trigger.  Both a real body and a bare forward died at
  ~0.45 s; the difference between them is nothing the client can see except the pointer.
- The body itself is therefore untested, not disproven: `om33` never moved, no record
  was published, and the client was gone before any call into it could be observed.
- `attach_context` must take the minimal branch for every bisect stage.  Stage 26's run
  proved the cost of not doing that: it fell through to the copied table and the vptr
  swap, which is the write that has ended every run that made it.

The shape of the remaining problem: MV's payload writes the same slot and lives.  Two
candidates, in order of test cost - (a) the client baselines d3d11's live table early
and compares it, so a write at t+150 s is always caught, and MV is installed at launch;
(b) MV's write lands in a table it owns (the deferred context it creates) and the
immediate table only appears in its code path without being the live one.  (a) predicts
an inject-at-launch run survives; (b) predicts it does not.  That is the next run.

### 12h.4 What MV's install actually writes (decoded, 2026-11-21)

Disassembled `refs/mvpayload/image.bin` at the install (RVA `0x3bd0`) with
`refs/mv_find_slot_write.py`.  The sequence, in order:

```
0x3b51  mov  rsi, [rbx]                 ; rsi = the context's live vtable
...
0x3d54  lea  rcx, [rsi + 0x108]         ; the slot, exactly where we write
0x3d5e  mov  edx, 8                     ; one pointer
0x3d6a  mov  r8d, 4                     ; PAGE_READWRITE
0x3d70  call VirtualProtect
0x3d7d  test eax, eax / je skip         ; a refused page is skipped, not retried
0x3d81  mov  rax, [rsi + 0x108]         ; save the original
0x3d99  mov  [rip + 0x6448], rax        ; into a payload global
0x3d76  lea  r15, [rip - 0x4ad]         ; r15 = 0x38d0, INSIDE the payload
0x3da5  mov  [rsi + 0x108], r15         ; the write
0x3dac  call VirtualProtect             ; old protection back
```

The same three-step (protect, save, write, restore) is then repeated for a second
context table at `rbx + 0x108`, and the swapchain table is patched the same way after
a single `VirtualProtect` of 0xa0 bytes: `[rbx+0x40] = 0x1f30` (Present) and
`[rbx+0x68] = 0x20f0` (ResizeBuffers), both payload addresses.

So MV's slot value is **its own payload address**, not a d3d11 address.  The
"the client can see the pointer is not d3d11" explanation is dead: MV puts a foreign
pointer in the same slot and lives.  Our `patch_live_slot` is already the same four
steps in the same order.

The remaining difference is delivery and timing, and the first section run says the
delivery alone is not enough:

```
MANUALMAP section base=0x7ffb42e40000 size=0xd000   <- MEM_IMAGE, mapped
MANUALMAP section bring-up no-export               <- export lookup bug, nothing ran
WATCH exited code=0xc0000409                       <- client gone, no code of ours executed
```

The export lookup read the file as if it were RVA-addressed; the directory sits at a
file offset.  Fixed by laying the sections out at their RVAs before the lookup.  But
the kill happened with no entry call and no slot write - a `MEM_IMAGE` view that
appears 150 s into the session is itself enough.

The re-run with the lookup fixed got all the way to the entry and died the same way:

```
MANUALMAP section base=0x7ffb42e40000 size=0xd000
MANUALMAP section bring-up entry=0x7ffb42e4639c rva=0x639c chain=0x18c0842f010
mapsection bringup=1
WATCH exited code=0xc0000409          <- fastfail, not an access violation
```

`0xC0000409` is `STATUS_STACK_BUFFER_OVERRUN`, the code a deliberate `__fastfail`
raises - the client's own integrity path, not a fault in our code (a fault would be
`0xC0000005`).  Both section runs died this way; the one that never ran an entry died
too, so the entry and the slot write are not what is being answered.

MV is mapped at launch, before the client has a baseline to compare against.  That is
the next run, and it is the last variable left.

### 12h.5 Launch-time map: tested, and it dies too (2026-11-21)

Two new commands make the test possible:

- `launchsection <exe> <dll> [args...]` - `CreateProcessW(CREATE_SUSPENDED)`, map the
  image section into the child, write the base to
  `%TEMP%\prismshade-section-<pid>.txt`, resume, wait 3 s and print the exit code.
  Nothing of ours runs at launch: the entry needs a device that does not exist yet.
- `bringup <pid> <dll>` - reads that base, finds the live swapchain, commits the
  bridge and calls the entry, which installs slot 33.

Run, elevated because the injector's manifest requires it:

```
MANUALMAP section base=0x7ffb42e40000 size=0xd000
launchsection pid=33932 mapped=1 base=0x7ffb42e40000
-> pid 33932 gone within 12 s, before the settle window ended
```

Control, same elevation, same command line, **no map**:

```
pid=69284 window=5244880 threads=81   <- alive and rendering
```

So elevation is not the cause and the launch-time view is.  An image section that is
present before the client's first instruction still ends it - the guard is not
comparing against a baseline taken after startup, or the view is rejected for a
reason that has nothing to do with timing at all.

Nothing was recorded: the entry was never called, so no bridge, no slot write, no
`om33`, no DSV, no depth.  This run answers the survival question only.

The exit code, captured on the repeat run (45 s wait):

```
launchsection pid=65240 mapped=1 base=0x7ffb42e40000 exited=1 code=0xc0000409
```

`0xC0000409` is `STATUS_STACK_BUFFER_OVERRUN`, the code a deliberate `__fastfail`
raises - the same code the late section map gave.  A 3 s probe on the run before read
`STILL_ACTIVE`; the client outlived three seconds and died inside forty-five, so the
first "gone in 12 s" reading was a sample, not a precise time.

That settles the timing question: an image section is answered the same way whether it
appears at launch or 150 s in, and the answer is the client's own fastfail.  It is a
different code from the private-map route's `0xC0000141`, so two different checks are
in play - the private mapping trips the illegal-DLL-relocation path, the image section
trips the fastfail path.  MV's payload survives both; ours does not, so MV's delivery
differs from ours in something we have not reproduced, and it is no longer timing.

Caveat, stated plainly: the client was an elevated child of the injector.  The control
run was elevated the same way and survived, so elevation is not the cause.

Bisect stages 26, 27 and 28 (write-and-restore, full-path bisect, bare passthrough) and
`hook_om_bare` are removed.  Body stage 25 is the only minimal route left; 24 remains
the older full route.  Stub and injector rebuilt, `prismshade_stub_self_test` passes.

### 12h.6 The live table is a heap copy, and the route now records real depth (2026-11-21)

Everything in 12h.1-12h.5 was about getting an image into the client.  This is
about the write that finally landed, and it turned on one wrong assumption.

**The wrong assumption: the client calls through d3d11's shared vtable.**

With the disguised image mapped and no thread in the client (12h.5), the host
wrote the body's address into slot 33 of the table at `d3d11Base + (localSlot -
localBase)` - the same table a locally created context uses.  The write
succeeded, the client survived, and the counter stayed at **zero** for 30 s.
Same for slot 32 (`OMSetRenderTargets`, `0x7ffb50ac0ab0`): written, survived,
never called.  A scan of the whole process for those two entry pointers then
found the answer:

```
OMSetRenderTargetsAndUAVs  0x7ffb50a88950  ->  one hit in d3d11's image
OMSetRenderTargets         0x7ffb50ac0ab0  ->  one hit in d3d11's image
                                           +  one hit in the client's heap
ClearDepthStencilView      0x7ffb50acbcd0  ->  three hits in d3d11's image
                                           +  one hit in the client's heap
```

The client's immediate context wears a **heap copy** of the d3d11 context
vtable at `0x1f6ab2fa448` (run 132572).  The copy holds the same three entries,
so it is a full copy, not a partial thunk table.  Patching d3d11's own table
changes nothing because the client never reads it again; patching the copy is
what fires.

**How the host finds the copy.**  Anchor on the entry that is never patched -
slot 53, `ClearDepthStencilView` - scan committed memory 8-byte aligned for it,
treat the hit as `table + 0x1A8`, and accept the candidate when slot 32 and slot
33 hold either d3d11's entry or an address inside our image.  Anchoring on 32 or
33 fails as soon as one of them has been patched, which is exactly what the
second call does; the clear entry stays original for the life of the process.
Two corrections fell out of this:

- The forward target must come from d3d11's module table, never from the slot.
  A second patch reads back our own body, and one run read a zero the client had
  written into the slot; both produce a body that forwards into itself or into
  nothing.  `moduleOriginal = clientD3d11 + (localSlot - localBase)`, with
  `localSlot` captured **before** the local context is released - the local
  context's own vtable goes away with the object, so reading it afterwards
  returns zero.
- A four-argument body cannot share the eight-argument one.  Forwarding an
  eight-argument call into `OMSetRenderTargets` stops binding the UAVs; the
  client died within four seconds of that patch (run 141708).  Slot 32 got its
  own body and its own seed word for the measurement below.

**What the client actually calls (run 132572, 30 s watch)**

```
image base            0x1fe89960000   (backed by System32\d3d9.dll)
slot 33 written       0x1f6ab2fa458   -> body 0x1fe899661a0, original 0x7ffb50a88950
slot 32 written       0x1f6ab2fa450   -> body 0x1fe8996621c, original 0x7ffb50ac0ab0
slot 33 entries       189365
slot 32 entries       0
depth views recorded  0x1f7f85e84a0 and 0x1f7eda96fe0, alternating
client                alive, Responding=True, window intact
```

So the engine binds its depth through slot 33 only.  `OMSetRenderTargets` is
never called on that table - 0 entries in 30 s against 189k on slot 33 - and the
two DSV pointers alternate between what are almost certainly the scene target
and a second pass target.  The client survives the whole watch with both slots
written from the host and forwarding normally, which is the first time this
route has held a live hook for 30 s.

The four-argument body, its seed word and its counters are removed again: it
recorded zero and costs a body in the image for nothing.

**Proving the pointer is a depth target.**  The slot-33 body now samples on the
render thread every 500 ms: `GetResource` -> `ID3D11Texture2D` -> `GetDesc`,
create (once per shape) a staging texture, `CopyResource`, `Map`, and reduce it
to a 32x18 grid of depth values at `0xC00` in the bridge page, with a five-word
header at `0xB88` (width, height, DXGI format, tick, sample count).  Multisampled
targets are skipped, not faulted on.  `refs/depth_thumb.py <pid>` reads the grid
back, prints min/max/mean and writes a PNG.

**First measured depth pixels (run 111752, minimal route).**

```
image base            0x19d87190000    (System32\d3d9.dll view)
slot 33 written       0x195a128b0a8    -> body 0x19d871d64fc, original 0x7ffb50a88950
slot 33 entries       45,315 in 25 s
depth view recorded   0x196ed148820
texture               2080 x 2080, DXGI_FORMAT_R16_TYPELESS (D16 view)
samples              155 in 25 s (one per 500 ms, render thread)
grid                 32x18 floats, min 0.00255, max 1.00000, mean 0.78897, 267 distinct
client               alive, Responding=True
```

The grid is a smooth ramp from 0.00255 up to 1.0 with a flat 1.0 region on the
right - a 2080x2080 D16 target, which is the shape of a shadow atlas rather than
a full-screen scene depth (a 2080x2080 view cannot be the swapchain's depth at
1920x1080).  It is real depth data: 267 distinct values across 576 samples, with
a near plane at 0.0025, and it is read out of the client's own view without any
sampler-side writes.

Two reads 23 s apart returned bit-identical grids while the sample counter went
59 -> 105, so the client was sitting on a static screen; the copy runs, the
values simply do not change when the scene does not.  Moving the client to a
scene that animates is the test that distinguishes "static screen" from "stale
copy", and it has not been run yet.

Format note: the view is `R16_TYPELESS`, so the body reads it as 16-bit unorm
(`value / 65535`).  D32 targets take the float path, D24 the packed path, and a
multisampled target is skipped rather than copied into a single-sample staging
texture.

### 12h.7 Two views, rated; and the scene depth moves (2026-11-21, run 112688)

The body now records every distinct depth view it is handed, with the shape it
has, and scores each one.  Score: **+10** when its width and height match the
colour target bound in the same call, **+2** when it is not square (shadow
atlases are square), **+1** for a 32-bit depth format.  The thumbnail is taken
from the best-scoring view, so the pixels prove the rated one, not the first
call.

Two views on the first pass:

```
0x1b9a58707e0   2080 x 2080  R16_TYPELESS   entries 11680   score 0    shadow atlas
0x1b9a58716e0   1920 x 1080  R32_TYPELESS   entries  5924   score 13   scene depth
```

`1920x1080` matches the colour target bound with it, is not square, and is
R32_TYPELESS (D32 view) - 13.  The atlas matches nothing, is square and is R16 -
0.  After the camera moved, two more cascades appeared:

```
0x1b9c4c75720    402 x  402  R16_TYPELESS   entries 344   score 0
0x1b9c4c73f20    786 x  786  R16_TYPELESS   entries  46   score 0
```

So the engine binds five depth views on slot 33: the frame's own 1920x1080 R32
depth plus four shadow cascades.  MV rates candidates the same way in spirit -
this is the small version of that: shape against the colour target first, then
square/format as tie-breaks.

**The scene depth is live.**  The first animation attempt used `SetCursorPos` and
`mouse_event`; the camera never turned, and the grid came back bit-identical,
which reads exactly like a stale copy.  It was not: the window had not been
clicked into, so the drag went nowhere.  With `SendInput` absolute moves, a
click first and a foreground check:

```
hwnd=0x1e021a foreground=0x1e021a match=True
animated steps=163  (right-drag + W)
```

Two reads of the thumbnail two seconds apart:

```
now   samples=211  min 0.00000  max 0.01333  mean 0.00453  distinct 162  hash 0e91dfcda641
+2 s  samples=215  min 0.00000  max 0.01294  mean 0.00461  distinct 181  hash 429eab3b6aca
```

Different hashes, different min/max/mean, different distinct count - the values
change when the scene moves.  The depth is the client's own, read from its view
through a staging copy, with the client alive and rendering throughout.

Caveat: the grid is 32x18 and sampled every 500 ms, so a small camera move can
change the hash without changing the mean much; the hashes are the proof, the
means are context.  A full-resolution readback is not wired.

### 12h.8 Per-frame depth: 60 a second, measured (2026-11-21, run 47808)

MV takes depth every frame, so a 2 Hz thumbnail is not the route.  The body now
also copies the rated view on **every bind**, and the rate is measured by the
host rather than assumed.

**What did not work, and why it is recorded.**

- A 16 ms gate in front of the copy measured **38/s** against a client drawing
  ~47 - the gate was the limiter, not the client.  Removed.
- `CopySubresourceRegion` into a 24x16 staging returned **exactly zeros** at
  three different box positions (centre, two thirds down, lower-left quarter)
  while a whole-resource copy of the same view read real values.  The sub-region
  path is the thing that does not work on this driver.  The per-frame probe now
  does `CopyResource` into a full-size staging and reads the 24x16 box out of the
  mapped surface.

**Measured (run 47808, client at 1920x1080)**

```
view        1920 x 1080  R32_TYPELESS   box 24x16 at (W/4, 3H/4)
rate        59.6/s, 58.0/s, 60.1/s across three one-to-two second windows
frames      1795 -> 1915 in 2.02 s
values      window 1: min 0.00182 max 0.00531 mean 0.00461  111 distinct
            window 2: min 0.04666 max 0.04859 mean 0.04704  244 distinct
hashes      window 2: 8c112cf06d4a -> e931a6c8b4f0  changed
client      alive, Responding=True
```

So the capture keeps up with the client's frame rate, and the values move with
the scene: a camera turn moved the mean from 0.0046 to 0.0470 and changed 244
distinct values across 384 cells.  The 32x18 thumbnail stays at 2 Hz as the wide
view; the probe is the per-frame one.

**A note on the mapper.**  One scripted run had `patchom` fault inside the
injector (0xC0000005) while the client was still settling; the client survived
and a second call succeeded.  `refs/run-final.cmd` now waits two seconds after
the map and retries the patch once.

**Not done:** the per-frame path is a CPU readback (Map) on the render thread.
It holds 60/s on this scene, but it is the expensive shape of the idea; MV's own
capture is a GPU-side copy into a shared texture that the consumer opens, with no
Map in the client at all.  That is the next step if the readback ever shows up in
the client's frame time.

### 12h.9 GPU handoff, and what the hook costs (2026-11-21, runs 93252 and 72164)

The per-frame path is now a GPU copy into a shared texture with the NT handle
published, which is MV's shape; the 2 Hz staging readback stays as pixel proof.

**The handoff.**  On every bind of the rated view the body creates (once per
shape) a `D3D11_USAGE_DEFAULT` texture with `D3D11_RESOURCE_MISC_SHARED` and
`D3D11_BIND_SHADER_RESOURCE`, same format and size as the depth, copies into it
with `CopyResource` - both sides are the same format, so it is a straight GPU
blit - and publishes `{handle, width, height, binds}` at `0x16D0`.  No Map, no
staging, nothing on the CPU per frame.

```
run 93252   handle 0xc00012c2   1920x1080   60.0 binds/s
run 72164   handle 0xc0000402   1920x1080   60.0 binds/s
```

**Mode switch** (`setmode <pid> <n>`, word at `0x16F0`; 0 and 1 both mean GPU):

```
mode 3  count only              binds 8320 -> 8500 in 3.00 s   60.0/s
mode 1  GPU copy                binds 8515 -> 8695 in 3.00 s   60.0/s
mode 2  GPU copy + CPU readback binds 8711 -> 8891 in 3.00 s   60.0/s
mode 1  GPU copy again          binds 8905 -> 9026 in 2.00 s   60.5/s
```

Identical in all three: at 60 fps the copy costs no frames.  The counter is the
number of times the rated depth view is bound, which is once per frame, so it is
the client's own rate - not a counter we invented for the copy.

**The 240 attempt.**  `ClientSettings\ClientAppSettings.json` was written beside
`RobloxPlayerBeta.exe` with `DFIntTaskSchedulerTargetFps = 240`.  The client
still binds 60/s, and its own readout says `CPU 17.10 ms  GPU 1.19 ms` - a
17 ms CPU frame, which is a 60 cap or a 60-bound CPU, not the GPU.  The display
is 165 Hz, so the display is not the limit.  Either this build ignores
ClientSettings or the cap lives somewhere else; the flag alone did not lift it.

**Not done:** the GUI build and the ReShade link.  The handle is published and
readable (`refs/gpu_handoff.py`), so the consumer side is a matter of opening it
on the overlay's device and handing the SRV to the effect - but that wiring has
not been written or tested, and the fallback the ticket describes (CPU readback
in the GUI, GPU behind an off flag) applies once it is attempted.

### 12h.10 The GUI build (2026-11-21)

Two GUI targets exist and both build from the current tree:

```
cmake --build build-msvc --config Release --target overlay           -> artifacts\overlay.exe
cmake --build build-msvc --config Release --target prismshade-depth  -> artifacts\prismshade-depth.exe
```

`overlay.exe` was rebuilt from scratch (artifact deleted, relinked: 150,016 bytes,
clean exit 0) and launched in manual mode.  It runs, owns a window and answers
Windows:

```
pid=95552  hwnd=4392942  responding=True
```

A `PrintWindow` capture of that window came back blank (426x159, all white) - the
overlay is a layered/composited window and `PrintWindow` does not read it.  So the
process and the window are confirmed; the contents are not.  Looking at it on the
desktop is the check that settles it.

Launch shapes, from `overlay/MSOverlayLaunch.h`:

```
overlay.exe                    manual mode, no target
overlay.exe --pid <pid>        attach to a running client
overlay.exe --check <pid>      check that client
overlay.exe --setup            setup
overlay.exe --capture-check    capture diagnostics
```

**What the GUI still needs before it shows this depth.**  `overlay.exe` reads depth
from the named-pipe feed (`overlay/MSOverlayFeed.*` -> `transport/MSWindowsPipe`),
not from the bridge page.  The host route publishes into the bridge at `0x16D0`
(GPU handle) and `0xC00` (thumbnail) and writes nothing to the pipe, so the overlay
will come up with depth unavailable.  Two ways to close it, and neither is written
yet:

1. have the stub push frames over the pipe as the old runtime did
   (`bridge/MSDepthCapture.cpp` is the reference writer), or
2. have the overlay open the published shared handle instead of the pipe - the
   consumer side of `0xD3D11_RESOURCE_MISC_SHARED`, one `OpenSharedResource` on its
   own device, which is the cheaper path and the one that keeps the CPU out of the
   frame.

Until one of those exists, "GUI running" and "GUI showing depth" are different
claims, and only the first has been tested.

### 12h.11  Kit, hotkey and the overlay's first depth (2026-11-21)

**The kit is a folder, not a pair of loose binaries.**  `overlay.exe` asks the
controller for a session and then checks that the controller's image is
`injector.exe` in its own directory (`MSControlPipe.cpp:107`,
`process_image_matches(server, kit / L"injector.exe")`).  Running the overlay out
of `windows/build-msvc/artifacts` therefore always produced *PrismShade controller
unavailable*, because no `injector.exe` lives there.  The assembled kit is
`out/launcher/target/release`: `overlay.exe`, `injector.exe`,
`prismshade-injector.exe`, `PrismShadeRuntime.dll`, `PrismShadeDepthStub.dll`
(built from `graphics_cache.dll`), `PrismShadeProducer.dll`, `dxgi.dll`,
`PrismShade.addon`, `windows-kit.json` (`{"overlay_executable":"overlay.exe"}`),
presets and `offsets.h`.  `refs/run-kit.cmd` starts both from that folder and
`refs/start-overlay.cmd` restarts only the overlay after a rebuild.

**The Home chord was dead because it was gated on the menu being open.**
`sync_input_hotkey` only called `RegisterHotKey` while `shown`, and
`poll_input_shortcut` only acted while `IsWindowVisible(window)`, so the chord
that is supposed to open the menu was never live while the menu was closed - a
chicken-and-egg lock.  The overlay now registers the chord for its whole
lifetime, polls it with `active = true`, and treats every `WM_HOTKEY` as a
press.  `switch_input` still refuses when the game is not in front.  Log
evidence: `INPUT chord key=36 modifiers=0` (Home, no modifiers, as the add-on
configures it) followed by `INPUT t=... editing restored with the overlay`.

**The overlay now reads the bridge page directly.**  `OverlayFeed::receive_bridge`
reads `%TEMP%\prismshade-bridge-<pid>.txt` for the base address, opens the
client read-only, takes the 32x18 thumbnail header at `0xB88` and the grid at
`0xC00`, and publishes them as a `DepthReason::DepthBytes` frame.  It stands
down for two seconds after any pipe frame, so a real producer always wins.

Four bugs had to be cleared before the effects could see it:

1. The loop's own guard checked `depthAvailable_`, but a byte frame is kept
   rather than consumed (`OverlayFeed::depth`), so after the first publish the
   guard locked the loop out and the frame counter froze at 1.  The guard now
   keys on the pipe's last publish time (`pipeDepthMilliseconds_`).
2. `depth_payload_bytes` requires `samples == 1`; an experimental `samples = 0`
   marker made the payload size zero and `upload_depth` refused the frame.  The
   marker is gone; a byte take smaller than 64x64 is recognised as a bridge take.
3. `scene_dimensions_match` rejects 32x18 against a 1920x1080 colour frame on the
   quarter-scale rule, so `upload_depth` returned false before it could resample.
   Bridge takes skip that gate and go straight to the resampler.
4. `upload_depth` returns false while there is no colour texture, and manual mode
   only captured the window when the controller set `ControlWindowCapture`.
   Manual mode now always captures the game window, so colour and depth exist in
   the same frame.

**Measured.**  Client pid 22700 (place 117860234965291): bridge file present,
thumbnail moving (`0.006`-`0.009` in the near rows, all-zero before the client
finished joining), overlay log `BRIDGE depth 32x18`, then
`DEPTH status=8 reason=Depth bytes read back on the client frame=614
size=32x18 uploaded=1 validated=0 shared=0` with the frame counter advancing.
`uploaded=1` means the depth reached the renderer's R32_FLOAT texture; it is
resampled from the 32x18 grid, so it is blocky by construction.

**Still not proven.**  The menu's own wording was not read back from the running
window, and no effect was inspected to confirm it samples the take.  Full-
resolution depth replaced the grid the next day (12h.12); the 32x18 thumbnail is
now only the fallback for a host that never published a surface.

### 12h.12  Full-resolution depth in the overlay, and the launcher route (2026-11-21)

**The overlay now prefers the shared GPU surface over the grid.**
`OverlayFeed::receive_bridge` reads the handoff block at `0x16D0` (handle,
width, height, frame) before it touches the thumbnail.  When the handle is
non-zero and the frame counter has moved, it publishes a
`DepthReason::SharedDepth` frame carrying the handle in `drawVertices` and polls
again 16 ms later, which keeps the take inside the overlay's 250 ms freshness
window.  `OverlayRender::adopt_shared_depth` then calls `OpenSharedResource` on
that handle and builds an `R32_FLOAT` view over the client's surface.  The stub
creates the texture with `D3D11_RESOURCE_MISC_SHARED` and publishes the handle
from `IDXGIResource::GetSharedHandle`, which is a global handle, so no
`DuplicateHandle` is needed across the two processes.  The 32x18 grid stays as
the fallback for a host that never published a surface.

Measured on client 22700 (place 117860234965291):

```
BRIDGE gpu handle=0x80001f02 1920x1080
DEPTH source=shared handle=2147491586 size=1920x1080
DEPTH status=7 reason=Shared GPU depth surface frame=11482 size=1920x1080 uploaded=1 validated=1 shared=1
```

`validated=1` is the difference the grid could not produce: the menu reports
*Scene depth available*, and the 2 Hz flip between *External depth* and *No scene
depth* is gone because a take now arrives with every client frame.

**Window capture is a fallback again, not a default.**  Manual sessions capture
only when the session has no colour feed.  The startup decision is still the
controller's `ControlWindowCapture` flag; if the colour pipe reports no producer
for 1.5 s the loop calls `begin_window_capture()` once, logs
`CAPTURE colour feed silent after <ms> ms, capturing the window`, and switches.
A session with a working colour pipe never pays for capture.

**The launcher runs the same route.**  `launcher/src-tauri/src/depth.rs` used to
spawn `prismshade-injector.exe external <pid> 0` (the retired clone/body-stage
route).  It now runs the two one-shot commands this document measured:

```
prismshade-injector.exe mapdisguised <pid> <kit>\PrismShadeDepthStub.dll C:\Windows\System32\d3d9.dll
prismshade-injector.exe patchom      <pid> <kit>\PrismShadeDepthStub.dll 33
```

with the same two-second settle between them, once per client (`ARMED`), and it
clears `logs\depth.txt` on success so a stale failure is not shown.  The kit at
`out/launcher/target/release` was refreshed from `windows/build-msvc/artifacts`:
the copy there was from 19 Nov, including an old `PrismShadeDepthStub.dll`
(32,768 bytes instead of 38,912) that publishes no bridge at all.

**The launcher must be built with the frontend embedded.**  `cargo build
--release` alone leaves `devUrl` in place and the window shows
`localhost refused to connect` (`ERR_CONNECTION_REFUSED`) against port 1422;
`--features custom-protocol` bundles `out/launcher/dist` and is what the release
binary needs.

**Not verified.**  The launcher's Start button was not pressed end to end - the
route commands it now runs are the same ones measured above, but the button
path itself (supervisor -> two commands -> overlay session) has not been walked.

**Start opens the overlay too.**  `start_session` used to stop at the controller,
which left the overlay to its own button and made a Start that looked like it did
nothing.  It now schedules `open_overlay_soon(dir)` on both paths - controller
already running, or freshly started - after a 2.5 s wait for the control channel,
and skips the open when an `overlay.exe` is already up so a second Start cannot
double the window.

**The automatic offset harvest is dormant, by construction.**  The per-build
harvest (`EXTERNAL offsets cache=miss ... dump=harvested`, cache under
`%LOCALAPPDATA%\PrismShade\offsets\<build-key>\offsets.json`) is part of
`external/MSExternalDepth.cpp`, i.e. the `external` command.  The launcher now
runs `mapdisguised` + `patchom`, and the slot-33 stub finds the OM table by
scanning (it reads no offsets at all), so nothing needs the cache - but nothing
refreshes it either.  Last written 2026-11-18 20:49.  The puller still works on
demand: `prismshade-injector.exe dump <pid> [outdir]`, `dump-offsets.ps1`, and
`test-auto-offsets.cmd` (read-only, needs a live client).

**The puller records the live route now.**  `dump <pid>` writes format 2.  The
slot-33 body publishes three values to the bridge page - the table it is called
through (`kOmTable`, 0xB78), that table's clear entry (`kOmClear`, 0xB80, slot 53)
and the entry the host replaced (`kOmOriginal`, 0xB70, slot 33) - and the dump
reads them from that page instead of guessing from the module image.  Keys:
`om_anchor_slot` (53), `om_forward_slot` (33), `om_table_object` (the client's
heap copy, launch-specific), `om_clear_rva`, `om_forward_rva`.  `offsets.h`
carries `OmAnchorSlot`, `OmForwardSlot`, `OmClearRva`, `OmForwardRva`.

Format 3 dropped the swapchain and wrapper fields with the external route that
read them: `dump` no longer resolves the Present hook target, walks the dxgi
swapchain's references or scores the client's wrapper tables, and `load_offsets`
requires only `client_size` - a format-1 or -2 file still loads, its extra keys
ignored.  A trimmed dump against an armed client now finishes in **78 ms**
(process start, module identity, bridge read, JSON/header writes and the kit
copy), where the wrapper scan alone read about 1.9 GB of the client image.

Measured on client 12708 (build `0x4f25c703`, d3d11 at `0x7ffb50930000`):

```
MANUALMAP dump om live table=0x27d42cc4e50 clear-rva=0x19bcd0 forward-rva=0x158950
```

`0x158950` is the entry `patchom` logged as `original=0x7ffb50a88950`, so the
record and the patch agree; `0x19bcd0` is the clear entry the host anchors its
table search on.  An earlier cut of this section recorded five candidate module
tables and no live entry: the client's table is a heap copy that need not equal
any module table, so that scan and its fields were removed.

## 12h.13 Two things the launcher route was missing

The supervisor's map/patch/dump ran the same commands as `refs
un-final.cmd` but
without its environment and from a folder the injector shares with ReShade, and
both differences broke arming:

- **`PRISMSHADE_BRINGUP=1`.**  `manual_map_bringup_stub` only commits the bridge
  page and starts the stub's entry when this is set.  Without it `patchom` logs
  `bridge=0` and the client has nowhere to publish, so the dump reads
  `live=absent`.  `depth.rs` now passes it on every host run.
- **The kit's `dxgi.dll` is ReShade's proxy.**  The injector's own folder is
  searched before System32 for dependencies, so `LoadLibraryW(L"d3d11.dll")`
  pulled that proxy in and the local device's context table pointed outside
  d3d11: `PATCHOM slot-translate-failed local=0x7ffa... base=0x7ffb50930000`.
  The injector now calls `SetDefaultDllDirectories(LOAD_LIBRARY_SEARCH_SYSTEM32)`
  at entry; every DLL it loads is a system one, and the kit's proxy stays with
  the game.

Verified on a home-screen client (no place joined), from the kit folder with the
bring-up variable set:

```
PATCHOM index=33 ... bridge=1 ok=1
MANUALMAP dump om live table=0x1d1cd080770 clear-rva=0x19bcd0 forward-rva=0x158950
```

so the launcher's Update offsets button - which boots Roblox normally, keeps the
launcher on top, and reports "Roblox started, collecting offsets" then "collected
offsets" - has a route to collect on a fresh client.

## 12h.14 The Update offsets button, as shipped

`offsets.rs` keys the cache on the installed build's own identity - the
`TimeDateStamp` and `SizeOfImage` of the client PE, printed as
`%08x-%llx` (`4f25c703-9368000` for this build) - and calls the entry outdated
when it is missing, `format < 3`, or `om_forward_rva == 0x0`.

`update()` starts the supervisor, boots the client with the Start menu's own
command when none is open (the bootstrap hands the launch off, so the surviving
pid is found by name rather than from the spawn), then runs the dump every two
seconds for up to fifty seconds.  Each step reports a value the launcher draws as
a bar:

| step | value |
|---|---|
| starting Roblox | 0.05 |
| Roblox started, collecting offsets | 0.15 |
| waiting for the depth host | 0.20 -> 0.90, one tick per poll |
| collected offsets | 1.0 |

The client is left running on purpose: it is the user's game, not a disposable
harvest.  A run that ends without the route leaves the previous cache entry
alone, so the button stays visible until a collect succeeds.

## 12h.15 Graphics 9 and 10: the multisampled depth (2026-11-21)

Graphics 1-8 bind a single-sample depth and the straight `CopyResource` into the
shared surface is the path measured at 14:32.  Graphics 9 and 10 raise the
client's MSAA, and every attempt to publish that depth failed differently.  Six
faults, each with the measurement that proved it:

| # | fault | evidence |
|---|---|---|
| 1 | the copy path bailed on `SampleDesc.Count > 1` and published nothing | no `BRIDGE gpu` line at 10, 0 of 1 overlay logs |
| 2 | `ResolveSubresource` is the colour path; on a depth resource it does nothing | `WATCH msaa format=39 samples=4 stage=4`, overlay `uploaded=1 validated=0` for 9,567 frames |
| 3 | the file diagnostic called `CreateFileW`/`GetTempPathW` from the manually mapped stub, whose import table does not carry them | client died at 20:08 on the first multisampled depth, no file written |
| 4 | copying the depth from inside `ClearDepthStencilView` (slot 53) removed the device | clients died at 19:43 and 19:53 within a frame of `PATCHOM index=53` |
| 5 | the surface was rebuilt on every shape change, and the client alternates two views | 400 distinct handles in one session, picture flickered with each |
| 6 | a five-second re-arm scanned the client's memory and found already-patched tables | `rearm patchom 33 failed (exit code: 0xc0000005)`, `slot-value` inside our own image |

### The fix: a shader resolve on a deferred context

D3D11 has no depth resolve at all, so the resolve is a pass.  The macOS engine
does not run one - it adds a resolve attachment to the client's own pass
(`descriptor.depthAttachment.resolveTexture`, `MTLMultisampleDepthResolveFilterMax`,
`MTLStoreActionStoreAndMultisampleResolve`) - so the port keeps the two things
that matter:

1. **The filter is Max, not sample 0.**  In a reversed-Z buffer the largest
   subsample is the nearest surface, which is what the hyperbolic decode wants;
   sample 0 was only their snapshot path.
2. **The pass is recorded on a deferred context** (`ID3D11Device::CreateDeferredContext`)
   and executed with `ExecuteCommandList(list, TRUE)`.  `restoreContextState = TRUE`
   leaves the client's pipeline exactly as it was, so nothing of ours leaks into
   its frame.  Calling `Draw` on the client's immediate context from inside
   `OMSetRenderTargets` is the shape that had to be hand-saved and restored, and
   it is not repeated.

The resolve target is a single-sample `R32_TYPELESS` texture with
`D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET`; the source SRV is
`D3D11_SRV_DIMENSION_TEXTURE2DMS` with `R32_FLOAT`; the shared surface then
receives it with `CopyResource`, both sides the same format.

### Rules that came out of it

- **Never add a Win32 import to the stub** to log or diagnose.  The mapper
  resolves a fixed import table and anything else is a jump to nothing.  Write
  into the bridge page instead: `kMsaaNote` (0x1D80) carries
  marker/format/samples/size/stage, and `watch` prints it as
  `WATCH msaa format= samples= size= stage=`.
  Stages: 1 packed format refused, 2 no resolve target, 4 resolved and copied,
  5 the pass could not build its views.
- **Never copy a depth that is bound as the DSV and being written.**  Slot 53 is
  not patched for that reason; the export stays in the stub.
- **A shape change needs three consecutive sightings to win**, and a smaller view
  can never replace the surface.  A graphics-level change repeats every frame; an
  alternating pair never repeats twice in a row.
- **Arm once.**  The slot write is one-shot per client; a periodic re-scan faulted
  the injector, so a graphics-level change means restarting Roblox.

### Measured

- Bench, 4x target: `BENCH depth ... 640x360 format=41 handle=...`,
  `BENCH survived 4s stage=101 depth-records=16`.
- Live client at graphics 10: `WATCH msaa format=39 samples=4 size=1920x1080 stage=4`,
  overlay `DEPTH status=7 ... size=1920x1080 uploaded=1 validated=1 shared=1`.

## 12h.16 Where the slot is written decides whether depth ever appears (2026-11-21)

Graphics 9 and 10 were publishing a correct surface and still showing nothing
after a reboot.  The arm was not the problem - `depth-3632.log` ends with
`patchom=1 slot=33 ok=1` - but the overlay log has no `BRIDGE gpu` line at all,
so the body was never called.  The slot had been written into a table the client
had before it built the one it renders with.

The measured rule: **arm against a client that is already up**, not against one
the launcher just started.

| arm point | result |
|---|---|
| launcher Start, which also boots the client | `patchom=1 ok=1`, no `BRIDGE gpu`, no depth at any level |
| inside a place, slot written again (`patchom` run by hand) | depth at 10, `validated=1` |
| client booted outside a game, then Start | every graphics level works, and switching levels keeps working |

This is the same order the MV loader uses.  `eurotrucks2.exe` is a packed
in-process overlay - every section name is scrambled and there is no readable
depth code in it - but its imports say what it is: `d3d11`, `d3dcompiler_47`,
`dxgi`, `dwmapi`, `avrt`.  It makes its own device and compiles its own shaders,
and the user boots Roblox first and attaches afterwards, so whatever it hooks is
the device that exists.

### What the launcher does now

`depth::start` runs the arm against a live client before it starts the
supervisor, so pressing Start with Roblox already open repeats the slot write
against the current table.  The supervisor still arms once per client.

It is a user action on purpose.  A background re-arm every five seconds scanned
the client's memory, found tables that already carried the hook, and one pass
faulted the injector (`0xC0000005`).  `patchom` also refuses a slot that already
holds the hook now, so an accidental repeat cannot write the seed over a live
table.

### Checking it

`logs\overlay-*.log` must show `BRIDGE gpu handle=... 1920x1080` and then
`DEPTH status=7 ... uploaded=1 validated=1 shared=1`.  A session with
`patchom=1 ok=1` and no `BRIDGE gpu` line is this fault, not a depth fault:
restart the client, or press Start again with the client already up.
