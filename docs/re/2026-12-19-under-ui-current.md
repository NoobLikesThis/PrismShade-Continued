# Under-UI on Windows — consolidated current-state notes

Date: 2026-12-19. Tree: `new-engine` at `f1675b2`, plus one uncommitted edit in
`windows/overlay/MSOverlayRender.cpp` (line 1687, described in §8.4).
Everything here is read from the source at those revisions; nothing was run
live for this document. Where a claim is only inferred from code, it says so.

This file replaces the scattered under-UI notes in
`2026-12-12-under-ui-handoff.md` (historical), `2026-12-13-handoff-current-state.md`
(historical snapshot) and `2026-12-14-colour-depth-alignment.md` (colour/depth
pairing history, not under-UI). Those files remain as history.

> **Superseded (2026-12-20, `060cb4e`).** This is a snapshot at `f1675b2`, before the
> audit fixes. Current values differ: the scene handshake is `kUnderUiScene = 0x1FA8`
> (not `0x1F00`), `kSceneFxApi = 0x1E90` (not `0x1E80`), the heartbeat is stale after
> 500 ms, the client waits a few milliseconds (not 40+40 ms), done is always written after servicing
> a request, shared depth is `R32_TYPELESS` filled by `CopyResource` (a single-sample
> source is never resolved), the camera block is handed off before the scene service,
> and both rings have 8 slots. `docs/ARCHITECTURE-2026-12-19-new-engine.md` §3.6 is the
> current description.

---

## 1. The one-paragraph version

Under-UI is a mode where the PrismShade effect chain grades the client's **3D
scene** at the scene/UI boundary instead of grading the **finished composite**
just before Present. The client stub (already resident in the client because it
hooks the immediate context's OM slot 33) copies the scene colour and depth into
shared textures at that boundary, publishes their handles in the bridge page, and
asks the overlay's engine to grade them. The overlay opens the shared textures on
its own D3D11 device, runs the active preset, and signals completion. The stub
then copies the graded colour back into the client's scene render target, before
Roblox draws its UI. The overlay's own draw path stops running the chain and
frame generation for that frame and only draws the (already graded) client
composite plus the PrismShade menu.

The switch is the add-on preference `under_ui` (`PrismShade.ini`), off by
default. It reaches the client through the bridge page, and the overlay only
stops its own chain after the stub has acknowledged a successful round trip.

---

## 2. Why the split exists

From `2026-12-12-under-ui-handoff.md` §"Why under-UI needs new work" (still the
correct rationale):

- On macOS PrismShade owns the encoder and can place the chain between the scene
  pass and the UI pass.
- On Windows the supported route is the client stub's OM hook plus the overlay
  process. The OM hook is the only place the client's render thread is visible
  (`windows/stub/MSDepthStub.cpp`, `DxCacheOmRecord`).
- The scene/UI boundary is observable there: a bind with both a colour target and
  a depth view is the scene; the first following bind with `depth == nullptr` is
  where UI drawing starts (`underui_om`, `MSDepthStub.cpp:4977`).
- GPU work must not run inside Present (measured 118 → 22–28 fps in the
  historical handoff). All under-UI copies run on the OM path.

---

## 3. Architecture

### 3.1 Processes and modules

| Process | Module | Under-UI role |
| --- | --- | --- |
| Roblox client | `graphics_cache.dll` (the stub, `windows/stub/MSDepthStub.cpp`) | Detects the scene/UI boundary, resolves scene colour+depth into shared textures, requests grading, waits, copies graded colour back, writes ack |
| Overlay | `overlay.exe` / `eurotrucks2.exe` (`windows/overlay/MSWindowsOverlay.cpp`) | Owns the switch, opens shared textures, runs the engine scene pass, reports done/ready, skips its own chain when under-UI is effective |
| Overlay | `PrismShadeEngine.dll` (copy of `PrismShadeDxgiProxy`, `windows/proxy/MSProxyEffects.cpp` + `windows/engine/`) | Exposes `PrismShadeRenderScene`, `PrismShadeSceneReady`, `PrismShadeUnderUiEnabled`, `PrismShadeSetUnderUiActive`, `PrismShadeActivePresetPath`; hosts `MSEffectRuntime` |
| Overlay | `PrismShade.addon` (`windows/addon/`) | Persists the `Under UI` toggle in `PrismShade.ini` and exports `PrismShadeMenuUnderUiEnabled()` |
| Launcher / injector | `prismshade-injector.exe` + `MSManualMap.cpp` | Already maps the stub and patches OM slot 33 (`patchom`); under-UI adds no new hook |

Under-UI installs **no new hook and no new in-client module**. It rides the
existing `DxCacheOmRecord` slot-33 patch
(`MSDepthStub.cpp:5242-5251`). The `kSceneFxApi` block in the bridge layout is a
reservation for a future in-client `PrismShadeSceneFx.dll`; no such module
exists in this tree (only the layout comment, `MSBridgeLayout.h:149-153`).

### 3.2 Frame flow (under-UI effective)

```
client render thread (inside DxCacheOmRecord, slot 33)
  scene bind (colour + frame depth)
      -> underui_record_scene()            keep scene colour RTV + depth view
  first depthless bind after the scene
      -> underui_om()
           ready   = bridge[kUnderUiScene+7] != 0
           grade   = underui_grade()
               copy scene colour -> shared colour (keyed mutex, key 0)
               copy/resolve scene depth -> shared depth (plain shared)
               write handles + shape + format, request = ++bridge[kUnderUiScene+0]
               release colour key
               wait done (spin, 40 ms budget)     <-- blocks the client
               acquire colour key (40 ms)
               copy graded colour back into the scene RTV (deferred context)
               keep the colour key held for the next frame
           ack = 1 if a round trip succeeded (sticky)
  forward the client's original OM bind
      (UI then draws over the graded scene)

overlay process
  menu preference -> PrismShadeUnderUiEnabled()
  feed: write kUnderUi + heartbeat every 100 ms + params; read kUnderUiAck
  bridge worker reads kUnderUiScene request -> scene request queue/event
  render loop opens the shared colour/depth on the engine device
      AcquireSync(0, 50) -> PrismShadeRenderScene(colour, depth, frame)
      -> ReleaseSync(0) -> set_scene_done(frame) (only when techniques > 0)
  renderer: under-UI effective -> skip engine chain and frame generation
            still draw the client composite 1:1, then the menu
```

### 3.3 What "under-UI effective" means

`OverlayFeed::under_ui_active()` is
`underUi_ != 0 && underUiAck_ != 0` (`MSOverlayFeed.h:97-100`). The request is
the menu preference; the ack is the stub's `kUnderUiAck` word read back each
service tick (`MSOverlayFeed.cpp:472-480`). If the stub is old, absent or
failing, the ack stays 0 and the overlay keeps its over-UI chain
(`MSWindowsOverlay.cpp:1297-1314`).

---

## 4. Protocol

### 4.1 Bridge words

All offsets are in `windows/bridge/MSBridgeLayout.h`.

**Control block (overlay writes, stub reads):**

| Offset | Name | Line | Meaning |
| --- | --- | --- | --- |
| `0x1E58` | `kUnderUi` | 137 | `u64` switch: 0 off (default), 1 on |
| `0x1E60` | `kUnderUiAck` | 141 | `u64` written by the stub: 1 after a successful scene grade |
| `0x1E68` | `kUnderUiHeartbeat` | 144 | `u64` `GetTickCount64()` ms, written every 100 ms while on |
| `0x1E70` | `kUnderUiParams` | 148 | `5 x f32`: saturation, contrast, exposure, sharpness, vignette |

The stub treats the request as off when `kUnderUi == 0`, or when the heartbeat
is non-zero and older than 3000 ms (`underui_requested`, `MSDepthStub.cpp:4504-4515`).

`kUnderUiParams` is written by the overlay feed (`MSOverlayFeed.cpp:436-471`,
values from `read_under_ui_params`, `MSWindowsOverlay.cpp:689-731`) but **no
reader exists in this tree** (grep: only the writer and the layout). The
grading itself uses the overlay's normal engine preset, not these five floats.
Treat the block as reserved/dead until a consumer is added.

**Scene service block (`kUnderUiScene = 0x1F00`, 8 x u64):**

| Word | Direction | Meaning |
| --- | --- | --- |
| `[0]` request frame | stub → overlay | incremented by the stub per request |
| `[1]` done frame | overlay → stub | copied from `[0]` after the engine render |
| `[2]` colour handle | stub → overlay | NT handle of the shared colour texture (keyed mutex) |
| `[3]` depth handle | stub → overlay | NT handle of the shared depth texture (plain shared) |
| `[4]` width, `[5]` height | stub → overlay | shared colour dimensions |
| `[6]` colour format | stub → overlay | DXGI format of the shared colour |
| `[7]` ready | overlay → stub | 1 while the engine is loaded and under-UI is requested |

Layout comments: `MSBridgeLayout.h:158-166`; compile-time bound:
`:173-174`.

**Reserved-but-unused words:** `kSceneFxApi` (`0x1E80`), `kScenePresetPath`
(`0x20000`), `kSceneFxError` (`0x21000`) have no writer or reader in this tree.
The bridge allocation is 1 MiB (`kBridgeBytes`, `MSManualMap.cpp:60`), so the
large offsets fit; the static asserts only cover the first `0x2000` bytes.

### 4.2 Control handshake

1. Menu toggle writes `under_ui` and immediately saves `PrismShade.ini`
   (`MSMenu.cpp:2713-2727`; parse/serialize in `MSMenuPrefs.cpp:175-176`,
   `304-305`; changed-prefs check `:431`). Default is `false`
   (`MSMenuPrefs.h:85`).
2. Overlay resolves `PrismShadeUnderUiEnabled` from the engine module and calls
   it each pass (`MSWindowsOverlay.cpp:1206-1210`, `1284`). The engine forwards
   to the add-on export (`MSProxyEffects.cpp:484-494`, `566-568`;
   `MSMenu.cpp:5219-5222`).
3. The bridge worker writes `kUnderUi`, the heartbeat and params with a
   read/write `OpenProcess` handle, opened lazily and retried every 2 s on
   failure (`MSOverlayFeed.cpp:360-448`).
4. The stub reads them in `DxCacheOmRecord` and writes `kUnderUiAck`
   (`underui_set_ack`, `MSDepthStub.cpp:4494-4502`).
5. The overlay reads the ack back (`MSOverlayFeed.cpp:472-480`).
6. On switch-off or shutdown the overlay writes zero to `kUnderUi`, the
   heartbeat, and the scene done/ready words, then closes the handle
   (`MSOverlayFeed.cpp:930-955`). The stub releases every under-UI resource on
   the on→off transition (`MSDepthStub.cpp:4981-4988`, `underui_release_all`
   `:4486-4492`).

### 4.3 Scene round trip

Producer (stub, on the client render thread):

1. `underui_record_scene` keeps the scene colour RTV/texture and the frame
   depth view/texture (`MSDepthStub.cpp:4895-4975`). It requires ≥ 640x360,
   non-square, and a non-null depth of ≥ 640x360. The scene rect comes from the
   recorded viewport (`scene_viewport_rect`, `:2966-2994`), clamped to the target.
2. At the first depthless bind, `underui_grade` (`:4829-4893`):
   - requires `kUnderUiScene[7] != 0`;
   - creates (lazily) shared colour `MISC_SHARED_KEYEDMUTEX` + shared depth
     `MISC_SHARED` at scene size (`underui_ensure_shared`, `:4546-4681`);
   - acquires colour key 0 with **0 ms** timeout if not already held;
   - `ResolveSubresource` if multisampled or formats differ, else
     `CopyResource`, for colour; depth uses `resolve_msaa_depth` for MSAA,
     `CopyResource` when the format matches, else `ResolveSubresource`;
   - writes `[2..6]`, `request = [0] + 1` into `[0]`, `MemoryBarrier`,
     releases the key;
   - spins on `[1] == request` for up to **40 ms** (`underui_wait_done`,
     `:4755-4776`, `Sleep(0)`), then acquires the key with a **40 ms**
     timeout, copies the graded colour back, and leaves the key held.

Consumer (overlay, in the render loop):

1. The bridge worker polls the scene block (`service_under_ui`,
   `MSOverlayFeed.cpp:331-359`). Under-UI is requested, so the bridge loop waits
   **0.25 ms** between polls instead of 1/4/200 ms (`:532`, `:886`, `:903`,
   `:927`).
2. `OverlayFeed::scene_request()` returns the newest request
   (`MSOverlayFeed.cpp:959-964`).
3. The host opens the colour (keyed mutex) and depth (plain) shared textures on
   the engine device, once per handle (`MSWindowsOverlay.cpp:1323-1358`).
4. `AcquireSync(0, 50)` on the colour, `PrismShadeRenderScene` runs the chain,
   `ReleaseSync(0)` (`:1359-1370`). `set_scene_done(frame)` is called **only**
   when the engine reported `techniques_rendered > 0` (`:1366-1368`).
5. The overlay renderer draws the client composite without its chain and
   without frame generation (`MSOverlayRender.cpp:1356`, `1578`, `1593`,
   `1668`, `1687`, `1771`), then the menu (`1842-1853`).

### 4.4 Synchronisation objects

- Shared colour: `IDXGIKeyedMutex`, key 0. Stub holds it across frames after a
  successful copy-back; the overlay takes it for the render with a 50 ms
  timeout.
- Shared depth: `D3D11_RESOURCE_MISC_SHARED` (no mutex). The colour key is the
  only serialisation.
- Named event `Local\PrismShadeSceneDone-<pid>`: created by the overlay feed
  (`MSOverlayFeed.cpp:20-24`) and signalled when the done word is written
  (`:395`). In this tree **nothing waits on it**; the stub polls the done word
  with `Sleep(0)`. It is a leftover from the sibling branch (`5b43b01`, §7),
  where the intent was to cut the round-trip latency.
- `sceneRequestEvent_`: auto-reset event pulsed by the bridge worker when a new
  request lands (`MSOverlayFeed.cpp:357`); the render loop waits on it together
  with the bridge colour event and pacing timer (`MSWindowsOverlay.cpp:195-216`).

---

## 5. File map

| File | Under-UI content | Key lines |
| --- | --- | --- |
| `windows/bridge/MSBridgeLayout.h` | all bridge offsets: switch, ack, heartbeat, params, scene block, reserved scene-FX words | 133-174 |
| `windows/addon/MSMenuPrefs.h` | `Prefs::under_ui` (default false) | 82-85 |
| `windows/addon/MSMenuPrefs.cpp` | INI parse/serialize/compare | 175-176, 304-305, 431 |
| `windows/addon/MSMenu.cpp` | `Under UI` chip in the utility bar; immediate save; `PrismShadeMenuUnderUiEnabled` export | 2652-2728, 5219-5222 |
| `windows/addon/MSMenuShell.cpp` | switch-chip sizing/padding (shared with all chips) | 1033-1088 |
| `windows/overlay/MSOverlayFeed.h` | `UnderUiParams`, `SceneRequest`, switch/ack state, scene event, done/ready words | 59-118, 180-190 |
| `windows/overlay/MSOverlayFeed.cpp` | bridge writer/reader for the control words; scene request read; 0.25 ms polling; shutdown clear | 20-24, 331-484, 518-532, 886-927, 930-955, 959-964 |
| `windows/overlay/MSWindowsOverlay.cpp` | preset param reader; engine export binding; switch/ack loop; shared-texture open + scene render; waits | 193-216, 689-731, 1205-1233, 1268-1381, 2135-2142, 2147-2149 |
| `windows/overlay/MSOverlayRender.h` | `set_under_ui` / `under_ui_active`; `engine_device()`; scene-rect fields | 70-103, 140-141, 153 |
| `windows/overlay/MSOverlayRender.cpp` | under-UI draw branches: no depth binding, no chain, no frame generation, menu through engine present | 1356, 1578-1593, 1668, 1687, 1712-1737, 1771, 1842-1853 |
| `windows/proxy/MSProxyEffects.h` | declarations for scene render/under-UI query | 40, 47 |
| `windows/proxy/MSProxyEffects.cpp` | add-on getter; skip over-UI render when active; scene render; under-UI query; five exports | 26-40, 138-139, 420, 453, 460-494, 566-601 |
| `windows/stub/MSDepthStub.cpp` | the scene service: state, shared textures, views, copy, request/wait/copy-back, boundary detection, ack, release | 4349-5035, 5242-5251 |
| `windows/stub/MSUnderUiCopy.hlsl` | copy-back pixel shader (Load from graded colour into the scene RTV) | 1-25 |
| `windows/stub/MSUnderUiCopyBytes.h` | precompiled VS/PS byte arrays (generated by hand) | whole file |
| `windows/engine/MSEffectRuntime.cpp` | `techniques_rendered_last_frame = 0` before the early-out | 1460-1465 |
| `windows/engine/MSEffectRuntime.h` | `techniques_rendered_last_frame()` accessor | 196 |
| `windows/tests/MSMenuModelTests.cpp` | preference round trip, default off, old files off | 251-264 |

`MSEffectRuntime::has_enabled_techniques()` and the scene-ready bitfield exist
only on the sibling branch `5b43b01`; they are **not** in `f1675b2`.

---

## 6. Boundary detection and the display-format heuristic

`underui_om` (`MSDepthStub.cpp:4977-5035`) runs for every OM bind while the
switch is on:

- `is_frame_depth(depth, count, targets)` → record the scene and return
  (`:4995-4998`). The predicate is the existing one: ≥ 640x360, non-square, and
  the colour target's shape equals the depth's (`:3255-3271`).
- Only depthless binds can grade (`:4999`).
- Once per presented frame: `gUnderUiGradedPresent` is claimed with
  `InterlockedExchange` (`:5015`). This is the "atomic grade claim" that stops
  a second bind in the same present from grading twice; it was a plain
  assignment in `71dca84` and became an exchange in `f1675b2`.
- If fewer than two scene binds were seen this present, the depthless target
  must be a display-format RGBA8/BGRA8 (UNORM or SRGB) target, otherwise the
  bind is ignored (`:5002-5014`). This is a heuristic to avoid grading on an
  early intermediate pass; it is not a proof that the bind is the UI boundary.
- Ack is set to 1 only when a round trip graded at least one frame, and stays
  sticky until the switch turns off or the scene changes enough to reset state
  (`:5027-5034`). The comment at `:5030-5032` explains why: a single late frame
  must not make the picture alternate between graded and composited.

Known consequence: if the client's first depthless bind is a post-processing
pass before UI, the grade can land before later scene work, and later scene
writes can overwrite it. The `gUnderUiSceneCount < 2` display check is the only
mitigation. This is inferred from the code; no live trace was recorded for this
document.

---

## 7. History

| Commit | Date | What it did |
| --- | --- | --- |
| `71dca84` | 2026-12-19 20:31 UTC | First under-UI implementation: bridge words, add-on toggle and prefs, overlay switch/ack writer, scene service in the stub, copy shader, engine exports, overlay draw branches. 16 files, +1806/−50. |
| `5b43b01` | 2026-12-19 20:49 UTC | **Sibling branch** (`origin/new-engine`), not an ancestor of `f1675b2`. Moved the scene handshake into a dedicated `receive_scene` worker with a high-resolution 0.25 ms timer, added `has_enabled_techniques()` and a scene-ready bitfield (bit 0 ready, bit 1 depth-using), shortened the colour acquire to 8 ms, always wrote done after servicing a request, and moved the `techniques_rendered_last_frame` reset. |
| `f1675b2` | 2026-12-19 22:19 UTC | HEAD. Fixed double grading (`proxy_effects_present`/`render_to` skip `runtime->render` when under-UI is active), the stale technique count (reset moved before the early-out), flicker (atomic grade claim; done event set), and poll latency (bridge waits 0.25 ms under-UI; `wait_ms` accepts fractional milliseconds; `Present(0, DXGI_PRESENT_DO_NOT_WAIT)` on the interpolated presents). |
| uncommitted | — | `MSOverlayRender.cpp:1687`: `lastInterpolated_ = !underUi && ...` in the manual post-FX path. |

The two 2026-12-19 commits are siblings with overlapping hunks (both add the
`sceneDoneEvent_` creation), which is why the same lines appear in both diffs.
`git merge-base --is-ancestor 5b43b01 HEAD` fails.

---

## 8. Current status

### 8.1 Implemented and present

- Add-on toggle, persistence, default off, old INI files read as off
  (`MSMenuModelTests.cpp:251-264`).
- Bridge control block and handshake (switch, heartbeat, ack).
- Scene service: shared colour/depth creation, request/done, copy-back,
  keyed mutex, release on switch-off.
- Engine exports and scene render.
- Overlay draw path suppression of the chain and frame generation.
- Menu still draws under under-UI (through the engine present when available,
  directly otherwise).

### 8.2 Verified

Only what the commits and tests establish:

- `prismshade_menu_model` covers the preference round trip and defaults.
- The Windows build is expected to compile (the commits landed on a branch
  built with `tools/msdev.ps1`); no under-UI-specific automated test exists.
- No live under-UI session measurement is recorded in this repository for
  `f1675b2`. The commits claim fixes, not measured results.

### 8.3 Not verified / unknown

- Whether the grade actually lands under the UI on a live client (the boundary
  heuristic is the risk).
- Visual quality under the under-UI path (see §9).
- Frame rate and the cost of the synchronous round trip.
- MSAA scene targets, D24S8 depth, and non-RGBA8 colour targets (see §9).

### 8.4 The uncommitted edit

`MSOverlayRender.cpp:1687` (manual post-FX path):

```cpp
lastInterpolated_ = !underUi && frameGeneration_ && newColour && havePrevious;
```

Before the edit, under-UI still ran the interpolated present in the manual path,
which cross-faded two already-processed frames and presented an extra frame
under under-UI. The edit makes under-UI skip interpolation in that path too,
matching the non-manual path (`:1771`). It is a working-tree change only; it is
not in `f1675b2`.

---

## 9. Known issues and open risks

Each item is grounded in code or a named doc; severity is not claimed.

1. **Synchronous round trip blocks the client render thread.** `underui_wait_done`
   spins with `Sleep(0)` for up to 40 ms, then waits up to 40 ms for the key
   (`MSDepthStub.cpp:4755-4776`, `4883-4884`). The overlay side takes up to 50 ms
   (`MSWindowsOverlay.cpp:1360`). If the overlay is slow, the client stalls. The
   busy spin also burns CPU on the client's render thread.

2. **Under-UI quality is pre-upscale and in scene colour space.** The stub grades
   the scene target as the game produced it, before the game's UI/upscale/tonemap
   composite. With dynamic resolution the scene occupies a sub-rect
   (`kSceneViewport`, `MSBridgeLayout.h:112-117`); the shared colour is the full
   target and the effects see the full-target screen position, while only the
   rect is copied back (`MSDepthStub.cpp:4784-4805`). The engine's colour format
   settings are not switched from the runtime target format
   (`docs/ARCHITECTURE-2026-12-19-new-engine.md` §10), and the overlay engine
   defaults to 8-bit `B8G8R8A8_UNORM` with sRGB conversion for effect inputs
   (`BUFFER_COLOR_FORMAT = 87`). Effects that depend on the final
   display-referred image can therefore look different from the over-UI chain.

3. **Frame generation is effectively off under under-UI.** `lastInterpolated_`
   is gated by `!underUi` in both paths (`MSOverlayRender.cpp:1687` uncommitted,
   `:1771`). The manual path still runs an extra raw→postFx→final pass even
   though the chain is skipped (`:1668`, `:1727-1737`).

4. **Flicker was addressed but not live-verified.** Fixes: atomic grade claim
   (`MSDepthStub.cpp:5015`), sticky ack (`:5027-5034`), done event
   (`MSOverlayFeed.cpp:395`), and the `!underUi` interpolation gate. No live
   evidence is recorded.

5. **Done is only written when techniques rendered > 0.** `MSWindowsOverlay.cpp:1366-1368`.
   An empty preset or a failed chain leaves the stub waiting its full 40 ms.
   The sibling branch `5b43b01` changed this to always write done after
   servicing; `f1675b2` did not.

6. **Over-UI present pair / `DO_NOT_WAIT`.** The interpolated present uses
   `DXGI_PRESENT_DO_NOT_WAIT` (`MSOverlayRender.cpp:1724`, `:1782`), so it can be
   dropped when the queue is full; the real frame uses `Present(waitForRefresh,0)`
   (`:1743`, `:1859`). Two Presents per new frame in frame-generation mode; one
   under under-UI.

7. **Depth-format limits.** The shared depth is created with the scene depth
   format and an R32_FLOAT RTV; the retry to R32_FLOAT only happens when
   `resolves_to_r32()` (R32_TYPELESS / D32_FLOAT / R32_FLOAT,
   `MSDepthStub.cpp:873-883`, `4609-4646`). A D24S8 scene depth likely fails the
   RTV creation and silently disables under-UI (inferred from code). MSAA depth
   is resolved through `resolve_msaa_depth`.

8. **Heartbeat staleness edge.** `underui_requested` only checks the heartbeat
   when it is non-zero (`MSDepthStub.cpp:4508-4513`). If the overlay dies after
   writing the switch but before the first heartbeat, the stub keeps treating
   the request as fresh. The overlay writes the heartbeat immediately after the
   switch in the same pass (`MSOverlayFeed.cpp:409-448`), so the window is small.

9. **Ack is sticky while ready.** Once a round trip succeeds, a later failure
   does not clear the ack (`MSDepthStub.cpp:5027-5034`); only ready=0 or the
   switch going off does. That is deliberate for flicker, but it means the
   overlay can keep skipping its chain while the scene service is failing.

10. **Dead/reserved blocks.** `kUnderUiParams` has a writer and no reader;
    `kSceneFxApi`, `kScenePresetPath`, `kSceneFxError` have neither;
    `scenePresetPath_` is stored and never read (`MSOverlayFeed.h:108-111`,
    `190`); `sceneDoneEvent_` is created and signalled but not waited on.

11. **No in-client module or new hook.** By design, and a rule (see §11). The
    only client-side code is the existing mapped stub and its slot-33 patch.

12. **The architecture document is stale on ring size.** `docs/ARCHITECTURE-2026-12-19-new-engine.md`
    §3.4 still says 5 colour/depth slots; at `f1675b2` it is 8
    (`MSDepthStub.cpp:3324`, `3726-3727`, from `88f7902`). It also predates
    under-UI entirely (no under-UI section).

---

## 10. Testing and diagnostics

### 10.1 Build and test (Windows)

From `tools/msdev.ps1` (`windows verify` action) or the direct commands in
`docs/ARCHITECTURE-2026-12-19-new-engine.md` §8:

```powershell
./tools/msdev.ps1 windows verify
```

Equivalent direct commands (Visual Studio 18 2026 example):

```powershell
cmake -S windows -B out/windows-x64 -G "Visual Studio 18 2026" -A x64 -DBUILD_TESTING=ON
cmake --build out/windows-x64 --config Release --parallel
ctest --test-dir out/windows-x64 -C Release --output-on-failure
py -3 tools/verify_repository.py --root .
```

Under-UI-relevant tests: `prismshade_menu_model` (preference),
`prismshade_overlay_manual` (overlay raw/manual path; does not cover the stub
scene service), `proxy_effects_offscreen`, `prismshade_stub_self`,
`prismshade_color_ring`. There is **no** automated test for the under-UI scene
handshake.

### 10.2 Live checklist

1. Build/install a kit, launch Roblox and the overlay.
2. Open the menu, turn **Under UI** on.
3. In `<kit>\logs\overlay-*.log`, expect:
   - `ENGINE ... underui-bound=1`
   - `UNDERUI bridge under_ui=1`
   - `UNDERUI mode=on requested=1 ack=1` (off/on transitions are logged)
4. If you see `UNDERUI mode=off requested=1 ack=0`, the stub never acked:
   check the switch write (`UNDERUI bridge write unavailable/failed`), the
   heartbeat, the scene ready word, and the shared-texture creation.
5. Visual checks: UI must stay ungraded (crisp text, no vignette on UI), the
   scene must be graded, and there must be no alternating graded/composited
   frames.
6. Toggle off: the stub releases its resources and the overlay returns to the
   over-UI chain; `UNDERUI mode=off requested=0 ack=0`.

### 10.3 Pair/colour diagnostics (adjacent, still useful)

- `tools/diag/pair-align` (README `tools/diag/README.md`) checks the main
  colour/depth pair; under-UI uses a separate scene path, but the client colour
  imported for display is the same ring.
- Overlay log lines: `SYNC ... src=present pair=...`, `FRAME ... paired=...
  depth-sampled=...`, `IMPORT calls/ok/busy`, `CAPTURE ...`.
- Stub handoff file: `%TEMP%\prismshade-bridge-<pid>.txt` (three hex tokens:
  bridge base, size, swapchain).
- Engine/menu logs: `%TEMP%\prismshade-engine.txt`, `%TEMP%\prismshade-menu.log`.

---

## 11. Rules and crash lessons (do not relearn)

From `2026-12-12-under-ui-handoff.md` §"Rules learned the hard way",
`2026-12-13-handoff-current-state.md` §"Rules that cost the most time", and the
stub's own comments:

- No writes into a live swapchain vtable, no dxgi code patches, no MinHook on
  this client. All three killed it. MV's copied-table install
  (`attach_swapchain`) is the only one that survives.
- Never do GPU work inside Present. The Present hook forwards only; copies run
  on the OM export (`MSDepthStub.cpp:5318` comment).
- Copy depth once per frame, at the colour boundary; copying on every bind pairs
  the wrong frame.
- `patchom` must patch the OM slot before it scans for the swapchain.
- A keyed mutex must not be held across processes as a gate on the client's
  render thread; the 2026-12-14 doc measured 13–15 fps for that. Under-UI uses
  key 0 only around copies and the overlay render, not around the client's whole
  frame.
- A manually mapped image needs its `.pdata` registered (`RtlAddFunctionTable`)
  before any `__try` can unwind; otherwise an exception is a `c0000409` fastfail
  (`MSDepthStub.cpp:5278-5282`, `ensure_function_table` `:5283-5316`).
- Deferred-context copy-back must be executed with state restore
  (`ExecuteCommandList(list, TRUE)`, `MSDepthStub.cpp:4823`) so the client's
  immediate-context state is not clobbered inside its own OM bind.

---

## 12. Corrections to older documents

- `2026-12-12-under-ui-handoff.md` and `2026-12-13-handoff-current-state.md` are
  historical; they predate the under-UI implementation and describe the
  over-UI/colour-depth state.
- `2026-12-14-colour-depth-alignment.md` documents the colour/depth pairing
  ring, not the under-UI scene service; its pairing history is itself superseded
  by the 2026-12-19 rotating-wrapper pairing (`3fe34be`). It does not describe
  under-UI.
- `ARCHITECTURE-2026-12-19-new-engine.md`: ring size is now 8, not 5; it has no
  under-UI section (this document is that section). [2026-12-20: the architecture
  document was re-baselined at `060cb4e`; it now has an under-UI section (§3.6), so
  this note is history.]
- `MSBridgeLayout.h` comments are authoritative for offsets; this document
  mirrors them, it does not replace them.
