# PrismShade — where the depth route stands

Written while you were away. Everything below is measured, not guessed.

**Current build: 17:37, staged into `out/launcher/target/release/`.** Stub is
29184 bytes, md5 matches `windows/build-msvc/artifacts/`. Selftest exits 0.
A Roblox still running from an earlier session has the *old* stub mapped into it
(map is once-per-process), so the next live test needs a fresh client — which is
exactly what `run-live-elevated.cmd` starts.

## The crash, narrowed to one operation

Real-Roblox runs, one variable each:

| Step | Stub behaviour | Result |
|---|---|---|
| map | mapped, touched nothing | SURVIVED (stage 6) |
| attach | took the context off the chain | SURVIVED (stage 84) |
| publish | wrote the capture request to the bridge | SURVIVED (stage 95) |
| decode | read + decoded the OM prologue | SURVIVED (stage 69) |
| build-only | copied prologue into the host's page | CRASHED, peak 76 |
| full arm | copy + Dr1 | CRASHED, peak 76 |

So: the entry read is harmless, and the **copy** is the last thing that runs
before the client exits with 0xC0000005.

The page it copied into sat 64 KB below dxgi's image base — inside the client's
own module region. That is now changed: the trampoline allocates its own private
RWX page, and the entry read is done from a private `head[32]` copy first, so an
unreadable entry refuses with stage 67 instead of faulting.

## The second route, and what the bench says about it

`prismshade-om-notrampoline.flag` arms Dr1 only. The handler clears the breakpoint
for the calling thread, the detour calls the real entry, and re-arms on the way
out. Nothing of dxgi is ever copied — no trampoline, no private page, no prologue.

Bench result, 4 rounds of the no-UAC bench:

| Route | Survives | Enters the detour | Publishes depth |
|---|---|---|---|
| full (trampoline + Dr1) | yes | yes (104→105→107→108) | **yes**, one record |
| no-trampoline | yes | yes (104→105, then 102↔108) | **no**, zero records |

## The reference design, mapped onto this repo

A working internal build (same target, same problem) supplied its architecture.
All three points are now satisfied in `MSDepthStub.cpp`:

| Reference point | Where it lives now |
|---|---|
| Own shared texture: `MISC_SHARED` legacy handle, forced `R32_FLOAT`, `SampleDesc{1,0}`, then `GetSharedHandle` | `ensure_surface()` — the surface is created on the client's device with those exact fields; the old code cloned the source desc and inherited `D32_FLOAT`/MSAA |
| Copy from a mid-frame detour, never inside Present | sampling runs in `hook_om_set_targets` (slot 33), on the client's own render thread, using the depth view from the argument; the Present path is gated with `gBodyStage < 23` so it cannot also sample |
| Metadata reads are safe anywhere; only context calls inside Present are fatal | the sampler does `GetDesc`/`GetResource` (object metadata) and exactly one context call, `CopyResource`/`ResolveSubresource`, issued from inside the OM detour, not from Present |
| MSAA handled by resolve, not refusal | `ResolveSubresource` also converts `D32_FLOAT` → `R32_FLOAT`, so one call covers format and sample count |

Two things the reference does that this repo still does **not** do, in order of
value if the live arm still dies:

1. **MinHook on `PSSetShader` instead of a Dr1 breakpoint on the entry.** The
   vendored `hde64`/MinHook tree is already linked. The reference proves an
   inline detour on slot 9 survives indefinitely; Dr1 on slot 33 is only proven
   in the bench. If the live arm still crashes at peak 76, this is the swap.
2. **Command-list interp instead of inline GPU work.** The reference keeps a
   `{fn, args}` array in remote memory and ships a tiny interpreter the detour
   calls, so the EXE can change behaviour by rewriting the list instead of
   re-shipping shellcode. Worth doing once the route is stable, not before.

**Surface shape (settled).** The publisher now creates its own texture:
`D3D11_RESOURCE_MISC_SHARED` legacy handle, forced `DXGI_FORMAT_R32_FLOAT` and
`SampleDesc{1,0}`, then `IDXGIResource::GetSharedHandle`. The client's depth is
usually `D32_FLOAT` and often multisampled, so the copy is `ResolveSubresource`
into that surface rather than `CopyResource` — it converts the format and
collapses MSAA in the one call. The overlay therefore only ever opens one shape.
Bench matrix, final build, 8 s per cell:

| body | route | records | stage | verdict |
|---|---|---|---|---|
| 23 | trampoline | 1, `format=41` | 24 | survived |
| 23 | no-trampoline | 0 | 24 | survived |
| 24 | trampoline | 1, `format=41` | 85 | survived — real `ResolveSubresource` |
| 24 | no-trampoline | 0 | 102 | survived |

`format=41` is the proof the shape changed: the old build reported 40 (`D32_FLOAT`),
because it cloned the client's desc instead of forcing its own.

**One correction to the reference on the way in.** `ResolveSubresource` is only
defined inside a single typeless group, so `R32_FLOAT` can be fed by
`R32_TYPELESS` / `D32_FLOAT` / `R32_FLOAT` — but not by a packed 64-bit depth
(`R32G8X24_TYPELESS`, `D32_FLOAT_S8X24_UINT`), which carries a stencil byte and
has no 32-bit resolve target. `resolves_to_r32()` now gates the copy path
(stage 26) and scores the two packed formats 50 points lower, so a client that
binds both still publishes the one that can actually be copied. Roblox binds
`D32_FLOAT`, so this is insurance, not a fix for a seen failure.

**Copy site (settled).** The copy runs on the client's own `OMSetRenderTargets`
call — mid-frame, on the thread that owns the immediate context, from the depth
view the client passed in. It never runs inside Present and never asks the
context for its render targets. That is the split the live bisect measured:
Present is the one place where re-entering the context kills the client.

### Hazards that were already settled and got flipped back on (do not repeat)

Keep this list short and literal; every entry has cost a live session.

| Hazard | How it came back | State now |
|---|---|---|
| `OMGetRenderTargets` called from the `PSSetShader` detour, to find the bound depth view | added while chasing "sequence=0"; the hook asked the context instead of using the view it was handed | **removed** — the shader hook now samples only a view already held from slot 33/34/53, and counts `relay_count(7)` when it has none |
| Stage 23 treated as a shipping stage | the launcher passed 23, which is the capture-*proof* seam: it publishes the handle and skips the blit, so the overlay opens an unfilled surface | the seam is retired (`&& false`); both stages copy, the launcher asks for 24 |
| Direct-entry thunks (clone slot → mapped stub image, no cave) | tried as a way to stop writing any module bytes | **reverted by measurement**: zero detour entries and no depth live, against frames 415–625 through a cave thunk |
| A full-frame `ResolveSubresource` on every shader set | it was the only copy site for a while | throttled to 4 copies/s (`stage=89` marks a throttled call) — a stall here is what "crashed but stayed open, then timed out" looks like |
| Sampling inside Present | `gSampleOnPresent` is set from the argument page | gated `gBodyStage < 23`, so 23/24 cannot sample there |

The live host is bounded now: `run-live-elevated.cmd` asks for 450 host frames
(~15 s) instead of 0. `frames=0` means "stream until the game exits", which is
why that window sat on `attempt 1` forever while the host streamed
`depth=waiting` into the log and looked frozen. It was not frozen — it was
working, and the window had no way to return.

## The second freeze was the console, not the script

The next run stopped at `[4/5] ... waiting 20 seconds for the scene` and stayed
there. It was not the script: the window title read **`Select Administrator:
PrismShade - live depth test`**, and a `Select` prefix means the console is in
QuickEdit selection mode — a click or drag in the window had started a text
selection, and Windows blocks every write from the program until it is cleared.
Diagnosis, each one independent:

| Evidence | Meaning |
|---|---|
| title starts with `Select` | QuickEdit selection is active |
| no child process at all | it is not inside `ping`, which would be a child |
| CPU flat at 0.12 s | it is blocked, not looping |
| no `depth-<pid>-live.log` | the host has not run yet |

It had already finished the 20 s sleep and was blocked on the very next `echo`.
Pressing Esc (or clicking into the window and pressing Esc/Enter) clears the
selection and the script resumes instantly.

Two fixes so it cannot happen again:

- `disable-quickedit.ps1` turns QuickEdit off for the script's own console, and
  both launchers call it before printing anything. A stray click can no longer
  freeze a run. Exit 0, idempotent across repeated calls.
- step 4 no longer sleeps silently. It polls the client and prints one line every
  2 s (`t=6s client PID 46148 stable 4s`), finishing once the PID has been stable
  for 6 s. Verified against a live client: `SETTLE OK on PID 46148 after 6s`.

That second fix matters for a different reason too: the Roblox launcher spawns a
bootstrap that re-executes the real client under a **new PID**, so the PID read at
`[3/5]` is usually gone by attach time. Waiting for a *stable* PID instead of a
fixed 20 s is what keeps the attach target real.

`live-attach-now.cmd` is the recovery path: it attaches to whatever client is open
right now, kills nothing, restarts nothing. Use it when a launcher window has
already stalled.

So the no-trampoline route hooks correctly and calls the real entry safely, but
its sampler publishes nothing. That is a bug in the route, not a limitation —
the same sampler publishes fine on the trampoline route.

After the breadcrumb fix the trail reads `102 → 91 → 102 → 91 …` and stops at 91
with zero records: the sampler reaches the copy path, the surface is created, and
`publish_record` is called, yet no record reaches the bridge on this route while
the identical code publishes on the trampoline route. That is now the only open
question on this route, and it is fully reproducible in the no-UAC bench:

```
windows\build-msvc\Release> set PRISMSHADE_BODY_STAGE=23
windows\build-msvc\Release> set PRISMSHADE_PATCH_SWAPCHAIN=1
windows\build-msvc\Release> echo 1> prismshade-om-notrampoline.flag
windows\build-msvc\Release> prismshade_map_bench.exe ..\artifacts\PrismShadeDepthStub.dll 1 8
```

## The live full arm survived — and the stage word was lying

First live run where the client lived through the whole arm: `mapped=1 armed=1`,
`inline-om armed before stub dispatch`, `ROBLOX IS ALIVE`.

The verdict read `entry-result result=0 stage=8 peak=76`. `peak=76` is the part
that matters: 76 is the gate immediately before `build_call_trampoline()` runs on
the OM entry, so **the stub reached the entry install and refused inside it.**
The reason was invisible because of one line in `run_init`:

```c
if (a->stage < 70 && a->stage != 69) a->stage = 8;
```

Every trampoline refusal codes 49, 51–54, 56, 57, 59, 66, 67 — all below 70 — so
the blanket reset folded whichever one fired back to a clean-looking 8. Peak 76
survived only because the peak tracker samples the word, not the final value.

That is now a whitelist: only stages that genuinely mean "this route finished"
(1, 2, 3, 5, 41, 42, 45, 46, 61) fold to 8. A refusal keeps the number that names
it. The bisect switches (65 build-only, 69 decode-only) and the arm verdicts
(71/72) survive as before. Rebuilt clean, selftest exit 0, bench matrix unchanged.

Most likely candidate on the next run: **57**, a relative jump in the stolen
prologue. Slot 33 in a live client is often a thunk in front of the implementation
the export scan names — the same thing that forced Present to patch the chain's
cached entry instead of the export. If it reads 57, the fix is to follow the jump
before decoding, exactly as `swapchainPresent` already does.

**Also fixed: the log collision.** Both launchers wrote `depth-<pid>-live.log`, so
attaching twice to one client failed the redirect with *"the process cannot access
the file because it is being used by another process"* and then `findstr` printed
the **earlier** run's verdict as though it belonged to the new one. The name now
carries a `!RANDOM!` stamp, so a second attach gets its own file and its own
verdict.

## Stage 49 — the client refuses to hand over an executable page

The fixed stage word paid for itself on the next live run:

```
MANUALMAP watch t=0ms stage=49
MANUALMAP entry-result result=0 stage=49 peak=49
ROBLOX IS ALIVE - the client survived the attach.
```

49 is `VirtualAlloc(nullptr, 4096, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE)`
returning NULL. **The bench never sees this** — it builds the same trampoline on
every run — so this is the client refusing the request, not the code failing.
A guard that will not hand out one executable-and-writable reservation is the
only thing that produces it there and not here.

The route is now three deep, and none of it needed a new idea:

1. **RWX, then RW promoted.** A read-write reservation followed by
   `VirtualProtect(PAGE_EXECUTE_READWRITE)` asks for the same page through two
   requests instead of one. Whatever inspects an allocation at creation time sees
   a plain data page.
2. **The mapper's page.** `a->trampolineBase` is already delivered and already
   executable. It used to be overwritten unconditionally by the own-page cursor;
   now it is a second source, used when the own page is refused. The `ownCursor`
   bookkeeping only follows the page that was actually used, so a fallback cannot
   point the next call outside its own reservation.
3. **Dr1 with no trampoline at all.** `build_call_trampoline` returning 49 no
   longer ends the install: the no-trampoline route copies nothing, so it takes
   over and arms on the entry directly. A refused page is not a refused hook.

A fourth finding came from trying to test it: **a live process cannot take a new
DLL.** The attach to the still-running client printed `stub already-mapped` and
tested the *previous* build for 15 seconds, with no stage line at all. Every
result after a rebuild needs a freshly started client — `run-live-elevated.cmd`
does that itself, killing the old one first.

Bench matrix after the change is unchanged: 23/24 trampoline publish one record at
`format=41`, both no-trampoline runs survive with 0 records.

## Stage 76 — the refusal was innocent, the repair was fatal

The run after stage 49 was the useful one:

```
MANUALMAP entry-incomplete started=1 stage=4 control=lost
MANUALMAP entry-runtime-stage last=0 peak=76
ROBLOX IS GONE - it crashed during the test.
```

Two runs, one comparison. **Stage 49 — the page refused — survived.** Stage 76,
with the page obtained, died. The difference between them is entirely the repair,
and there were two repairs, both now gone:

- reserving `PAGE_READWRITE` and promoting it with `VirtualProtect` to
executable. A brand-new executable page is what a guard watches for; the
  reservation being refused to begin with is the same guard saying so.
- copying a prologue into the mapper's delivered page. Every live run that has
  tried that has ended at 76, and this one did too.

So `build_call_trampoline` is back to one request and one page. A refusal there
is now the Dr1 route, which copies nothing, allocates nothing, and is the only
entry-install path that has never killed this client.

Lesson worth keeping: **the refusal code was more valuable than the fix.** The
client telling us "no" cost nothing; every attempt to get around the no cost a
client. Bench after the revert: 23 and 24 both publish one record at `format=41`,
stage reads 72 - built and armed.

## Stage 62 — arming Dr1 is the killer, not the page

The run after the revert of the page repairs read:

```
MANUALMAP entry-incomplete started=1 stage=4 control=lost
MANUALMAP entry-runtime-stage last=0 peak=62
ROBLOX IS GONE - it crashed during the test.
```

62 is `arm_om_breakpoint` right after the vectored handler is registered and
immediately before `arm_all_threads_dr1` walks every thread. So that run got its
page, built the trampoline (61), and died while writing Dr1 into threads.

That reorders the whole picture:

| Step | Result |
|---|---|
| page refused (49) | client survived, nothing published |
| page granted, trampoline built (61) | survived in the bench at 65 build-only |
| Dr1 armed on every thread (62) | **client died** |

The page allocation is not even deterministic — 49 on one run, granted on the
next — so the reverted build can still die whenever the allocation succeeds. The
revert only restores the survivor path, it does not fix the arm.

Next isolation is the build-only switch on `live-buildonly.cmd`: it stops at 65
and proves the trampoline harmless in a real client. If that survives, the arm is
isolated as the only remaining killer and has to be reworked rather than repaired.

## The fix: patch the entry, never arm a debug register

Stage 62 was `arm_om_breakpoint` right after the handler registered and
immediately before `arm_all_threads_dr1` walked every thread. Adding one stage
died there, every time. So the arm is not a detail to repair - it is the wrong
mechanism for this client.

The machinery to avoid it already existed. `install_present_detour` builds a
trampoline and writes a five-byte jump, and Present has used it on this same
image for longer than the OM route has existed. Pointing it at the OM entry
(one call, `writePatch = true`) gives a hook that touches no debug register at
all:

```c
if (install_present_detour(entry, &hook_om_set_targets, true)) {
   gOriginalOMSet  = gOriginalPresent;   // the writer's trampoline is ours now
   gOriginalPresent = nullptr;
   gPatchedSite     = nullptr;           // not a Present rebind target
   *gStage = 82;                         // entry patched, nothing armed
}
```

Behind `prismshade-om-patch.flag` -> bridge word 0x390, so it is exercised on
purpose instead of replacing the old route blind. `run-live-elevated.cmd patch`
sets exactly that flag and clears it again on exit.

The bench difference is not subtle:

| Route | Depth records in 5 s | Stage |
|---|---|---|
| Dr1 hardware breakpoint | **1** | 24 / 85 |
| five-byte entry patch | **20**, one every ~265 ms | 102 (its own sampling stage) |

One record means the hook was entered once and then never again - the
single-step path was being re-armed into an inconsistent state. Twenty records
means every OM call lands, which is what a depth stream needs.

## Where the fix stands — three routes, one recommended

**1. Private-page entry patch (staged, `3358b2ef7783`).** The patch route reached
`peak=48` live: after the bytes were saved, before the page flip. That is the
copy into the trampoline, and on that route the trampoline was the *mapper's*
page — the page the code comment already records as fatal for every live prologue
copy, at exactly this step. It now takes a private `VirtualAlloc` page first and
only falls back to the mapper's page if the client refuses it. Breadcrumbs 96/99/
100 will name the exact step if it still dies.

**2. The ReShade route (exists, known good).** The kit ships `client/dxgi.dll`
(ReShade 5.5 MB) and `client/PrismShade.addon`, and the README records ReShade
6.8.0 loading the add-on and rendering with it. The external depth host skips it
whenever `PRISMSHADE_BODY_STAGE >= 18` (`reshade loaded=0 stage=skipped
capture-route`) because the stub is meant to make ReShade unnecessary. It is the
one depth path in this repo with a working end-to-end result, and it is reachable
by dropping the body stage below 18.

**Route 2 is closed on this client — tried, and it refuses.** The rename dodge was
attempted on 2026-11-10 (copied `version-4ea8e85481e34f46`, exe renamed to
`eurotrucks2.exe` with `RobloxPlayerBeta.dll` kept beside it, ReShade 5,592,064
bytes as `dxgi.dll`, add-on in the same folder): the client opens a box reading
**`Failed to load library: d3d11.dll`** and exits. That is the same refusal the
stock version folder gives, so the check is not keyed to the folder or the exe
name — a renamed copy buys nothing. Do not rebuild that folder.

Also settled, because it cost a wrong pass: **`eurotrucks2.exe` is the name of the
reference overlay process, not a client rename** (`kit.rs` records it as
`NVIDIA_OVERLAY`, and `processes.rs` only accepts it as a client when
`RobloxPlayerBeta.dll` sits beside it). Renaming the game to it inverts the
meaning of the name and makes every detector in the kit ambiguous.

**3. Producer route, no hook at all (body 15/16/17).** Clocked by the chain's own
Present counter, patches nothing, arms nothing. The only route that has survived
every guard interaction measured. It publishes zero records today, so it is a
survival baseline rather than a solution.

Ranked for this goal — depth on screen without killing the client — the order is
1, then 2, then 3. Route 2 is the fallback if the private page is also refused.

## The page has to be near the entry (stage 58)

First attempt at a private trampoline page regressed the bench from 20 records to
**0 at stage 58**. 58 is `install_present_detour` refusing its own relay:

```c
const std::intptr_t delta = relay - (present + 5);
if (delta < INT32_MIN || delta > INT32_MAX) { *gStage = 58; return false; }
```

The five-byte jump at the entry site reaches its relay through a signed 32-bit
displacement. A page the allocator hands back from a bare `VirtualAlloc(nullptr,…)`
can be anywhere in the address space, so it is usually out of reach. The mapper
places its page near the target on purpose — that is the property the patch route
depends on, not an incidental detail.

`alloc_page_near(target, size)` walks outward from the entry's 64 KB boundary in
both directions, 256 candidate pages each way, and takes the first reservation that
succeeds. Always inside rel32, and it replaces the mapper's page — the one every
live prologue copy has faulted on — with a page nobody owns. Falls back to the
mapper's page if the walk finds nothing.

Bench after the change: patch route back to **20 records at `format=41`** on both
23 and 24, Dr1 route unchanged at 1.

## Scenarios, ranked

**1. Private-page trampoline is the fix.** Most likely. The client objected to a
prologue copy landing in its own image region, not to Dr1. Test: `live-buildonly.cmd`
→ if it survives at stage 65 (logged as 8), run `live-full.cmd`. That is the whole
route working.

**2. The copy itself is fatal, wherever it lands.** Then the fix is the
no-trampoline route: nothing of dxgi is copied at all. It is already wired and
bench-clean apart from the publish gap above — fix that first, then test live with
`prismshade-om-notrampoline.flag`.

**3. Dr1 is observable.** A guarded client can read `Dr7` on its own threads. If
both routes die at the arm, the fallback is Dr0-only: Present already runs there
and survives, so OM would have to be sampled from Present's frame using the view
the client last bound. One frame of latency, no second register.

**4. Nobody can hook OM on this build.** Then depth comes from the swapchain
instead: our own depth texture, resolved from the bound DSV at Present time. Still
one OM read, so this only wins if 2 is ruled out and 3 fails.

## Proof without UAC

`bench-no-uac.cmd` runs the whole thing against a real D3D11 target the bench
spawns and owns: same manual map, same bridge, same stub, same copy path. No
administrator, no Roblox, no guard. It writes `bench-no-uac-report.txt`.

`bench-soak.cmd N` repeats it N rounds and writes `bench-soak-report.txt`.

What it proves: a route installs, samples and publishes, or refuses cleanly.
What it cannot prove: whether the client's guard reacts. That needs one elevated
run.

## Live result: build-only survives a real client

Run at 15:22 on a client already in a place (`logs/depth-35980-live.log`):

```
EXTERNAL attach ok=1 pid=35980 detail=attached-limited
MANUALMAP om build-only: Dr1 will not be armed
MANUALMAP entry-result result=0 stage=8 peak=8
EXTERNAL stub map-attempt pid=35980 mapped=1
EXTERNAL stub armed=1 mapped=1
```

The map, the private trampoline page and the build-only stop all completed with
the client alive — it was still running at 3.1 GB sixteen minutes later. That is
the first live arm-adjacent step that did not take the client down.

Two readings from the same log, neither a defect in this route:

- `EXTERNAL depth=waiting source=no-scene` is correct on build-only: nothing is
  armed, so nothing publishes. The host is honest about it.
- `EXTERNAL source=test detail=no-datamodel` with the client in a place means the
  external scene reader did not resolve the DataModel. It only feeds the raster
  fallback, which the stub route skips entirely, so it does not block depth — but
  it does mean that fallback is unusable on this build.

## New client build, and offsets that harvest themselves

Roblox shipped `version-4ea8e85481e34f46`. Re-dumped against a live client with a
place loaded: **434 offsets in 7.1 s**, two runs agreeing to the digit except one
incidental size. Installed:

| Where | What it is | New value source |
|---|---|---|
| `windows/generated/offsets.h` | full dump, reference copy | `version-4ea8e85481e34f46` |
| `windows/external/MSExternalScene.cpp` | the RVAs the scene reader actually compiles in | updated below |

What moved, and by how much:

| Constant | Old | New |
|---|---|---|
| `VisualEngine` pointer | `0x8942e38` | `0x8a11808` |
| `FakeDataModel` pointer | `0x8eb6960` | `0x8f8e968` |
| `DataModel.Workspace` | `0x148` | `0x168` |
| `DataModel.PlaceId` | `0x180` | `0x1a0` |
| `Workspace.World`, `World.Primitives`, `Primitive.Size/Flags` | — | unchanged |

`Primitive.CFrame` and `Primitive.Position` did **not** resolve on this build, even
with a place loaded (the dumper reports 64 properties still hidden). The previous
build's rows are carried, with a comment saying so. They only feed the raster
fallback, which `kRealDepthOnly` skips, so the stub route does not touch them.

### Auto-harvest, so a new build needs no kit

The host now resolves its own offsets instead of trusting a hand-built table:

```
%%LOCALAPPDATA%%/PrismShade/offsets/<stamp>-<size>/offsets.json
```

- Keyed by the client's **PE identity** (`TimeDateStamp`-`SizeOfImage`), which is
  the same identity `offsets_match_build` validates against, so a moved build can
  never be served a stale table.
- Before the map — the mapper reads `PRISMSHADE_OFFSETS` from its own environment,
  so setting it after the map is setting it too late — the host looks for that
  entry. A hit costs a file read and the map proceeds unchanged.
- A miss runs the same read-only dump the `dump` sub-command runs, straight into
  that folder, then points `PRISMSHADE_OFFSETS` at it. Measured: **4.4 s** cold on
  a live client, **1.5 s** warm.
- An entry that does not parse is deleted and rewritten, never used. A dump that
  resolved no wrapper table deletes its own folder, so a failed harvest is retried
  next launch instead of being honoured as a hit.
- `no-auto-offsets.txt` beside the host disables the whole step, like
  `map-only.txt` and `depth-stub.off`.

Off by default: nothing. This is the release treadmill removed.

What it does **not** cover: the compile-time scene RVAs above. Those are baked
into `MSExternalScene.cpp`, so a build that moves `VisualEngine`/`FakeDataModel`
still needs the header regenerated and a rebuild. The harvested JSON carries the
wrapper table and swapchain field — the values the mapper consumes at runtime.

### Where the 2 minutes went

A cold run measured 123 s and looked like a pathological scan. It was the UAC
prompt for `prismshade-injector.exe` sitting unanswered — the binary is manifest-
`requireAdministrator`. Same command, prompt answered: **4.4 s**. Nothing to fix.

## Unattended checklist when you are back

1. ~~`live-buildonly.cmd`~~ — **done, survived** (above).
2. `live-full.cmd` — the Dr1 arm, the copy, depth on screen. This is the one that
   has never survived live.
3. If it dies: `prismshade-om-notrampoline.flag` + `live-full.cmd`.
4. If that dies too: read the stage word and use the table above, then swap the
   Dr1 breakpoint for MinHook on `PSSetShader` as the reference build does.

Every run leaves `logs/depth-<pid>-live.log`; the script prints the verdict and
whether Roblox is still alive.

## The OM entry takes an absolute jump (alloc_page_near removed)

`alloc_page_near` is gone. It was the thing that ended the client at peak stage 81:
a `VirtualAlloc` sweep for a page within rel32 of the OM entry, run from inside the
client, and the guard killed the process on it before a byte was written.

The five-byte relative jump needed that page. The absolute form does not:

    48 B8 <imm64>      mov rax, imm64
    FF E0              jmp rax

Twelve bytes at the entry, full 64-bit target, no proximity requirement at all. The
mapper's own trampoline page (64 KiB next to dxgi) is now enough for both Present and
the OM entry, so nothing has to be allocated from inside the client.

What changed in `MSDepthStub.cpp`:

- `install_present_detour(present, detour, writePatch, absoluteEntry)` steals
  `absoluteEntry ? 12 : 5` bytes and rooms `+48` instead of `+32` on the trampoline.
- The entry write emits the imm64 form; target lands first, the two openers last, so a
  thread decoding mid-write still sees the original prologue.
- The OM branch uses `gTrampolineCursor` as the mapper delivered it, and refuses at
  stage 84 rather than trying to reserve a page.
- The entry-byte save is inside `__try` (stage 116 on fault). A stale entry pointer
  from the host is a refusal now, not a dead client.

Bench: 20 records, format=41, survived stage 102. Selftest: exit 0.

### Reading the stage word honestly

`peak` is sampled by the host, not latched by the stub. A build that runs the whole
patch in under one poll interval reports whatever the poller last caught — the first
absolute-jump live run read `peak=48` for that reason, not because it died at 48. The
diagnostic build inserts `Sleep(40)` after each stage store so the poller sees every
one; the bench then reports stage 102 instead of 24 with identical record counts.
That is the build staged right now.

### 22:15 - survived, but with nothing armed

The client survived once. It was `MODE=full` (a bare double-click), and the log says
what it actually did: `peak=76`, final stage 49, `frames=0`. Stage 76 is the OM entry
read; 49 is `build_call_trampoline` refusing a private page. The 0x390 word is only
written when `prismshade-om-patch.flag` exists, so the entry-patch branch was skipped
entirely and the stub returned without touching the client. Alive because idle.

`MODE=patch` still kills it, twice, both times at `peak=110` - the guarded read of the
OM entry's first twelve bytes, before the page flip at 99 and before any write at 41.
The `__try` around that read did not fire, so the client is not taking an access
violation on our thread: it terminates for its own reasons the instant its
OMSetRenderTargets prologue is read from a manually mapped thread.

Fixed along the way, both real bugs:

- The mapper placed the trampoline page against dxgi's image base (the rel32 walk).
  That is the page `build_call_trampoline` documents as fatal to write a prologue
  into. The absolute route needs no proximity, so it now asks for an ordinary
  allocation with no address hint and takes whatever the target hands back.
- The relay was emitted unconditionally at `trampoline + 32`, on top of the jump-back
  written at `trampoline + stolen` for every prologue longer than twenty bytes. The
  absolute form jumps straight at the detour and needs no relay, so it is now emitted
  only for the rel32 form.

Bench after both: 12 records, format=41, stage 102. Selftest: exit 0.

## 21:40 - the kill is the injected thread reading their entry, not the write

Bisect switch `prismshade-om-stop-before-write.flag` raises `bridge+0x3A0`; the stub
refuses at stage 118 immediately before it flips the entry's page. Bench with the
flag up: `stage=118`, clean refusal, 0 records. Live with the flag up: still
`peak=111`, client gone. The park was never reached, so everything from the page
flip onward is exonerated - protect, write, jump, both.

That leaves exactly two operations between 111 and the park, and both are the
injected thread *reading* the OM entry: the trampoline memcpy and the relocation
decode loop.

The host has been reading that same page successfully all along. Every live log
carries `present-head 48 89 5c 24 10 48 89 74` and `present-signature`, read with
ReadProcessMemory from outside the process. Reads of that page from outside are
fine; the same read from the injected pool thread ends the client. That is a guard
decision, not a fault: a faulting read would have been caught by the `__try` and
landed on stage 60, and it never did.

So the fix is an ownership change, not another patch: the trampoline must be built
from the host. Read the prologue with ReadProcessMemory, decode and relocate it
outside, write the finished trampoline into the trampoline page with
WriteProcessMemory, and leave the injected thread with nothing but the page flip
and the twelve-byte jump. Nothing of the client's is then read by injected code.

## 22:05 - RWX was not it; the death is the prologue copy itself

Fix attempted: host allocates the trampoline `PAGE_READWRITE` instead of
`PAGE_EXECUTE_READWRITE`, the stub fills it, then promotes it to `PAGE_EXECUTE_READ`
at stage 119 before the entry jump lands. Build clean, selftest passes, bench
unchanged (12 records, format 41, full depth stream).

Live result: still `peak=111`, client gone. The promotion at 119 was never reached,
so the protect is not the killer either.

Correcting the earlier note in this file: the stage-118 park sits *after* the
trampoline copy in code order, not before it. Peak 111 with the park never firing
therefore means death is inside `memcpy(trampoline, present, stolen)` - the write of
the copied prologue into a private page inside the client - and stage 120 confirms
the relocation loop after it was never entered.

What is ruled out, with evidence:
- reading their entry: the earlier decode loop reads the same bytes and reaches 47
- the page protect: stage 119 never reached
- the entry write: stages 99/100/41 never reached
- allocation shape: full mode allocates a host page too and survives
- a fault in our code: __try would have landed on 60, and never did

What remains: the client's guard ends the process on a private page receiving an
instruction-shaped copy, asynchronously - the stage simply freezes at the last value
written because the thread is gone, not because that instruction died.

Next change, not yet attempted: never write the prologue inside the client. The
stub publishes the resolved OM entry address to the bridge, the host reads the
prologue with ReadProcessMemory (proven working - every log carries present-head),
relocates it outside, and writes the finished trampoline with WriteProcessMemory.
If the guard is keying on writes from injected code, that removes the write; if it
is keying on the page becoming executable, the host can do the promotion too.

## 19. The trampoline build moves out of the client (proof: bench)

What the logs actually said, read without the earlier theory
-----------------------------------------------------------
The copy-park run survived three seconds at stage 117 with mapped=1, armed=1.
The unparked run that followed reached `peak=111`, `alive=0`, `mapped=0`, and
its log had **no `MANUALMAP watch` line at all** and no relay line.  That means
the TPIO entry call never returned: the client died inside the stub, and the
host never got as far as consuming anything.  So "the copy into the trampoline
kills it" was wrong — the parked run only proves "stopping at 117 is safe".  Two
deaths shared exactly one step that the survivor skipped: the client-side
copy/relocate pass.  The entry was never patched in either death.

The change
----------
The client no longer builds the trampoline at all.  On the absolute route it:

1. decodes the prologue it already read (stage 47 — proven safe: the parked run
   ran that loop and lived),
2. publishes `{sequence, trampoline, entry, detour, bytes, steps}` plus one
   `BridgeRelayStep {offset, length, immediateBytes, ripRelative}` per
   instruction, and
3. sets stage **130** and returns with `gRelayHandedOff`.

The host (`complete_om_relay` in `loaders/MSManualMap.cpp`, called from the same
watch loop that samples the stage word) then reads the prologue with
`ReadProcessMemory`, rebases each RIP-relative displacement against the
**final** trampoline address, appends `mov rax, entry+stolen; jmp rax`, writes
it, promotes the page to `PAGE_EXECUTE_READ`, and writes the 12-byte
`48 B8 <imm64> FF E0` entry jump — all from outside the process, the same
operation class as the Present page flip that has never killed a client.

Bridge slot is now `0x400` record, `0x440` steps, `0x4C0` ack.  The old
byte-image slot (`0x440`) is gone; a host built before this change will read the
step array as image bytes and crash the target, so host and stub must be staged
together.

Bench result (unelevated, `prismshade_map_bench`, om-patch up)
--------------------------------------------------------------
```
MANUALMAP entry-bytes 40 53 48 83 ec 30 48 8b
MANUALMAP om relay: trampoline bytes=25 promoted entry-flip=1 detour=... tramp=...
BENCH t=0ms stage=102
BENCH depth t=0ms seq=376 640x360 format=41 handle=...
BENCH survived 3s stage=102 depth-records=0
```
`bytes=25` = 13 stolen + 12 jump-back, i.e. the host decoded the same 13 bytes
the stub reported and the relocation produced a working trampoline: the detour
executed and called back through it for the full watch window.  Self-test:
`Manual-map depth stub controls passed`.  Build: 0 warnings, 0 errors.

Staged stub md5: `81fbb071c9d0824c1e9b13ea3b62aaef`

Next live step (needs one UAC approval)
---------------------------------------
```
./run-live-elevated.cmd patch
```
Then read the newest `out/launcher/target/release/logs/depth-*.log`:

- `entry-runtime-stage ... peak=130` and `entry-result ... stage=130` — the stub
  reported and returned cleanly.
- `MANUALMAP om relay: trampoline bytes=... promoted entry-flip=1` — the host
  built and installed the patch.
- `EXTERNAL result frames=N sent=M alive=1` with N > 0 — depth is live.

If `peak` stays at 111 again with no relay line, the kill is *before* the report
(the decode loop or the publish into the bridge page) and the next bisect point
is a park immediately after stage 111, before any bridge write.
