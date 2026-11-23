# Audit 30 — Regressions since `4cc99a6`

Read-only regression audit. No code was changed. History read: `git log 4cc99a6..HEAD`,
49 commits, 2026-11-22 22:55 to 2026-11-23 (all times UTC). Findings cross-reference
`reports/audit/AUDIT.md` (defect detail) rather than repeating it.

Line references are the tracked files at `HEAD` (`6bcf557`). The working tree was
dirty during the read; two uncommitted edits to `MSMenu.cpp` and
`MSWindowsController.cpp` are noted where they change a conclusion (§2.5).
Everything else below is about committed history.

Question asked: which features regressed **repeatedly** — depth, colour,
supersampling, UI scale, effects visibility, frame generation — and what shared
cause links them.

Short answer: none of the six regressed on their own. Every one of them sits on
top of the same four seams: the swap-chain size, the single OM detour, the
user-effects/kit-mirror split, and a settings chain with no single owner. Each
feature has been fixed several times because each fix was verified in a live
session rather than against the contract it was breaking.

---

## 1. Timeline — the churn in order

Chronological, base first. Feature tags: **D** depth, **C** colour, **S**
supersampling/output scale, **U** UI scale, **E** effects visibility, **F** frame
generation.

| Time | Commit | What happened | Tags |
|---|---|---|---|
| 22:55 | `8a1ff95` | Colour exporter moved into the stub (it had been compiled into a DLL the client never carries) | C |
| 23:02 | `3460063` | Colour published from the OM detour — Present is not hooked on this route | C |
| 23:19 | `63fad9c` | Colour moved to slot 33, "the body that actually runs" | C |
| 16:08 | `df06181` | Frame gen/output scaling never reached the overlay: `start_renderer` skipped `apply_session_settings` | F |
| 16:41 | `621cc7a` | Frame gen motion gate added (32×32 readback, skip while moving) | F |
| 16:43 | `7ae6c5e` | Motion gate reverted, two minutes later; sharpen softened | F |
| 16:45 | `a715d52` | Supersampling: swap chain renders above the window | S D |
| 17:29 | `6d1a605` | **Revert supersampling** — menu shrank to ¾, depth copy stopped matching | S U D |
| 17:37 | `9024f86` | Supersampling back with `PRISMSHADE_UI_SCALE`; "depth had been dying with the colour lane" | S U D C |
| 17:50 | `73b4dc2` | **Revert supersampling again** — depth is native-only until the effect chain can be inserted after the upscale | S D |
| 18:07 | `230d67e` | Colour lane switched off behind a bridge word: "it was destabilising depth" | C D |
| 18:32 | `8684cb8` | Supersampling back (third time), `SV_Depth` path for the size difference | S U D |
| 18:44 | `06e8953` | UI scale was published before the window had a size, so the add-on never saw it | U S |
| 19:21 | `1417ba6` | Library rows moved into the effects scroll; 400-row cap | E |
| 19:27 | `4752ff6` | 4K supersampling option + "wasted on 1080p" warnings | S |

Pre-base commits in the same loop (still the reason the window starts where it
does):

| Commit | What happened | Tags |
|---|---|---|
| `1ea33a0` | Compose larger, present at window | S |
| `19163dd` | **Revert** — it scaled the menu with the picture | S U |
| `4e4973f` | Frame gen: interpolated present at 2×, behind a switch | F |
| `d76a335` | Frame gen was never reaching the controller-started overlay | F |
| `7054f9f` | Mirror only the preset's effects (startup was compiling 665 files) | E |
| `f3e3645` | Library page lists installed-but-unloaded effects | E |
| `4cc99a6` | **Revert to full mirror** — "the selective mirror made the library invisible" | E |

---

## 2. Regression ledger, feature by feature

### 2.1 Depth — 3 losses, 1 still open

Losses in the window:

1. **`6d1a605`** — the supersampled swap chain made the depth attachment a
   different size from the client's shared surface, so the copy no longer matched
   and depth disappeared. `resize()` had already been changed to set
   `width_/height_` to the buffer size, so nothing downstream could tell the two
   sizes apart.
2. **`230d67e`** — the colour copy was killing the bind that depth rides on. The
   commit says it plainly: colour "was destabilising depth from its own detour,
   and depth matters more than a lane that has never published." Colour was
   switched off by default.
3. **`9024f86`** — the actual mechanism: the colour copy ran **before** the
   client's own `OMSetRenderTargets`, and one exception there skipped the bind
   *and* the depth capture for that frame. Moved last, behind its own guard.

Defensive work that is really regression containment: `73b4dc2` pinned the swap
chain to the window so depth could not be lost to a size mismatch; `8684cb8`
added a second depth path (`SV_Depth` sampled from the client surface when the
copy cannot match).

Current state at HEAD:

- copy path only when `source.Width == target.Width && source.Height ==
  target.Height` (`windows/overlay/MSOverlayRender.cpp:665-680`); otherwise the
  draw runs as **32 fullscreen bands** (`:748-762`) so ReShade's Generic Depth
  heuristic sees depth-using draws. That is the price of supersampling with
  depth on: 32 draws at the *render* resolution.
- shared surface, once seen, is the only source; a missed key costs a frame of
  the same surface (`:640-650`), 6 ms `AcquireSync`.
- `open-issues.md` §1 is still open: MXAO trailing ghosts, waiting on a `FRAME`
  line from an affected machine.

So depth has been lost twice by the colour lane and twice by geometry, and its
last two "fixes" were reverts of the feature that broke it.

### 2.2 Colour — 11 code commits, "has never published"

Order of attempts, each one a different theory of which code runs:

1. `8a1ff95` — exporter lived in `bridge/MSDepthCapture.cpp`, compiled into the
   runtime and the injector, **not** into the image the client carries. The record
   stayed empty.
2. `3460063` — moved to the OM detour because Present is not hooked on the
   read-only route. Added a separate frame counter because the shared frame
   number never moved.
3. `63fad9c` — the host patches slot 33
   (`OMSetRenderTargetsAndUnorderedAccessViews`), not `OMSetRenderTargets`; the
   new body was in code the client never calls.
4. `32370d5` — the OM detour returned early when the depth argument was null,
   which is the normal call in this client, so the copy never ran and wrote no
   refusal either.
5. `230d67e` — switched off behind a bridge word because it was destabilising
   depth.
6. `74df84f`, `eaeca90` — log the gate, the missing bridge and the detached
   context.
7. `58a657d` — colour branch number rides the depth record so a refusal cannot
   stay silent.
8. `df36ae9`, `569772a` — accept 10-bit/16-bit-float, record the shape of each
   bind target.

Current state at HEAD:

- enabled only while the consumer writes 1 at bridge `0x1E80`
  (`windows/stub/MSDepthStub.cpp:623-627`);
- one copy per 100 ms (`colour_due`, `:584-588`) — separate from the frame rate;
- first render target of a bind, only if its shape matches the swap chain
  (`:590-612`); falls back to the back buffer, then to the bound target
  (`:535-574`);
- refusal codes 0–13 written to `BridgeColorStatus`.

Latent bug in the same lane: the request word is written **once per host
lifetime**, not once per target process — `static bool asked` survives a pid
change in `windows/external/MSExternalDepth.cpp:498-504`. A second client in the
same host session never gets a colour request, and the lane stays off with no
error.

`open-issues.md` §"Open work: effects under the UI" is still open. Colour has been
"fixed" more times than any other feature in the window and has still never been
confirmed publishing in a live session by the record itself.

### 2.3 Supersampling / output scale — on, off, on, off, on in 107 minutes

| Commit | Direction | Reason |
|---|---|---|
| `a715d52` 16:45 | on | window was grown then clamped to the monitor, so 1440 on 1080 never upscaled |
| `6d1a605` 17:29 | off | menu at ¾ size; depth copy stopped matching |
| `9024f86` 17:37 | on | UI scale handshake + `SV_Depth` depth |
| `73b4dc2` 17:50 | off | "depth is native-only until upscaling can be inserted after the effect chain" |
| `8684cb8` 18:32 | on | same restore as `9024f86`, with more logging |
| `06e8953` 18:44 | on (fix) | UI scale was published before the window had a size |
| `4752ff6` 19:27 | on (extend) | 4K option and the wasted-on-1080p warnings |

The same block of `resize()` was added, deleted, re-added, deleted, re-added.
Diff `a715d52` against `8684cb8`: the second restore is the first one plus
`windowHeight_` and `window_height()`. Two features' worth of state was bolted
onto a function that had one job, to make the same feature work a second time.

Current state at HEAD:

- `resize(w,h,renderHeight)` scales the buffer, keeps `windowHeight_`
  (`MSOverlayRender.cpp:189-206`);
- the early-out compares the **scaled** size (`:206`), so a change of the
  requested height with an unchanged window still resizes — correct, but only
  because both values are computed at the top;
- Present downscales; the shader applies the unsharp mask at the *upscale* ratio
  and the box filter on the *downscale* path (`:121-146`);
- notes in the UI state when a 4K request is wasted on a 1080p display
  (`launcher/src/pages/Settings.tsx`);
- turning output scale on silently turns frame generation on
  (`onChange` couples them).

### 2.4 UI scale — 6 fixes, and one branch that has never run

Broken by:

1. `19163dd` (pre-base) — composing larger scaled the menu with the picture.
2. `6d1a605` — menu drawn in swap-chain pixels came out at three quarters.
3. `06e8953` — the ratio was published before the window had a size, so the
   add-on read nothing.
4. `e748158` — not scale at all: OptiScaler shipped as `winmm.dll`, the overlay
   imports winmm, so a second presenter drew on top of ours: "the doubled UI."

Current state at HEAD, and this is a live defect:

- `MSWindowsOverlay.cpp:897-904` publishes the ratio **before**
  `renderer->initialize` (`:921`), when `window_height()` is still 0. The
  condition can never be true; the `else` always runs and clears the variable.
  It is dead code that reads as the real handshake.
- The real publish is per frame at `:1299-1306`, and the add-on reads it live
  (`MSMenu.cpp:3510-3518`).
- ReShade's own pages still draw at swap-chain scale — accepted in `9024f86`
  and never fixed; the pinned-overlay note in `open-issues.md` still applies.

Two implementations of the same publish, one of them dead, with a comment
claiming it is the one that matters.

### 2.5 Effects visibility — mirror policy flipped 3×, page moved 4×

Mirror policy:

| Commit | Policy | Stated reason |
|---|---|---|
| `7054f9f` | preset-only | 665 files compiled in 95 s; `SkipLoadingDisabledEffects` ignored by ReShade 6.8 |
| `4cc99a6` | full | "the selective mirror made the library invisible" |
| `e748158` | preset-only + `loaded-effects.txt` | 3-minute startup; `DLSS5_Feed.fx` alone took 48 s |

Page placement:

| Commit | Placement |
|---|---|
| `f3e3645` | separate Library page with Add |
| `6d1a605` | "Installed, not loaded" section under the loaded list |
| `230d67e` | separate tab removed; list inside the effects page |
| `1417ba6` | rows moved into the same scroll, 400-row cap, Load per row |

Path mismatch "fixed" twice, in opposite directions: `b9eca47` moved the Load
button's destination from `Shaders\User` to the search root, on the stated
grounds that the preset mirror writes to the root. It does not: the controller's
`defaults()` has passed `shaders / L"User"` to the mirror since `7054f9f`, and a
preset effect lands at `Shaders\User\Community\…`. HEAD therefore has the same
effect copied to two different parents — `Shaders\…` from Load,
`Shaders\User\…` from the mirror — both visible under the one recursive glob,
which is a duplicate load, not a missing one. The uncommitted working tree flips
the Load target back to `User`. The two justifications cannot both be true, and
nothing in the tree can settle it except a test.

Also in this lane: `326aef4` (Load reloads but ReShade does not rescan the
search path — reselecting the preset is the full reload).

Current state at HEAD:

- `refresh_library` scans `user-effects\Shaders`, `user-effects` flat, and the
  kit's live `Shaders` tree by hand (`MSMenu.cpp:4133-4178`);
- `library_rows` renders it inside the effects scroll (`:2337-2373`);
- `draw_library` still exists with its own search box and an "Add" button and is
  `[[maybe_unused]]` — dead, but compiled and still a plausible landing site for
  the next edit;
- `add_library_effect` copies to the search root — the disagreement above — and
  reselects the preset;
- the controller mirrors `mirror_preset_effects` + `mirror_loaded_effects` (both
  called from `defaults()`), and both are marked `[[maybe_unused]]` despite being
  called, plus `mirror_tree` for textures.

The durable truth (`user-effects`) and the disposable truth (the kit mirror)
live in two directories with two lifetimes — the kit is deleted on exit
(`3abc5ba`). Every "library is empty" report is one of those two being read
while the other was meant.

Note that a tested module already exists for exactly this: `MSEffectFiles.h`
(`search_folders`, `find_effect_files`, `searched`, `duplicate_effects`) with
tests at `MSMenuModelTests.cpp:667-723`. The library scanner does **not** use
it; it re-implements a recursive walk with its own dedupe.

### 2.6 Frame generation — propagation fixed twice; heuristic lasted 2 min

1. `d76a335` (pre-base) — launcher passed the flags to an overlay the controller
   had already started. Launcher now writes `Session.ini`; controller reads it
   before creating the overlay.
2. `df06181` — same class again on the automatic path: `start_renderer` never
   called `apply_session_settings`, so `frameGeneration=1` stayed in the file.
   "The overlay log had no OUTPUT line at all, which is the tell."
3. `621cc7a` → `7ae6c5e` — a 32×32 centre readback decided whether the
   interpolated present was safe; reverted two minutes later as too coarse.
4. `402ce89` — a Statistics card, so the presented rate is measured, not
   inferred.

Current state at HEAD: two presents per captured frame whenever
`frameGeneration_ && previousColorView_` (`MSOverlayRender.cpp:727-733`); no
motion gate; the cross-fade at 0.5 is the documented limit
(`open-issues.md` §6). Propagation at HEAD has two writers — `Session.ini` for
the controller (`MSWindowsController.cpp:603-644`, called at `:660` and `:692`)
and direct env in `launcher/src-tauri/src/control.rs:60`. The renderer reads the
env once at start (`MSWindowsOverlay.cpp:687-689`), the add-on reads it once
statically (`MSMenu.cpp:3520-3527`).

---

## 3. Root causes

Six. The first four are seams; the last two are why the seams keep reopening.

### RC1 — One number serves four contracts: the swap-chain pixel size

`width_/height_` are simultaneously:

1. the effect/UI coordinate space (ReShade draws in swap-chain pixels),
2. the depth attachment size, and therefore the key that decides whether the
   client's shared surface can be copied at all,
3. the comparison key for the "nothing to do" early-out in `resize()`,
4. the space the capture is presented into.

Changing it to implement supersampling therefore silently rescales the menu and
silently breaks the depth copy. That is exactly `6d1a605` and `19163dd`, and the
reason `9024f86` and `8684cb8` had to invent two separate compensations
(`PRISMSHADE_UI_SCALE`, `SV_Depth`) in the same commit.

The fix shape is not another compensation: the buffer size and the presentation
rect are different concepts, and the depth key should be the *client surface*
size, not the attachment size.

Evidence: `a715d52`, `6d1a605`, `9024f86`, `73b4dc2`, `8684cb8`, `06e8953`,
`4752ff6`; `MSOverlayRender.cpp:189-206`, `:665-680`.

### RC2 — One detour, four jobs, no isolation

`OMSetRenderTargets*` carries: the depth sample, the colour copy, the pass-ring
record, and the relay to the client. A fault or an early return in any one job
takes the others with it. Colour was added to a body depth already depended on,
and depth paid for it twice.

Evidence: `8a1ff95` (wrong module), `3460063` (wrong hook), `63fad9c` (wrong
slot), `32370d5` (early return on a normal call), `230d67e` ("destabilising
depth"), `9024f86` ("depth had been dying with the colour lane"). Current code
still nests the jobs in one function (`MSDepthStub.cpp:1047+`), with colour
after depth and behind a bridge word — ordered correctly, not isolated.

### RC3 — Two directory truths, one of them disposable

`%LOCALAPPDATA%\PrismShade\user-effects` is the person's; `<kit>\reshade-shaders`
is the session's and is deleted on exit. Compilation reads the second; the
library list reads the first; the preset mirror and the Load button write the
second by two different rules — and have disagreed about the subdirectory twice,
in opposite directions. Any change to the mirror policy or the target
path changes what "installed" appears to mean.

Evidence: `7054f9f`, `4cc99a6`, `e748158` (policy flips), `b9eca47` (target
path), `326aef4` (no rescan), `3abc5ba` (kit removed on exit), `f3e3645`,
`230d67e`, `1417ba6` (listing moved). The tested `MSEffectFiles` module exists
and is bypassed.

### RC4 — Settings have no single owner

The same three values travel launcher settings → `Session.ini` → controller env
→ overlay env, and are read at four different times: once in the launcher, once
per session in the controller, once at overlay start, once statically in the
add-on. Miss one hop and the feature runs on defaults with no error — which is
`d76a335` (22 Nov 17:31) and `df06181` (23 Nov 16:08) in the same class,
twenty-two hours apart.

The UI scale has the same shape inside one file: published at `:897` (dead,
before initialisation) and at `:1299` (live), with the add-on reading it live.

Evidence: `d76a335`, `df06181`, `06e8953`, `9024f86`, `4752ff6`; `control.rs:60`
vs `lib.rs:342-347`; `MSWindowsOverlay.cpp:897` vs `:1299`.

### RC5 — Verification is a session log, not a contract

Every fix in this window ships with a new log line and a sentence about what a
session should show: `OUTPUT upscale=… framegen=…`, `COLOUR none reason=…`,
`FRAME client=… swap=… dpi=… monitor=…`, `COUNTERS om33=…`. Useful, and still
not a test. `open-issues.md` says it outright: "No automated test covers the
overlay frame path: it needs a GPU and a live capture."

What exists: packet codecs, colour scaler, menu model, frame pacer, window
rules. What is missing: anything that runs `resize()`, `draw()`, the mirror, or
the settings hop. So the first evidence that a fix worked is the next person's
screen, and the first evidence it broke something else is also the next
person's screen.

The churn intervals make the point: `621cc7a`→`7ae6c5e` 2 minutes;
`a715d52`→`6d1a605` 44 minutes; `6d1a605`→`9024f86` 8 minutes;
`9024f86`→`73b4dc2` 13 minutes; `73b4dc2`→`8684cb8` 42 minutes.

### RC6 — Duplicated implementations survive the pivot

Each pivot leaves the old copy behind, still compiled, still plausible:

- `library_rows` (live) and `draw_library` (dead, `[[maybe_unused]]`) — two
  library UIs, two scan triggers, two search fields;
- `mirror_tree`, `mirror_preset_effects`, `mirror_loaded_effects` — three
  mirror policies in one file, the last two marked `[[maybe_unused]]` although
  they are called;
- UI scale published in two places, one impossible;
- colour export called from both OM bodies, which is how `63fad9c` happened;
- `interface_scale` sits under a comment that still says "read once: it cannot
  change while the overlay is running" — the reader is now live.

A fix lands in the copy the author was looking at. The other copy is what the
next bug report hits.

### The link between all six

> A feature is only as reliable as the *contract* it was written against, and
> here every contract is a side effect of another feature's implementation.

Depth depends on the swap-chain size (supersampling), on the detour body
(colour), and on the settings hop (output scale on/off). Colour depends on the
same detour and on a handshake word. UI scale depends on the same size. Effects
visibility depends on a mirror that supersampling does not touch but the kit
lifetime does. Frame generation depends on the settings hop and shares the
present path with supersampling. Four of six sit on the swap chain (depth,
supersampling, UI scale, frame generation); three of six share the detour and
the present path (depth, colour, frame generation); three share the settings hop
(depth, supersampling, frame generation).

---

## 4. Tests that would have caught each

Proposed, not written. Each names the earliest commit it would fail on, so it
can be checked against history (`git checkout <commit>`, apply the test, expect
red).

### T1 — Swap-chain geometry contract
**Catches:** `a715d52`, `6d1a605`, `9024f86`, `1ea33a0`/`19163dd`,
`8684cb8`, `06e8953`, `4752ff6`.

Extract the size decision from `OverlayRender::resize` into a pure function
(window w/h, requested render height) → (buffer w/h, window h, ratio). Table
test:

- `(1920,1080,0)` → buffer 1920×1080, ratio 0;
- `(1920,1080,1440)` → buffer 2560×1440, window 1080, ratio 1.3333;
- `(1920,1080,2160)` → buffer 3840×2160, ratio 2.0;
- `(1920,1080,720)` → unchanged (never downscale by request);
- `(1920,1080,20000)` → unchanged (bound);
- same request twice → early-out true;
- window resize with unchanged request → early-out false.

Plus the ratio check: publish function returns 0 until the client height is
known, then the ratio. **The second assertion alone fails `06e8953`**, and the
early-out assertion fails `6d1a605`/`73b4dc2` because two different contracts are
being compared in one integer.

Where: `windows/tests/MSOverlayGeometryTests.cpp`, new target linked against a
small header. No GPU.

### T2 — Depth survives the size difference
**Catches:** `6d1a605`, `73b4dc2`, `8684cb8`, `9024f86`.

WARP `ID3D11Device` + hidden window + blt-model swap chain (both exist in
`MSDepthHost.cpp` already). Feed a 320×180 synthetic shared depth with a
gradient; request a 2× render height; draw; read back the depth attachment.
Assert: every pixel is in `(0,1)`, the gradient is monotonic along the axis it
was built on, and depth is not the cleared `1.0`. Second case: same size →
copy path taken (assert one draw, not 32). Third case: pointer-surfaces where
the client publishes nothing → attachment keeps the previous frame, not the
uploaded stand-in.

This is the single test that would have caught the two reverts and proved the
compensation works, instead of "depth went away" being discovered on a screen.

### T3 — Frame generation present shape
**Catches:** `621cc7a`, `7ae6c5e`, `df06181`.

Same harness as T2. Import two frames differing by a known constant. Draw with
generation on. Assert: `presented_` increases by 2 per draw; the first present's
readback is the 0.5 blend of the two frames (within 1/255); the **count is
identical whether the two frames are equal or differ** — that last assertion is
the motion gate's epitaph, and it also pins the documented behaviour so nobody
re-introduces a heuristic without deciding to.

Propagation half, in T4.

### T4 — Session settings reach the overlay
**Catches:** `d76a335`, `df06181`, `4752ff6`.

Extract the `Session.ini` parse into a pure function (it nearly is: keyword →
env). Test: given `frameGeneration=1`, `outputHeight=1440`, `captureFps=sixty`,
the resulting environment map has the three variables. Then a control-flow test
that **every** path that creates the overlay calls it: `start()` and
`start_renderer()` (or, cheaper and more honest, a repository test asserting
`CreateProcess` for the overlay is reachable from only one helper that applies
settings first). Add `p2160 → 2160` to the Rust mapping so the launcher enum
cannot drift from the Windows parser.

This is the only way the same bug cannot ship twice: `d76a335` and `df06181`
were both "one start path missed the settings."

### T5 — Mirror and library agree
**Catches:** `7054f9f`/`4cc99a6`/`e748158` (policy), `f3e3645`/`230d67e`/
`1417ba6` (visibility), `b9eca47` (path), `326aef4` (reload), `3abc5ba`
(lifetime), and the duplicate scanners.

Filesystem test in temp dirs, using `MSEffectFiles` rather than a new walker:

1. library has `A.fx`, `B.fx`; preset names `A`. Mirror contains `A` only.
   Listing contains `B` and not `A`.
2. `add(B)` → mirror contains `A` and `B` at the **same relative paths** the
   preset mirror produces — specifically, under `Shaders\User`, so one effect
   file exists at one path. This assertion fails on HEAD in both directions:
   `b9eca47` moved Load to the root while the controller still mirrors under
   `User`.
3. wipe the kit directory (simulated exit), rescan → listing still contains
   `A` and `B` from `user-effects`, nothing is reported as installed-but-not-
   loaded that is actually loaded.
4. preset switched to `B` only → `A` pruned from the mirror, still listed.
5. `B.fx` present in both `user-effects\Shaders\Pack` and
   `user-effects\Shaders` — one row, not two, matching `find_effect_files`.

Assertion 2 fails `b9eca47` and still fails on HEAD (Load writes to
`Shaders`, the mirror to `Shaders\User`). Assertion 3 fails the
full-mirror/`4cc99a6` configuration (nothing to list) and the selective one
(`e748158`) if the persisted list is empty. Assertion 5 is the tester already in
the repo, applied to the real path.

### T6 — Detour jobs are isolated
**Catches:** `8a1ff95`, `3460063`, `63fad9c`, `32370d5`, `230d67e`, `9024f86`.

Extend `prismshade_stub_self_test` (`MSStubSelfTest.cpp` already drives the stub
in-process). Call the OM body with:

- a null depth view (the client's normal call) → depth record still advances,
  colour status has a **reason**, not silence (`32370d5`);
- a render target whose `GetResource` faults → depth record and pass ring still
  advance for that call (`9024f86`);
- a bind with no targets → back-buffer fallback taken, status written;
- ask word 0 → no colour copy, depth unaffected (`230d67e`);
- ask word written → exactly one copy inside 100 ms, two binds do not copy
  twice;
- a new pid in the host → the ask word is written again (current latent bug).
- a call through each patched slot asserts the same colour status — this is the
  test that makes `63fad9c` impossible.

The harness reaches the body, so it does not need the client. Faulting views are
the hard part; a vtable thunk in the test that throws from `GetResource` is
enough for the `__try` path.

### T7 — Log contract, for the paths T2/T3 cannot reach
**Catches:** "dead on the automatic path" (`df06181`, `d76a335`), silent colour
(`32370d5`), silent UI scale (`06e8953`).

Run the overlay in `--check`/preview mode with a synthetic feed. Assert the log
contains `OUTPUT upscale=<n> framegen=<n>`, one `COLOUR` line whose reason is a
number, and one `FRAME` line with four fields. Not a substitute for T2, but it
turns "no OUTPUT line at all, which is the tell" into a failing test instead of a
post-mortem. Cheap, and it runs in the existing `prismshade_windows_*` ctest
family.

### T8 — Repository gate: no duplicate implementations
**Catches:** RC6 — and therefore a large share of everything above.

`tools/verify_repository.py` already checks CMake coverage and script modes.
Add three checks, each a handful of lines:

1. no `static` function marked `[[maybe_unused]]` that has a call site (fails
   today on `mirror_preset_effects`, `mirror_loaded_effects`, `draw_library` is
   correctly unused and must be deleted instead);
2. exactly one definition of the library scan (a name/pattern allowlist), so the
   dead `draw_library` cannot come back;
3. `SetEnvironmentVariableA("PRISMSHADE_UI_SCALE"` appears once — one publish
   site, or the test fails.

This is the one test that pays for itself immediately: it fails on HEAD, in
three places.

### Mapping summary

| Root cause | Tests | Earliest failing commit |
|---|---|---|
| RC1 swap-chain size as four contracts | T1, T2 | `a715d52` |
| RC2 shared detour | T6 | `8a1ff95` |
| RC3 two directory truths | T5 | `b9eca47` (and `4cc99a6` for policy) |
| RC4 settings with no owner | T4, T1 (ratio) | `d76a335`, `06e8953` |
| RC5 verification is a log | T2, T3, T7 | `621cc7a` |
| RC6 duplicate implementations | T8, T5.2 | `63fad9c` (colour in two bodies), `1417ba6` (two scanners) |

---

## 5. What is still broken or fragile at HEAD

Ordered by how likely it is to regenerate a report like this one.

1. **Dead UI-scale publish** at `MSWindowsOverlay.cpp:897-904` — cannot run
   (called before `initialize`), and its comment says it is the handshake.
   Delete it or move the publish after the first resize; T8.3 enforces one.
2. **Colour request is one-shot per host, not per process**
   (`MSExternalDepth.cpp:498-504`). Second client in a host session: colour
   silently off. T6 covers it.
3. **Supersampling + depth = 32 fullscreen draws at render resolution**
   (`MSOverlayRender.cpp:748-762`). Correct, expensive, and undocumented in the
   UI: the 4K option doubles that cost again. `21-performance.md` should own the
   number; nothing measures it.
4. **Two library UIs**, one dead (`MSMenu.cpp:4278`). Any future library change
   can land in the dead one.
5. **Two mirror-policy functions marked unused but called**
   (`MSWindowsController.cpp:142`, `:228`) — the attribute is a lie that hides
   which path is live.
6. **Effects page bypasses `MSEffectFiles`**, the only tested implementation of
   "which files does ReShade see." This is how `b9eca47` and the duplicate-copy
   problems came back. The Load destination is currently `Shaders\` while the
   mirror writes `Shaders\User\` — one effect, two copies, both in the glob.
7. **ReShade's own pages are still unscaled** under supersampling — accepted
   limitation, stated in `9024f86`, never listed in `open-issues.md`.
8. **Depth trails (open-issues §1)** are still open on a real machine. T2 would
   not catch a producer-timing trail; that needs the `FRAME … missed=` line the
   doc already asks for.

---

## 6. Priority

If only three tests get written:

1. **T2** (depth survives supersampling). It is the one that unblocks the
   feature that has been reverted three times, and the harness exists.
2. **T5** (mirror and library agree). It closes the longest-running loop in the
   project — three mirror flips and four page moves.
3. **T4** (settings reach the overlay). Two identical bugs, six weeks apart, both
   invisible until a log was read.

Then **T8**, because the duplicate-implementation pattern is what turns each of
these fixes into the next regression.

---

## 7. Commit index

Base: `4cc99a6`. Range audited: `4cc99a6..HEAD` (`6bcf557`), 49 commits.

Colour: `8a1ff95` `3460063` `63fad9c` `32370d5` `230d67e` `74df84f`
`eaeca90` `9024f86` `58a657d` `df36ae9` `569772a` `2dfef96`

Depth: `df36ae9` `569772a` `bb068bd` `58a657d` `73b4dc2` `6d1a605`
`8684cb8` `9024f86` `230d67e` `32370d5`

Supersampling / output scale: `a715d52` `6d1a605` `9024f86` `73b4dc2`
`8684cb8` `06e8953` `4752ff6` `326aef4`

UI scale: `6d1a605` `9024f86` `8684cb8` `06e8953` `e748158`

Effects visibility: `7054f9f` `f3e3645` `4cc99a6` `6d1a605` `230d67e`
`1417ba6` `06e8953` `e748158` `b9eca47` `326aef4`

Frame generation: `d76a335` `4e4973f` `4cc99a6` `df06181` `402ce89`
`621cc7a` `7ae6c5e`

Pre-base commits cited: `1ea33a0` `19163dd` `4e4973f` `d76a335` `7054f9f`
`f3e3645` `cfb4ccf` `bed1e68` `4f79ec8`
