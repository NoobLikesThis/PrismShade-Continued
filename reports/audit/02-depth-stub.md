# Audit 02 — Depth stub: detour safety, manual-map, bridge, colour, integrity, threads

Read-only audit. Nothing was edited, built, or run.

## Scope

| Item | Path |
|---|---|
| Subject | `windows/stub/MSDepthStub.cpp` (4477 lines) |
| Bridge contract | `windows/bridge/MSBridgeLayout.h`, `windows/transport/MSDepthPacket.h`, `windows/transport/MSBridgeRing.h` |
| Argument contract | `windows/loaders/MSManualMap.h` |
| Cluster helper | `windows/proxy/MSSkyCluster.h` |
| Consumer (colour/depth) | `windows/external/MSExternalDepth.cpp:490-610`, `windows/overlay/MSWindowsOverlay.cpp:1132-1159` |
| Host counterpart | `windows/loaders/MSManualMap.cpp:2753-2777`, `3314-3320` |
| Build wiring | `windows/CMakeLists.txt:160-173`, `293-336` |
| Self-test | `windows/tests/MSStubSelfTest.cpp:105-211` |

Method: full read of the subject and both contracts, plus targeted greps for `kOmClearSlot`,
`BridgeColorStatusOffset`, `restore_patched_site`, `ResolveSubresource`, `is_readable`,
`CreateTimerQueueTimer`, `0x1E80` and `PS_STUB_*`. Findings are code-derived; none were
reproduced live. Where a claim depends on shipped behaviour it is marked **unverified**.

Build note, not a defect: `MSStubNames.h` is generated (`CMakeLists.txt:172`) into
`${CMAKE_BINARY_DIR}/generated` and is absent from the source tree. The `.cpp` only compiles
through the CMake target.

---

## Severity summary

| # | Finding | Severity |
|---|---|---|
| 1 | `kOmClearSlot` is 53 = GenerateMips, not ClearDepthStencilView (52) | **Critical** |
| 2 | `restore_patched_site` writes a read-only page | **High** |
| 3 | `ResolveSubresource` cannot convert depth; single-sample D32 never publishes | **High** |
| 4 | `hook_set_shader` is the only detour with no SEH guard | **High** |
| 5 | Cross-thread use-after-free on `gSelected` / `gCapturedView` | **High** |
| 6 | `copyBusy` / `gInlineSampling` latch after a swallowed fault | **High** |
| 7 | `hook_present` and the colour lane under it are unguarded | **High** |
| 8 | Prologue patch writes are not ordered safely | **High** |
| 9 | Trampoline promotion range is 7 bytes short of the relay | **High** |
| 10 | Trampoline page promoted to RX, then reused by later rebinds | Medium |
| 11 | Colour reason numbers diverge from the shared enum | Medium |
| 12 | Colour copy is unthrottled on the null-render-target branch | Medium |
| 13 | Magic bridge words `0x1E80`/`0x1E88` outside the layout header | Medium |
| 14 | `record_target_shape` reads `views[0]` without checking `count` | Medium |
| 15 | Self-integrity check cannot see the attack it names | Medium |
| 16 | `gScannedView` reference leaked on invalidate | Medium |
| 17 | Candidate `GetDesc`/`GetResource` unguarded after only a vptr check | Medium |
| 18 | Present rebind leaves stale Dr0 on every other thread | Medium |
| 19 | Relay install nulls `gOriginalPresent` | Medium |
| 20 | Unguarded vptr derefs in the install path | Medium |
| 21 | Unguarded prologue decode in `install_present_detour` | Medium |
| 22 | Null `gOriginalOMSet` silently swallows the client's bind | Medium |
| 23 | Non-atomic sequence / ring writes from two writers | Medium |
| 24 | `PS_STUB_ATTACH` reports success having installed nothing | Medium |
| 25 | `PS_STUB_SAMPLE` crosses the export boundary unguarded | Medium |
| 26 | `is_readable` is dead code using `IsBadReadPtr` | Low |
| 27 | `kDepthProbeHeader` documented 7 words, writes 9 | Low |
| 28 | Silent colour refusals contradict the "every branch leaves a number" rule | Low |
| 29 | Per-frame `QueryInterface` in the colour path | Low |
| 30 | `PS_STUB_END` tears nothing down | Low |
| 31 | Duplicate stage 84; shape fault resets to 0 | Low |
| 32 | `reserved` in `BridgeSharedDepth` means two different things | Low |
| 33 | Header-blank branch is a stage word only | Low |

---

## 1. OM detour safety

### 1.1 Critical — `kOmClearSlot` points at GenerateMips

`MSDepthStub.cpp:2872`

```cpp
constexpr std::size_t kOmClearSlot = 53;
```

The file's own slot map says otherwise twice: `kClearDepthSlot = 52` with a seven-line
justification (`:63-66`), and the comment at `:2870` claims "53 is ClearDepthStencilView".

`ClearDepthStencilView` is slot 52 and `GenerateMips` is 53. The file is right in one place
and wrong in the other, and the wrong one is the one that leaves the process.

Consequences, all on the host side:

- `PS_STUB_OM_ENTRY` publishes `liveTable[53]` into `kOmClear` (`:3584`, `:2907-2909`).
- `MSManualMap.cpp:2759-2773` reads that word and records it as `omClearRva`, logging it as
  "clear-rva". The offset dumper, and anything anchoring a table search on it, is anchored on
  GenerateMips.
- `publish_relay_patch` correctly uses `kClearDepthSlot` (`:2588`), so the *detour* installs on
  52 while the *published anchor* is 53. Two different entries are described by one name.

Fix: delete `kOmClearSlot` and use `kClearDepthSlot` at `:3584`. Keep one constant per slot;
the pair existing at all is the defect.

### 1.2 Medium — a null `gOriginalOMSet` silently eats the client's bind

`MSDepthStub.cpp:1082-1091`

```cpp
const auto original = reinterpret_cast<OMSetRenderTargetsFn>(gOriginalOMSet);
volatile bool replayed = original == nullptr;
if (original != nullptr) { __try { original(...); replayed = true; } ... }
```

A null original is treated as "nothing to forward" rather than a refusal. The detour then
records the shape, samples, and returns — the client's render targets were never bound. The
frame renders into whatever was bound last, and every downstream symptom reads as a game bug.

This is reachable: `attach_context` (`:3697-3700`) installs the hook through
`patch_live_slot`, which only writes `*original` when it was null (`:2841`), and the host-side
`manual_map_patch_om` install can seed the slot with nothing.

Fix: if `original == nullptr`, forward nothing but also publish a distinct stage and
uninstall/refuse — do not stand in for the client's bind. A detour that cannot call through
must not be installed.

### 1.3 High — `hook_set_shader` has no guard anywhere

`MSDepthStub.cpp:1944-2016`

Every other detour has an outer `__try` (`:1037`, `:1162`, `:1211`). Slot 9 has none, and in
the body:

- `:1960-1961` dereferences the incoming `context` vptr twice, unguarded.
- `:2015` calls `sample_bound_depth()` — the whole capture path — unguarded.
- `:1949` calls the original with no guard, so a trampoline fault takes the thread.

Slot 9 runs thousands of times per frame. A single wild pointer here ends the session with no
stage word, which is the failure mode the rest of the file spent a hundred stages avoiding.

Fix: split into `hook_set_shader_body` + a guarded `hook_set_shader`, exactly the shape used at
`:1034-1042`.

### 1.4 High — two detour entry paths, one of which is unguarded

`MSDepthStub.cpp:2057-2166`

`hook_present` has no `__try` at all. Everything it calls is likewise unguarded on that path:

- `export_back_buffer` (`:535-574`): the `GetResource` at `:559` and the `QueryInterface` at
  `:561` sit outside the guarded block that surrounds only `OMGetRenderTargets`.
- `export_colour` (`:488-530`): `GetDesc` (`:493`), `QueryInterface` (`:504`), `CopyResource`
  (`:515`), `Flush` (`:516`) — none guarded.
- `follow_chain_entry` (`:2032`), which calls `restore_patched_site` (finding 2).

The colour lane is guarded on the OM-UAV route (`:1200-1204`) and unguarded on the Present
route. Same code, two postures.

Fix: wrap the body of `hook_present` the way `:1034` does, and give `export_colour` its own
guard so both callers inherit it.

### 1.5 Medium — relay install destroys the Present trampoline

`MSDepthStub.cpp:2764-2765`

```cpp
gPatchedSite = nullptr;
gOriginalPresent = nullptr;
```

`gOriginalPresent` is the Present route's trampoline, installed by `install_present_detour`
(`:2392`, `:2506`, `:2569`). Nulling it here means a live `hook_present` returns
`DXGI_ERROR_INVALID_CALL` instead of presenting (`:2162-2163`) — a frozen renderer, not a
crash.

On the current call path (`run_init` 18..24, `:4105-4110`) the Present detour has not been
installed yet, so the ordering happens to save it. That is luck, not design.

Fix: drop both assignments. This function owns the OM/clear entries; it does not own Present's.

### 1.6 Medium — the Dr0 route leaves stale arms and stomps the client's registers

`MSDepthStub.cpp:235-277`, `:2032-2055`

`arm_thread_breakpoint` (`:247-248`) clears `Dr7` bits `L0|G0` and sets `L0`, and overwrites
`Dr0` unconditionally. It never saves or restores what the client had there. A client that
keeps its own debug registers — the same class of client this file spends its comments
avoiding — loses them silently.

`follow_chain_entry` (`:2041-2048`) re-installs on a moved entry without disarming the old
address. Every other thread still has `Dr0` on the previous entry, so it raises `#DB` at an
address the handler no longer recognises (`:205`) and the client receives an
`EXCEPTION_SINGLE_STEP` it did not ask for, inside `dxgi`.

Threads created after the walk are never armed either — noted in the comment at `:279-282`,
but the consequence (silently missed frames from every late thread) is not.

Fix: read `Dr0`/`Dr7` before writing and keep them per-thread for restore; and on rebind, walk
the threads again with the *old* address to clear it before arming the new one.

---

## 2. Manual-map constraints

### 2.1 Medium — unguarded vptr reads in the install path

`MSDepthStub.cpp:324-340`, `:3802-3826`, `:2834-2847`

- `copy_table` reads `*reinterpret_cast<void ***>(object)` at `:326` **before** its `__try`,
  which only covers the `memcpy`.
- `hook_factory` does the same at `:3807`, on an address the host supplied in
  `a->factoryObjects[i]`.
- `patch_live_slot` dereferences `*cell` at `:2838` and again at `:2841`.

All three are called from `run_init` (`:4001` `install_factory_hooks`, `:3697` inside
`attach_context`) with no enclosing guard. An AV here happens on the threadpool callback and
takes the process down — the exact failure the file documents at `:866-870` as "the one habit
worth taking".

Fix: move the deref inside the `__try`, and return a stage on the `__except` path.

### 2.2 Medium — unguarded prologue decode on the host-supplied entry

`MSDepthStub.cpp:2278-2286`, `:2408-2414`

`build_call_trampoline` learned this lesson and guards its read (`:715-721`, stage 67). The
Present installer decodes straight out of the live entry, twice, with no guard. `present`
comes from `a->hookTargets[0]` or the chain's own slot (`:4249-4263`) — host-supplied.

Fix: copy 32 bytes into a local buffer under `__try` first, then decode the buffer, as
`:711-731` already does.

### 2.3 Medium — `PS_STUB_ATTACH` returns success with nothing installed

`MSDepthStub.cpp:4388-4405`

It commits a 0x1000 bridge, writes the key at offset **0** (`:4395`) while every other writer
and reader uses `BridgeKeyOffset` 0x3F0, then calls `run_init` with `patchSwapchain = 0`.

`run_init`'s no-patch path requires `gBridge.size > 0xA58` *and* the mode word at `0xA58 == 2`
(`:4029`). 0x1000 passes the size test; the word is zero. It falls to `:4047-4048`: stage 6,
`ERROR_SUCCESS`.

So the export's contract — "the same bring-up the manual map runs" (`:4385-4387`) — is never
honoured. And even if the sampler armed, `publish_colour_status` (0x1E00), the pass ring
(0x28008) and the colour record (0x1DC0) are all outside a 0x1000 page.

Fix: commit `kBridgeBytes` (1 MB, matching `MSManualMap.cpp:60`), write the key at
`BridgeKeyOffset`, and return `ERROR_NOT_SUPPORTED` when the mode word is not armed rather
than 6.

### 2.4 Medium — `PS_STUB_SAMPLE` crosses the export boundary unguarded

`MSDepthStub.cpp:4409-4412`

An exported call straight into `sample_bound_depth`, whose hazards are named at `:1760-1764`
and which the internal callers reach only through `safe_sample` (`:1823-1832`). The comment
says nothing in the live route calls it; a loader does not read comments.

Fix: route it through `safe_sample`, or delete the export.

---

## 3. Bridge publishing

### 3.1 Medium — magic words outside the layout header

`MSDepthStub.cpp:619-627`

```cpp
if (!gBridge.usable() || gBridge.size < 0x1E88) { publish_colour_status(10, nullptr); return; }
if (*reinterpret_cast<volatile std::uint64_t *>(
       static_cast<std::uintptr_t>(gBridge.base) + 0x1E80) == 0) { ... }
```

The owner of `0x1E80` is `MSExternalDepth.cpp:503`, which writes it as the "the overlay wants
colour" word. It is not in `MSBridgeLayout.h`, so it has no `static_assert` against its
neighbours — and the header's whole preamble (`MSBridgeLayout.h:4-8`) exists because two
features collided twice for exactly this reason.

The gap 0x1E20..0x1E80 is otherwise unused and free to collide.

Fix: add `kColorRequest = 0x1E80` to `MSBridgeLayout.h` and assert it clears
`kSharedColorPage`, `BridgeColorStatusOffset` and `kMsaaNote`.

### 3.2 Medium — non-atomic sequence and ring writes with two writers

`MSDepthStub.cpp:352-365`, `:402-411`, `:916-928`

`record->sequence = record->sequence + 1` is a read-modify-write from a page two threads can
own: the render thread (OM/clear detours) and the producer/timer path (`:1884`, `:1601`). Two
racing writers can leave the sequence **odd** with no writer coming back to finish, and every
reader discards the record from that point on (`MSExternalDepth.cpp:578-600`).

`record_pass_shape`'s `header->write = write + 1` (`:928`) is the same shape: two detour
threads lose entries silently.

Fix: `InterlockedIncrement64` on the sequence (it is 8-byte aligned at 0x380), and
`InterlockedIncrement` on the ring's `write`.

### 3.3 Low — `reserved` carries two meanings

`MSDepthStub.cpp:362` writes the frame period into `BridgeSharedDepth::reserved`.
`MSDepthPublisher.cpp:70` writes 0 into the same field. `BridgeSharedDepth` (`MSDepthPacket.h:90-102`)
documents neither. A consumer cannot tell a real 0-period from a producer that does not publish it.

Fix: give the frame period its own word (0x1E78 is free) or name the field.

### 3.4 Low — bounds arithmetic that is correct but one word from breaking

`MSDepthStub.cpp:3465-3476` fills `header[0..8]` at `kDepthProbeHeader` 0x1688, ending at
0x16D0 — exactly `kGpuHandle`. `MSBridgeLayout.h:73` documents the header as "7 x u64".
One more header word silently overwrites the GPU shared handle.

Fix: `static_assert(kDepthProbeHeader + 9 * 8 <= kGpuHandle)` and correct the comment.

---

## 4. Colour export

### 4.1 High — a depth resolve that D3D11 does not have

`MSDepthStub.cpp:1421-1425`

```cpp
if (source.Format != DXGI_FORMAT_R32_FLOAT || source.SampleDesc.Count > 1) {
   gContext->ResolveSubresource(gShared, 0, depth, 0, DXGI_FORMAT_R32_FLOAT);
} else {
   gContext->CopyResource(gShared, depth);
}
```

`ResolveSubresource` is a **colour** operation. D3D11 defines no depth resolve; on a depth
resource the call is invalid and does nothing (silently, without the debug layer).

The file states this itself, twice:

- `:3148-3152` — "D3D11 has no depth resolve, so ResolveSubresource did nothing and the surface
  stayed constant", which is why the shader pass at `MSMsaaResolve.hlsl` exists.
- `:3349-3351` — "A shader pass, not ResolveSubresource: that one is the colour path and leaves
  a depth resource untouched."

`publish_depth_texture` never got that memo. Its `CopyResource` branch only fires when the
client's depth is already `DXGI_FORMAT_R32_FLOAT`, and a client whose depth is `D32_FLOAT`
(`depth_score` at `:1298` explicitly accepts it) takes the resolve branch and publishes
nothing. The stage will read 85 or 148 — "published" — over a surface that was never written.

**Unverified live**: whether the client's depth is `D32_FLOAT` or `R32_FLOAT` on this build. If
it is the former, this is why the overlay's `adopt_shared_depth` returns "rejected" on runs
whose stage word says it published.

Fix: for a `D32_FLOAT`/`R32_TYPELESS` source, create the shared surface as `R32_TYPELESS`, copy
through a typeless view, or route it through the existing MSAA shader pass. Do not call
`ResolveSubresource` on depth anywhere.

### 4.2 Medium — colour reason numbers do not match the shared enum

`MSDepthStub.cpp:496-523` vs `MSDepthPacket.h:137-143` vs `MSWindowsOverlay.cpp:1139-1152`

| Stub publishes | Stub means | Header enum | Overlay prints |
|---|---|---|---|
| 5 | keyed-mutex refused (`:506`) | `ColorReasonAcquire` | "acquire" |
| 6 | `AcquireSync` failed (`:512`) | `ColorReasonRelease` | "release" |
| 7 | `ReleaseSync` failed (`:520`) | *no such value* | "unknown" |

Every "acquire" line in a log is a keyed-mutex failure, and a genuine acquire failure is
labelled "release". This is a diagnostic, so it costs nothing at runtime — and it costs the
whole bisect when it is the only channel.

Fix: add `ColorReasonKeyedMutex = 7`, shift Acquire/Release to 8/9, and update the overlay
switch in the same commit. Or renumber the stub to the header and use a new value for
keyed-mutex.

### 4.3 Medium — the colour copy is unthrottled on the branch it actually takes

`MSDepthStub.cpp:584-588`, `:610`, `:649-657`

`colour_due()` gates on `gColourPublishedAt`. That word is only updated in
`export_target_view` (`:610`). The fallback branch at `:656` (`export_back_buffer`) never
updates it, so `colour_due()` stays true forever on that path.

The file says this client calls the slot with a null depth and "passes nullptr to
OMSetRenderTargets nearly every time" (`:1101-1104`, `:1726`). So the common case takes the
branch with no gate: a full `CopyResource` + `Flush` per bind, up to twice per frame
(`:1201` and `:572`), on the render thread.

Fix: set `gColourPublishedAt` in `export_back_buffer` too, or move it into `export_colour` so
every publish stamps it.

### 4.4 Low — silent refusals

`:495` returns on a swap-shape mismatch with no `publish_colour_status`. `:502` relies on
`build_colour_shared` to publish. Both contradict the file's own rule at `:375-376` ("every
refusal leaves its branch number"). A resolution mismatch is invisible.

### 4.5 Low — per-frame `QueryInterface`

`:504` queries `IDXGIKeyedMutex` every publish. Cache the interface beside `gColorShared` and
release it in `build_colour_shared` (`:438`).

---

## 5. Self-integrity

### 5.1 Medium — the check cannot see the attack it describes

`MSDepthStub.cpp:1540-1568`

```cpp
const auto *bytes = reinterpret_cast<const unsigned char *>(
   reinterpret_cast<const void *>(&hook_om_set_targets_uavs_body));
for (int index = 0; index < 64; ++index) { hash ^= bytes[index]; hash *= ...; }
```

The comment says this catches a patch that stops the lane. What actually gets patched on this
client is the **entry** — a vtable slot (the host's clone) or the first bytes of the entry
function — never the body's first 64 bytes. `detour_hash` can only fire if something rewrites
the body itself, which nothing in this tree does.

Three further problems:

- 64 bytes may cross the end of `.text`. `CMakeLists.txt:328` merges `.rdata` and `.pdata`
  into `.text`, so the read is usually safe, but it is unverified and unguarded (it is called
  from inside `sampler_tick_body`, which is guarded, so a fault lands as stage 145 — acceptable).
- The response is `gBridge.base = 0` (`:1575`). That permanently disables every publisher in
  the image — depth, colour, counters, pass ring — on a *suspicion*, with no recovery and no
  signal beyond stage 146.
- The baseline is taken at the first tick. If the lane is armed after the host has already
  patched, the patched bytes *are* the baseline.

Fix: hash the **entry** the host was told to patch (`gOriginalOMSet`'s owner slot) plus the
body, and on change publish a reason word and stop publishing depth only — do not zero the
base.

### 5.2 Medium — `gScannedView` reference leak

`:1650-1651` `AddRef`s the scanned view. `:1591-1599` invalidates it by setting it to null
with no `Release`. One leaked reference per view invalidation, forever, inside the client.

Fix: `gScannedView->Release()` before nulling.

### 5.3 Medium — the candidate loop names the hazard, then walks into it

`MSDepthStub.cpp:1605-1641`

The comment is explicit: "a freed view still wears its vtable … the first GetDesc on a freed
object is what took the 20:5x live client down." The mitigation offered is a vptr comparison —
but a freed object's vptr still matches, because the vtable lives in d3d11's image (which is
the same observation).

`view->GetDesc` (`:1628`) and `view->GetResource` (`:1641`) are then called unguarded. A freed
candidate faults inside the vtable call, in `sampler_tick`, and lands as stage 145 with the
lane dead.

Fix: put the whole per-candidate block (`:1626-1658`) in one `__try`; on fault, strike the
candidate (`base[0xA08/8 + i] = 0`), advance the cursor and continue.

---

## 6. Threads and lifetime

### 6.1 High — `gSelected` released across threads

`MSDepthStub.cpp:1304-1328`, `:1790-1794`, `:1601`

`consider_depth_candidate` does `gSelected->Release()` (`:1322`) before storing the new
selection. `gSelected` is a plain pointer with no lock. Two callers exist:

- the timer thread (`sampler_tick` → `sampler_tick_body` → `safe_sample` → `sample_bound_depth`);
- the render thread (`hook_clear_depth_body:1015`, `hook_om_set_targets_body:1153`,
  `hook_set_shader:2015`).

`sample_bound_depth` checks `if (gSelected == nullptr)` and then calls
`publish_depth_texture(gSelected)` (`:1794`). Between the check and the call the timer thread
can release and replace it. `publish_depth_texture`'s first act is `depth->GetDesc` (`:1333`)
on freed memory.

Fix: take the reference under an interlocked swap and release it after publish, or gate the
whole selection with a small spinlock. The pointer is the one piece of shared state in the
capture path that is not atomic.

### 6.2 High — `captured_view()` returns a borrowed pointer that another thread releases

`MSDepthStub.cpp:1447-1451`, `:1017-1021`

```cpp
ID3D11DepthStencilView *captured_view()
{
   return static_cast<ID3D11DepthStencilView *>(InterlockedCompareExchangePointer(
      reinterpret_cast<void *volatile *>(&gCapturedView), nullptr, nullptr));
}
```

The CAS is atomic; the *lifetime* is not. `hook_clear_depth_body` (`:1018-1021`) does
`AddRef`, swap, `previous->Release()`. A sampler tick that read the pointer a nanosecond
earlier now holds a view whose last reference just went away, and calls `GetDesc` on it.

On the render-thread-only routes the two are the same thread, so it is safe. The read-only
sampler (`:1673-1682`) makes it unsafe.

Fix: `captured_view` should `AddRef` under the exchange (return a reference the caller owns) or
take the pointer plus a reference in one interlocked step.

### 6.3 High — two latches that never clear after a swallowed fault

`MSDepthStub.cpp:1373-1383`, `:1443` and `:976`, `:1148`, `:1154`

```cpp
static std::atomic_flag copyBusy = ATOMIC_FLAG_INIT;
...
if (copyBusy.test_and_set(std::memory_order_acquire)) { ... return true; }
```

`copyBusy` is cleared at `:1443` (and `:1401`, `:1429`). A fault between `test_and_set` and the
clear — the copy is the one D3D call in the file the comments call a stall risk — is swallowed
by an outer `__except` (`:1039`, `:1668`, `:1828`), and the flag stays set. Every later publish
returns at `:1381` with stage 89, which reads identically to "same frame, nothing new".

`gInlineSampling` (`:976`, `:1148`, `:1154`) has the same shape: a fault inside
`safe_sample()` leaves it true and inline sampling is dead forever.

Fix: clear both in a `__finally`, or clear them on the `__except` path in every caller. A latch
guarding a fault-prone section needs its clear on the unwind path, not after it.

### 6.4 Low — nothing is torn down

`MSDepthStub.cpp:4414-4471`

`PS_STUB_END` restores the two copied tables, releases surfaces and clears globals. It does not:

- delete `gSamplerTimer` (`:1676`) or the private pool (`:4346`);
- remove either vectored handler (`:295`, `:1524`);
- remove an entry patch the host installed;
- close `gProducerTimer`.

After END the tick returns early on `gDevice == nullptr` (`:1579`), so this is mostly benign —
but the handlers stay registered in a client that is expected to outlive us, and the pool
holds a thread.

Fix: `CloseThreadpoolTimer`, `WaitForThreadpoolWorkCallbacks` + `CloseThreadpool`, and
`RtlRemoveVectoredExceptionHandler` for both handles.

---

## 7. SEH guards — the pattern, and where it breaks

The file's rule is consistent where it is applied: detour body in a helper, `__try` in the
detour, stage number on the unwind path (`:1034-1042`, `:1159-1167`, `:1207-1217`,
`:1664-1671`, `:1823-1832`, `:2800-2814`).

Applied everywhere except:

| Site | Line | What is unguarded |
|---|---|---|
| `hook_set_shader` | `1944-2016` | whole function (finding 1.3) |
| `hook_present` | `2057-2166` | whole function (finding 1.4) |
| `export_colour` | `488-530` | everything (findings 1.4, 4.1) |
| `restore_patched_site` | `2820-2826` | the write (finding 8) |
| `install_present_detour` decode | `2278-2286`, `2408-2414` | client prologue (finding 2.2) |
| `copy_table` vptr read | `326` | host-supplied object (finding 2.1) |
| `hook_factory` vptr read | `3807` | host-supplied object (finding 2.1) |
| candidate `GetDesc`/`GetResource` | `1628`, `1641` | freed DSV (finding 5.3) |
| `PS_STUB_SAMPLE` | `4409` | export boundary (finding 2.4) |

`__try` cannot coexist with objects that need unwinding (C2712), which the file notes at
`:938-940`. The rule it should keep: **no SEH-protected function may construct a C++ object with
a destructor**. `export_colour` is currently pure-POD and can be guarded as-is.

---

## 8. Bounds and arithmetic

Checked and sound:

- `copy_table` refuses a short table whole rather than truncating (`:333-338`); 160 slots covers
  `ID3D11DeviceContext4`.
- `emit_absolute_jump` and every trampoline path bound `stolen` before the copy
  (`:732`, `:2288`, `:2620`), and `build_call_trampoline` checks `gTrampolineRemaining < 64`
  (`:707`) before the subtraction at `:732`, so no size_t underflow.
- `record_pass_shape` refuses a page shorter than the ring (`:913`), and
  `kPassRingOffset + kPassRingBytes` = 0x28008 fits the mapper's 1 MB page
  (`MSManualMap.cpp:60`).
- `publish_colour_status`/`publish_colour_record` gate before every write.
- `depth_score`'s aspect test promotes to `unsigned long long` (`:1275-1276`).
- `publish_depth_texture` bounds the source at 320x200..8192x8192 (`:1337-1344`).
- `relay_count`'s last slot ends exactly at its gate (`:897-901`).

### 8.1 High — the trampoline promotion stops seven bytes short of the relay

`MSDepthStub.cpp:2441-2458`

```
prologue copy   [0, stolen)
jump back       [stolen, stolen+12)
relay           [32, 44)          // emit_absolute_jump at :2446
make_executable(trampoline, stolen + 32)   // :2454
```

When `stolen < 12` the promoted range ends before the relay does. `stolen` is the byte count
covering at least 5 bytes of whole instructions — commonly 5 to 8 on an x64 prologue. At
`stolen = 6` the page is executable to offset 38 and the relay's `mov rax, imm64` runs from 32
to 43. The decode crosses into non-executable memory and the first relay jump faults.

Fix: promote `stolen + 44` (round to the page), not `stolen + 32`.

### 8.2 High — `restore_patched_site` writes a page it never made writable

`MSDepthStub.cpp:2820-2826`

```cpp
static void restore_patched_site()
{
   if (gPatchedSite == nullptr || gSavedLength == 0) return;
   std::memcpy(gPatchedSite, gSavedBytes, gSavedLength);
   FlushInstructionCache(...);
```

`gPatchedSite` was set at `:2568`, *after* `restore_page(access)` at `:2563` put the page back
to `access.oldProtect` — `PAGE_EXECUTE_READ` for dxgi's text. The memcpy is a write to a
read-only page: an access violation.

Reached from `follow_chain_entry` (`:2052`), which runs inside `hook_present` — unguarded
(finding 1.4). The failure is a dead client on a chain rebind, with the last stage word being
whatever the previous frame left.

Fix: `PageAccess a = make_writable(gPatchedSite, gSavedLength);` around the memcpy and
`restore_page(a)` after, exactly as the install does.

### 8.3 Medium — the trampoline page is promoted once, then reused

`MSDepthStub.cpp:2453-2458` promotes the page to `PAGE_EXECUTE_READ`. Later rebinds write into
the next 64-byte slot of the *same* page (`:2400-2406`) with no `make_writable`, so the copy
faults and the install refuses at stage 60.

The page is write-once by construction after the first successful install. A client that
rebinds Present (which `follow_chain_entry` exists because DXGI does) silently stops being
hooked.

Fix: track the page and its current protection; `make_writable` before each write, promote
after. Or keep the page RWX, which is what `build_call_trampoline` does at `:690-691`.

### 8.4 High — the prologue patch is not ordered safely

`MSDepthStub.cpp:2543-2562`

Absolute form:

```cpp
std::memcpy(present + 2, patch + 2, 10);   // target bytes land first
std::memcpy(present, patch, 2);            // then 48 B8
```

Relative form:

```cpp
*reinterpret_cast<std::int32_t *>(present + 1) = delta;   // displacement first
present[0] = 0xE9;                                        // opcode last
```

The comment at `:2537-2542` claims "the displacement lands first and the opcode last, so a
fault mid-way leaves a decodable instruction". Decodable is not the property that matters: on
the relative form, a thread that decodes between the two stores sees **the original opcode with
a rewritten displacement** — a valid instruction of the wrong semantics, often a jump to
garbage. On the absolute form it sees the original first two bytes followed by the tail of
`mov rax, imm64; jmp rax`.

Neither sequence is safe without stopping the threads that execute it. The file rejects
suspension for good reasons (`:2483-2489`), which leaves two honest options:

1. the hardware-breakpoint route, which writes nothing (`:2496-2511`), or
2. a two-byte `EB xx` short jump to a relay within ±127 bytes, written as one aligned 16-bit
   store, then the longer form behind it.

Fix: on the write route, refuse unless a single atomic store covers the whole patch. A
12-byte patch cannot be atomic; a 2-byte patch can. Anything else is a coin flip per frame.

---

## 9. Where the file's own comments are the finding

Three places where the prose is right and the code is not. Listed because the prose is what a
maintainer trusts.

| Line | Comment says | Code does |
|---|---|---|
| `:66` vs `:2872` | ClearDepthStencilView is slot 52 | one constant says 53 (finding 1.1) |
| `:3148-3152`, `:3349-3351` | ResolveSubresource leaves depth untouched | `:1422` uses it on depth (finding 4.1) |
| `:1605-1609` | the first GetDesc on a freed object killed 20:5x | `:1628` is that GetDesc, unguarded (finding 5.3) |
| `:2537-2542` | displacement first, opcode last, therefore safe | therefore a valid wrong instruction (finding 8.4) |

---

## 10. Fix order

If this is worked through, this order costs the least re-testing:

1. `kOmClearSlot` (1.1) — one line, and everything the host logs about the clear entry is
   wrong until it changes.
2. `restore_patched_site` protection (8.2) and the relay promotion range (8.1) — two small,
   local, no design change.
3. The guards: `hook_set_shader` (1.3), `hook_present` + `export_colour` (1.4), candidate block
   (5.3), install-path derefs (2.1), prologue decode (2.2). All additive, all the same pattern
   already in the file.
4. Lifetime: `gSelected` (6.1), `captured_view` (6.2), the two latches (6.3). These change
   ownership, so they land together.
5. Colour: reason numbers (4.2), throttle (4.3), then the depth resolve (4.1). The resolve is
   the largest change because it needs a typeless path or the shader pass.
6. Everything else as it comes.

Not checked on this pass: no build, no run, no debugger attach, no live client. The two claims
that most want a live confirmation are 4.1 (is the client's depth `D32_FLOAT`?) and 8.4 (does
the relative route actually tear? — it is `bodyStage == 12` only, so it may have been retired
by reachability rather than by reasoning).
