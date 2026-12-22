# PrismShade Windows new-engine architecture (2026-12-20, commit `060cb4e`)

Status: current for `new-engine` at `060cb4e` ("Keep raw depth for MXAO and Zeal_RimLight
under Real Distances", 2026-12-20). This describes the own-engine Direct3D 11 build:
PrismShade compiles and runs FX in its own runtime, with its own in-process menu host, and
does not host or require ReShade. The filename keeps the 2026-12-19 name; its content is
re-baselined at HEAD.

Historical material lives in the dated `docs/re/` files and in the older READMEs. The
current implementation is defined by the source paths cited below.

## 1. System map

| Component | Built from / delivered as | Owns |
| --- | --- | --- |
| Launcher (`PrismShade.exe`) | `launcher/` (Tauri 2 + React); single-EXE payload from `tools/build-spoofed.ps1` | Kit extraction, session setup, Roblox auto-boot, depth supervisor, offsets UI, preset/effect management |
| Controller (`injector.exe`) | `windows/controller/MSWindowsController.cpp` | Watches Roblox, reserves a session, starts the overlay automatically, control pipe, tray actions |
| Depth host (`prismshade-injector.exe`) | `windows/loaders/MSWindowsInjector.cpp` + `MSManualMap.cpp` | Maps the client stub (`mapdisguised`), seeds/patches hooks (`patchom`), offsets dump (`dump`) |
| Client stub (`graphics_cache.dll`, copied as `PrismShadeDepthStub.dll`) | `windows/stub/MSDepthStub.cpp` target `PrismShadeDepthStub` in `windows/CMakeLists.txt` | Hooks the client's immediate context and Present tables; publishes client colour and paired depth into shared rings through the bridge page; records scene viewport |
| Overlay (`overlay.exe`; spoofed build `eurotrucks2.exe`) | `windows/overlay/MSWindowsOverlay.cpp` + `MSOverlayRender.cpp` + `MSOverlayFeed.cpp` | Imports the client colour/depth pair, raw pass / frame generation, window capture fallback, overlay window and input, hosting the engine module |
| Engine module (`PrismShadeEngine.dll`) | Copy of the `PrismShadeDxgiProxy` target (`windows/proxy/MSProxyEffects.cpp`, `MSDxgiProxy.cpp`, `../engine/`) | `MSEffectRuntime`, host exports (`PrismShadeInitEngine`, `PrismShadeDrawFrame`, `PrismShadeDrawFrameTo`, `PrismShadeDrawMenu`, `PrismShadeUsesDepth`) |
| Own FX engine (`prismfx` static library) | `windows/engine/` | `.fx` preprocess/parse/reflect, DXBC compile via D3DCompile, device resources, presets, pass execution |
| Menu add-on (`PrismShade.addon`) | `windows/addon/` | ImGui menu drawn into the overlay back buffer; `windows/addon/MSCompat.cpp` implements the small `prism::` API surface the ported menu uses over `MSEffectRuntime` |
| Bridge page + rings | `windows/bridge/MSBridgeLayout.h`, `windows/stub/MSDepthStub.cpp` | One 1 MiB shared-memory control block in the client: identity and bisect words, 8 colour slots + 8 depth slots, under-UI switch/ack/heartbeat/params, scene-FX API, camera block, under-UI scene handshake, pass ring, diagnostics |

The old `PrismShadeRuntime.dll` / `MSDepthCapture.cpp` / pipe publisher and the
`windows/external/` external-depth/raster route remain in the tree and in some kits, but
are not the supported launcher path described here.

## 2. Kit extraction and launcher flow

`launcher/src-tauri/src/payload.rs`:

- The kit is a ZIP inside the launcher image read from the `.pskit` PE section
  (`payload_bytes`, `section_payload`), optionally wrapped in the `PSA1` AES-256-GCM
  container with the build's compiled-in key (`open_container`).
- `kit()` extracts to `%LOCALAPPDATA%\PrismShade\kit` (`target_folder`), checks required
  files (`injector.exe`, overlay, `PrismShade.addon`, `PrismShadeEngine.dll`, `dxgi.dll`),
  writes a `.payload` identity marker, and retries/heals when required files are missing.
- Presets live outside the disposable kit in `%LOCALAPPDATA%\PrismShade\presets`
  (`preset_store`); user effects live in `%LOCALAPPDATA%\PrismShade\user-effects`
  (`adopt_user_effects`). Generated files (`PrismShadeEngine.ini`, `PrismShadeEngine2.ini`,
  `Session.ini`) are never restored from the store.
- `configure_engine_config()` points `IntermediateCachePath` at
  `%LOCALAPPDATA%\PrismShade\prismshade-cache`, forces single unquoted
  `EffectSearchPaths=.\prismshade-shaders\Shaders\**` and
  `TextureSearchPaths=.\prismshade-shaders\Textures\**`, and sets
  `SkipLoadingDisabledEffects=1`. `configure_preset_path()` chooses a usable stored preset or
  falls back to `PrismShadePreset.ini`.
- On launcher exit `discard()` keeps presets and removes the unpacked kit; `PrismShade.exe
  --extract-kit <folder>` extracts and then calls `adopt_pending()` for upgrades.

`launcher/src-tauri/src/lib.rs`:

- `start_session()` ends any foreign overlay/controller/injector by image name, clears stale
  overlays not belonging to this kit, optionally boots Roblox through a detected bootstrapper
  or client (`roblox::launch`), writes `Session.ini` (`outputHeight`, `frameGeneration`,
  `captureFps`, `accent`, `snow`), and starts the depth supervisor with `depth::start()`.
  The same supervisor also starts in the app `setup` hook.
- It starts `injector.exe` with `PRISMSHADE_CLOSE_ROBLOX=1|0` (`control::start_watcher`) if
  not already running, and opens the overlay (`control::open_overlay`) with
  `PRISMSHADE_OUTPUT`, `PRISMSHADE_FRAMEGEN`, and `PRISMSHADE_RECORD_FPS` when the
  controller has not already auto-started the renderer.
- `control::open_overlay()` runs the kit's overlay executable (`overlay.exe`, or
  `eurotrucks2.exe` in the spoofed/NVIDIA-named kit) from the kit folder.

`launcher/src-tauri/src/depth.rs` (the arm sequence):

- Consts: `HOST = prismshade-injector.exe`, `STUB = graphics_cache.dll`, `DISGUISE =
  C:\Windows\System32\d3d9.dll`.
- Polls for `RobloxPlayerBeta.exe`/`RobloxPlayerBeta`; once per client (`ARMED`) it runs:
  1. `prismshade-injector.exe mapdisguised <pid> <kit>\graphics_cache.dll C:\Windows\System32\d3d9.dll`
     with `PRISMSHADE_BRINGUP=1`, then sleeps 2 s;
  2. `prismshade-injector.exe patchom <pid> <kit>\graphics_cache.dll 33` with
     `PRISMSHADE_BRINGUP=1`; on failure sleeps 3 s and retries the patch once (never a second
     map).
- Logs go to `<kit>\logs\depth-supervisor.log` and `depth-<pid>.log`; failures also write
  `logs\depth.txt`. `bridge_is_live(pid)` checks `%TEMP%\prismshade-bridge-<pid>.txt` is
  newer than the client's start time. The arm is one-shot per client; a graphics-level change
  means restarting Roblox.

The controller (`windows/controller/MSWindowsController.cpp`) watches processes, reserves the
target, calls `prepare_window_capture()` on the default route (no runtime loading), and
automatically launches the overlay once. `--hook-capture` keeps the old loader/manual-map
path for clients that accept it; `--observe` is the capture-free baseline. The controller
calls `startup(false)` at startup: the current build does **not** register login startup and
removes a legacy `PrismShadeWindows` Run entry.

## 3. Client stub, bridge page and hooks

### 3.1 Delivery

`windows/loaders/MSManualMap.cpp`:

- `manual_map_disguised()` (`:6614`) creates an image section from the system host DLL
  (`d3d9.dll`), maps it into the client as `SEC_IMAGE`, lays out and relocates the stub image
  over it while keeping the host's PE headers, resolves its imports, restores section
  protections, and returns the base. The stub therefore appears as a `d3d9.dll`-backed view
  whose code is the stub.
- `mapdisguised` writes the stub base to `%TEMP%\prismshade-section-<pid>.txt`, and with
  `PRISMSHADE_BRINGUP=1` calls `manual_map_bringup_section()` (`:6366`). That function waits
  (up to 60 x 500 ms) for a swapchain, allocates the bridge page and argument page in the
  client, starts the stub's exported `DxCacheStartThread` with `bodyStage = 25` (minimal OM
  record route), and writes `%TEMP%\prismshade-bridge-<pid>.txt` containing three hex tokens:
  `bridgeBase bridgeSize swapchainObject`. `:6412-6499`
- `patchom` (`manual_map_patch_om`, `:7068`) reads the stub image layout, resolves exports
  `DxCacheOmRecord`, `gHostSeed`, `DxCachePresentHook`, `DxCacheRsSetViewports`, writes the
  six-word `HostSeed` (`bridgeBase`, `bridgeSize`, `originalOm`, `swapchain`,
  `originalPresent`, `originalRsSetViewports`, `windows/stub/MSDepthStub.cpp:2869-2877`),
  scans the client's live immediate-context table by anchoring on `ClearDepthStencilView`
  (slot 53) and patches slot 33 (`OMSetRenderTargets`) and slot 34
  (`OMSetRenderTargetsAndUnorderedAccessViews`) with
  `DxCacheOmRecord`, slot 44 (`RSSetViewports`) with `DxCacheRsSetViewports`, and the
  client's `IDXGISwapChain` Present tables (slot 8) with `DxCachePresentHook` once the
  swapchain is validated/reused from the handoff file. On restore it puts tables and slots
  back. `patchom` returns success only when the chain was resolved. The stub's slot constants are `kOMSetSlot = 33`, `kOMSetUAVSlot = 34`, `kClearDepthSlot = 53`, each with a `static_assert` anchored on slot 53; `kTableSlots = 160` bounds the context table.
- The host-side bridge page is read by the overlay and diagnostics through the handoff file;
  the overlay re-reads that file every 5 s (`windows/overlay/MSOverlayFeed.cpp:301-320`).

### 3.2 Stub entry points and what they do

`windows/stub/MSDepthStub.cpp` exports:

- `DxCacheOmRecord` (`:4306`): on the client render thread for every
  `OMSetRenderTargetsAndUnorderedAccessViews` call. It forwards to the saved original, records
  the bound DSV/candidate table, and at most once per presented frame attempts one
  colour/depth pair. Before the first Present it can copy depth alone (slot 0) and publish the
  GPU handoff. It sets `gPresentColourLive` on the first successful pair; after that the OM
  composite colour fallback stands down and only maintains a ring rebuild requested through
  `kColourWant`.
- `DxCachePresentHook` (`:4820`): forwards only; performs no GPU work in Present. The actual
  captured Present body is `hook_present_colour` (`:4851`) installed as the swapchain's
  copied-table Present slot when `attach_swapchain` runs from `DxCacheOmRecord`. It records
  the swapchain pointer, increments `gPresentedCount`, records the pre-flip back-buffer index
  and buffer texture (`gPresentedTexture`), rotates the prior texture into
  `gPreviousPresentedTexture`, and sets `gPresentBufferReused` when two consecutive Presents
  return the same texture pointer (a rotating single-wrapper flip-discard swapchain).
- `DxCacheRsSetViewports` (`:2966`): records the first viewport against the DSV currently
  bound (`gOmRecordDsv`) in an 8-entry table; the pair publishes the scene viewport rectangle
  for that DSV as `kSceneViewport` (`:2928-2961`, `:4475`). It forwards to the original
  `RSSetViewports`. The stub's depth copy contains scene-rect crop code, but in this commit
  `gSceneLeft/Top/Right/Bottom` are never assigned (only declared at `:3326-3329`), so the
  copy copies the full target and the overlay does the sub-rect remap from the published
  rect.
- `DxCacheStartThread`/`DxCacheBegin`/`DxCacheEnd`/`MsDxProbeAttach`/`MsDxProbeSampleOnce`
  (`:5585-5670`) are the probe/self-test/legacy bring-up exports. `DxCacheStartThread`
  creates the stub's private threadpool for `run_init`; `bodyStage 25` routes
  `attach_context` to `install_om_record` and returns without the older sampling/Dr1 paths.

### 3.3 Bridge page layout

`windows/bridge/MSBridgeLayout.h` is the single offset map. Important words:

| Offset | Name | Meaning |
| --- | --- | --- |
| `0x16D0` | `kGpuHandle` | Paired depth ring shared handle; `+8` `kGpuWidth`, `+0x10` `kGpuHeight`, `+0x18` `kGpuFrame` |
| `0x1DC0` | `kColourHandle` | Colour ring shared handle; `+8` width, `+0x10` height, `+0x18` frame, `+0x20` format |
| `0x1DE8` | `kColourSeen` | Packed seen width/height/format/samples |
| `0x1DF0` | `kColourStage` | Last colour-copy stage code |
| `0x1DF8` | `kColourDepthFrame` | Depth frame counter at the colour copy |
| `0x1E00` | `kColourSync` | 2 x u64: published depth count, colour copy count |
| `0x1E10` | `kSceneViewport` | 4 x u64: left, top, right, bottom |
| `0x1E30` | `kColourSource` | 1 = composite fallback, 2 = presented frame |
| `0x1E38` | `kColourWant` | Ring shape request written from Present; serviced on the OM path |
| `0x1E40` | `kColourDepthHandle` | Depth ring handle paired with the published colour slot |
| `0x1E48` | `kPairDebug` | Last pair choice (0 previous, 1 presented, 2 delayed) and depth-view change count |
| `0x308`..`0x328` | `kBisect*` | Bring-up bisect switches: `kBisectNoTrampoline` 0x308, `kBisectInlineOm` 0x310, `kBisectParkBeforeWrite` 0x318, `kBisectEarlyStop` 0x320, `kBisectDecodePark` 0x328 |
| `0x370` | `kBridgeIdentity` | u64 page identity: magic `PSRB` low, layout version 1 high; zero is a legacy page and accepted |
| `0x1E58` | `kUnderUi` | Under-UI switch: 0 off, 1 the stub grades the 3D scene before UI |
| `0x1E60` | `kUnderUiAck` | Stub scene-grade ack (0/1) |
| `0x1E68` | `kUnderUiHeartbeat` | Overlay heartbeat in `GetTickCount64` ms; the stub stops grading when it goes stale |
| `0x1E70` | `kUnderUiParams` | 5 x f32 look: saturation, contrast, exposure, sharpness, vignette |
| `0x1E90` | `kSceneFxApi` | 16 x u64 scene-FX module API: magic, set_device, grade, release, shutdown, uses_depth, ready, status, reserved |
| `0x1F40` | `kCamera` | 17 x f32 measured camera: worldToView 3x4, projectionX/Y, near, vertical FOV, aspect; then `kCameraValid` 0x1F88, `kCameraTick` 0x1F90, `kCameraSequence` 0x1F98, `kCameraWanted` 0x1FA0 |
| `0x1FA8` | `kUnderUiScene` | 8 x u64 scene service: request frame, done frame, colour handle, depth handle, width, height, colour format, ready |
| `0x20000` | `kScenePresetPath` | wchar_t[520] preset path for the scene module |
| `0x21000` | `kSceneFxError` | char[512] scene module error text |

The page itself is 1 MiB (`kBridgeBytes` in `windows/loaders/MSManualMap.cpp`). Every block
in the table lives in the first 0x2000 bytes except the scene preset path and error text at
0x20000/0x21000; the pass ring is further out at 0x8000. Overlaps are compile-time
`static_assert`s in the header, not comments.

Other blocks (`kFaultRecord`, factory counters, DSV table, depth thumbnail/probe, pass ring)
remain diagnostics. `kPassRingOffset = 0x8000` (`windows/transport/MSBridgeRing.h`) stores
OM/clear call order; the overlay drains it to `%TEMP%\prismshade-pass-order-<pid>.log` when
the flag file exists.

Bridge handoff frame ids use the client Present count (`present_colour_count()`), not a
per-call counter, so colour and depth records carry the same frame number. The writer stores
the depth frame id before the handle/colour block, and the overlay validates the pair by
double-reading the colour identity words, the paired depth handle, the GPU handoff block and
the colour frame id; mismatches are dropped rather than delivered
(`windows/overlay/MSOverlayFeed.cpp:333-479`).

### 3.4 Shared rings and colour/depth pairing

Both rings have 8 slots, asserted equal at compile time (`kColourSlots == kGpuDepthSlots`).

- **Colour ring** (`gColourShared[8]`, `D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX`): created by
  the stub's OM path from the presented/composited target descriptor. Format passed to the
  overlay comes from the source target (`B8G8R8A8_UNORM`, `R8G8B8A8_UNORM`,
  `R10G10B10A2_UNORM` accepted in `colour_format_shareable`, `MSDepthStub.cpp:3747-3754`).
  Producer and consumer use key `0` acquire/release with zero timeout on the producer
  (plain lock, never a cross-process key handoff) and a bounded 6 ms acquire in the overlay.
- **Depth ring** (`gGpuShared[8]`, `D3D11_RESOURCE_MISC_SHARED`, plain shared): created from
  the depth DSV's texture descriptor with `SampleDesc.Count = 1`, target width/height, and
  `MISC_SHARED`. Copies are full-resource `CopyResource` for single-sample depth. Multisampled
  depth is resolved by a pixel-shader pass (`resolve_msaa_depth`, `:3411-3480`) into an R32
  render target on the shared slot using a deferred command list; `ResolveSubresource` on
  depth is not used because it does not resolve depth on D3D11.

Pairing paths in `copy_presented_colour` (`windows/stub/MSDepthStub.cpp:4582-4818`):

1. **Non-reused (distinct back-buffer flip chain) or legacy clients:** the stub compares the
   current bound depth resource with the last paired one (`depthChanged`). Same resource:
   copy the just-presented texture. Different resource (alternating depth views): copy
   `gPreviousPresentedTexture`. It locks a free colour slot first, copies depth into the
   same-index depth slot, copies colour only if depth succeeded, releases key `0`, advances
   the slot, and publishes both handles and the same frame id. Any failure is fail-closed
   (key released, slot not advanced, nothing published).
2. **Rotating single back-buffer wrapper (current 0.751 flip-discard client):** consecutive
   Presents return the same texture pointer, so the texture recorded at Present holds the
   previous frame's colour after the flip while the OM-bound depth already holds the new frame.
   Added in `3fe34be`: each pairing attempt copies the newest depth into
   `gDelayedNextSlot`, parks it in `gDelayedPending`, and publishes the *previous* pair's
   parked depth slot (`pendingBefore`) with this colour slot. The partner is accepted only if
   `epoch == gGpuRingEpoch` (depth ring not rebuilt), `present == partner.present + 1`
   (consecutive presented frame), `slot != newDepthSlot`, and the partner's dimensions match
   the current depth and colour ring. Otherwise it logs stage `16` and publishes nothing;
   the newly copied depth is still parked for the next pair. `gPairDebugChoice = 2`, logged
   by the overlay as `pair=delayed`. `gGpuRingEpoch` is bumped and `gDelayedPending`
   invalidated whenever the depth ring is rebuilt.
3. **Before the first Present pair:** `DxCacheOmRecord` copies depth into slot 0 when no
   Present has happened yet and publishes the depth handoff only. Colour stays absent until
   the first successful pair (or the composite fallback before Present hooks are live).

`publish_gpu_handoff` writes the depth frame id, then `kColourDepthHandle`, then the handle;
`publish_colour_handoff` writes the colour handle/shape/frame/format and `out[7] =
gGpuFrames`. Depth is published before colour, and the overlay rejects any pair whose depth
block and colour block do not agree.

### 3.5 Overlay feed and diagnostics

`windows/overlay/MSOverlayFeed.cpp` runs three workers:

- `receive_bridge()` polls the bridge page through `ReadProcessMemory` on the injected client
  (using a high-resolution waitable timer). It reads colour identity words, optional
  seen/stage/result words, GPU handoff words, paired depth handle, and scene viewport with
  double-reads; stable frames enter a 4-deep queue (`take_bridge_color`) and pulse
  `bridgeColorEvent_`. A frame older than 1000 ms is not delivered (`color_fresh(...,1000)`).
  Logs include `COLOUR stage=`, `COLOUR bridge handle=`, `ALIGN colour-frame=...`,
  `SYNC depth=... colour=... depth-rate=... seen=... lag-binds=... vp=WxH+X+Y src=... pair=... changes=...`,
  and `COLOUR SOURCE present|composite`.
- `receive_color()` / `receive_depth()` still implement the old named-pipe metadata and depth
  byte paths, and `receive_bridge()` retains the 32x18 thumbnail and legacy `SharedDepth`
  header fallback. They remain for the capture/legacy path; the supported client-colour path
  uses the paired shared handles (colour slot + `kColourDepthHandle`).
- The overlay host (`windows/overlay/MSWindowsOverlay.cpp:1064-1116`) prefers bridge colour:
  `feed.bridge_color()` -> `take_bridge_color()`; once client colour is live, window capture is
  released/paused. Window capture starts only when client colour has been absent for >3 s
  after start-up (`:1076-1085`, grace period 8 s in capture start at `:1291-1296`), or when
  the session flags request it. `PRISMSHADE_ALLOW_WGC=0` disables the capture fallback.

### 3.6 Under-UI scene service

The stub grades the client's final pre-UI composite - after Roblox's own post chain
(bloom, tonemap, anti-aliasing) has drawn into the display-format target and before the
UI pass - instead of the overlay grading the finished frame. The scene bind records the
frame depth; the depthless full-size display-format bind after the scene pass becomes
the candidate composite, and the first `PSSetShader` after it belongs to the composite
pass while the second is the first UI shader, where the finished composite is graded
before any UI draw. `patchom` therefore also patches context slot 9 (`PSSetShader`)
with `DxCachePsHook` through the same live-table write as slot 44. The handshake lives
in the bridge page:

- The overlay writes `kUnderUi`, its heartbeat (`kUnderUiHeartbeat`, `GetTickCount64` ms),
  the five look floats (`kUnderUiParams`) and `kCameraWanted`; the stub writes
  `kUnderUiAck`.
- The stub treats a heartbeat older than 500 ms as dead and a zero beat as never live. The
  overlay trusts the ack only while its scene is ready and its heartbeat is current. The ack
  is sticky: a round-trip timeout keeps it and the stub copies the last graded pre-UI
  composite for that frame (the UI pass still draws on top, so a missed round trip cannot
  flash a raw frame), and only structural failures - ready=0 or a shared/view
  rebuild - clear it, so a slow chain cannot flap the overlay between under-UI and over-UI
  grading.
- The scene handshake is 8 words at `kUnderUiScene`: request frame, done frame, shared
  colour handle, shared depth handle, width, height, colour format, ready. The done word is
  always written after servicing a request, including a failed one, so the client never
  waits on a done that cannot come.
- Under-UI grading is asynchronous: the client publishes one frame (pre-UI composite +
  scene depth) into the keyed shared surface and never waits for the chain.  On the
  next present it collects the finished result when the done word advances, publishes
  again if the slot is free, and copies the cached graded composite under the UI pass.
  The client render thread therefore never blocks on the overlay; a slow overlay simply
  repeats the last graded composite and the ack only comes up after the first collected
  grade.  The bridge worker still polls the request every 0.5 ms.
- Frame generation runs in under-UI too: the manual post-FX path keeps the raw client
  composite in its post-FX target (the engine chain is skipped) and cross-fades the two
  client frames before presenting, with the menu drawn on top.
- The under-UI scene colour is the display-format pre-UI composite, so the engine's
  scene colour lift (`set_scene_colour_linear`) is only enabled for a linear
  `R10G10B10A2_UNORM` target; display-format targets run display-referred like over-UI.
- Shared depth is created as `R32_TYPELESS` (render target + SRV) and filled with
  `CopyResource` from the typed depth. A single-sample source is never resolved:
  `ResolveSubresource` on it is invalid and silently produced nothing.
- The camera block is handed to the engine before the scene service runs, not after, so a
  graded scene uses the camera of its own frame.
- `PrismShadeSceneReady(int width, int height)` takes the scene size and validates it;
  `PrismShadeRenderScene` grades the shared colour/depth pair.

## 4. Overlay render path

`windows/overlay/MSOverlayRender.cpp` + `MSWindowsOverlay.cpp`:

- `initialize()` chooses the adapter by LUID (or the non-software adapter with the most
  dedicated memory when none is given), creates D3D11 device/context, sets maximum frame
  latency 2, and creates an HWND-backed `B8G8R8A8_UNORM` two-buffer bitblt swapchain
  (`DXGI_SWAP_EFFECT_DISCARD`, `AlphaMode = IGNORE`) — the HWND is needed for the menu input
  subclass. It compiles the raw-pass shaders (scene sample, optional sharpen/box scale,
  depth write via `SV_Depth`, frame-generation cross-fade, colour-only final pass).
- `resize()` keeps the swapchain at the game window's size. `renderHeight`
  (`PRISMSHADE_OUTPUT`, from launcher `output_scale`) only toggles `sharpenOutput_`; the
  5-tap unsharp is applied in the final/raw pass at native size rather than rendering
  supersampled. Downscale uses a 4-tap box; the two branches are mutually exclusive.
  `PRISMSHADE_UI_SCALE` is derived from `present_size` and normally cleared.
- `import_color()` (`:467`) marks `clientColour_`, opens the shared colour slot on the
  overlay device, validates its descriptor and `MISC_SHARED_KEYEDMUTEX`, acquires key `0`
  with a 6 ms timeout, opens `pairedDepthHandle` once per slot (`R32_FLOAT` SRV for
  `R32_TYPELESS`/`D32_FLOAT`), and stores the scene rect. The colour key is held until the
  draw releases it; stale/invalid imports release the key and clear cached views. If
  `pairedDepthHandle == 0`, paired depth pointers are cleared.
- `draw()`:
  - With no colour yet, a 1x1 black view keeps presenting for the menu.
  - With client colour and no paired depth, `outputDepth_` is cleared to far plane `1.0` so
    an old frame's depth is never paired with new colour (`:1410-1418`). The client-colour
    path never falls back to live `sharedDepthSrv_`.
  - `outputDepth_` is an `R32_TYPELESS` texture with a `D32_FLOAT` DSV and `R32_FLOAT` SRV,
    same size as the swapchain. The raw fullscreen pass writes `SV_Depth` into it while
    sampling the paired depth (`depthRectUV_` remaps a full-target depth if needed; if the
    paired depth shape already equals the scene rect, UVs are full-size). At 1:1 full rect,
    `pointScene` + `fullDepthPoint` use direct point loads of both colour and depth.
  - **Own-engine single-pass path (frame generation off):** draw the raw client/capture
    frame + depth into the swapchain, release the client colour key, then call
    `PrismShadeDrawFrame(swap, device, context, depth, frame)` (`:1834-1843`). The engine
    module renders the chain into the swapchain back buffer and then draws the menu
    (`proxy_effects_present`, `windows/proxy/MSProxyEffects.cpp:387-460`). The overlay then
    calls `swap_->Present`.
  - **Manual post-FX frame-generation path:** selected when `frameGeneration_` is true,
    `drawFrameTo_` (`PrismShadeDrawFrameTo`) is available, and
    `ensure_postfx_targets()` succeeds (`:1658`). `postFxTexture_[2]` are typeless
    BGRA/RGBA 8-bit render-target/SRV pairs at the swapchain size. For a new client colour
    frame the overlay draws the raw scene + paired depth into `postFxTarget_[current]`, writes
    `outputDepth_`, releases the client colour key, calls
    `PrismShadeDrawFrameTo(postFxTexture_[current], engineDepthReady ? outputDepth_ : nullptr,
    frame)`, and lets the engine run the chain in place into that texture. It then presents
    an interpolated frame (`prepare_final(0.5, true)`: cross-fade of `postFxView_[latest]`
    and `postFxView_[previous]`, depth disabled), draws the menu, calls `Present`, then
    presents the real processed frame (`prepare_final(0.0, false)`), draws the menu, calls
    `Present`, and swaps `postFxCurrent_`. Duplicate/idle menu draws reuse the latest
    processed target without invoking the chain (`:1662-1694`). Each processed client frame
    is therefore paired with its own depth in the chain; only the already-processed frames
    are cross-faded. The non-manual path explicitly skips interpolation when an engine frame
    entry is attached (`:1768`), so the manual path is the only active frame-generation path
    with the own engine.
  - When no engine module is attached and frame generation is enabled, the non-manual raw
    path cross-fades `previousColor_` (0.5) before the real frame; `interpolation_safe()` is
    only consulted on the non-client-colour capture path.
- Overlay window/input: layered opaque, click-through (`WS_EX_TRANSPARENT | WS_EX_NOACTIVATE`
  toggled by input state), owned by the target window, follows client bounds, hides on
  focus loss/minimize/stale data, ignores cloaked/hidden foreground windows, and restores
  editing state. Menu/overlay communication uses registered message `PrismShade.Overlay`
  (`windows/platform/MSWindowsHost.h.in`): input chord, input on/off, frame pacing,
  counters pointer, menu heartbeat, driver depth exposure, depth status, recording.
- Frame pacing (`windows/overlay/MSFramePacer.h`): Display (refresh rate), Match Game, or
  limited rate; waits on `bridgeColorEvent_` for client colour or capture frame events.

## 5. Own Direct3D 11 FX engine

`windows/engine/` (standalone CMake project plus linked into the proxy/engine module):

- **Front end:** `MSEffectCompiler.cpp` uses vendored `third_party/reshadefx/` for
  preprocessing, parsing, reflection and DXBC code generation (`effect_codegen_hlsl.cpp`,
  `effect_codegen_dxbc.cpp`), with D3DCompile (shader model 5.0). `MSEffectIni.cpp` reads
  and writes `PrismShadeEngine.ini` and PrismShade preset syntax (`Techniques=Name@File.fx`,
  `TechniqueSorting=...`, per-effect uniform sections). `MSImage.cpp` decodes texture sources
  to RGBA8 via `stb_image`.
- **Runtime:** `MSEffectRuntime::initialize`, `load_settings_ini`, `load_effects`, `render`
  (`MSEffectRuntime.cpp:1344`, `ensure_frame_targets` `:2014`, `render_pass` `:2306`).
  Settings come from `[GENERAL] EffectSearchPaths`, `TextureSearchPaths`, `PresetPath`,
  `PreprocessorDefinitions`, `PerformanceMode`, `SkipLoadingDisabledEffects`; relative paths
  resolve against the ini folder and trailing `**`/`*` path components are stripped
  (`:987-1026`). Effect files are scanned recursively and de-duplicated by lowercased
  filename. `SkipLoadingDisabledEffects=1` limits compile to preset-named effects; the menu's
  explicit load control sets it to 0 via config and requests a reload.
- **Frame colour/depth semantics:** `render(color, depth, time, delta, frame)` captures the
  context state (`capture_state` `:792`, `restore_state` `:879`), unbinds the pipeline,
  copies the presented colour once into `color_copy` (resolve if multisampled) and binds it
  through UNORM or sRGB SRVs as the effect's `COLOR`/`BACKBUFFER` semantic. When a pass wrote
  the back buffer, `backbuffer_dirty` triggers a fresh copy before the next pass (`:2311`).
  For `R32_TYPELESS`/`D32_FLOAT` depth the runtime creates an `R32_FLOAT` SRV directly on
  the supplied texture without copying (`:2155-2178`); other single-sample depth formats are
  copied to a typeless staging texture with the matching depth SRV format; multisampled depth
  is not copied (effects see the last non-multisampled source). D24S8 stencil is allocated on
  demand when any pass uses stencil. Passes use declared targets/viewports, per-target blend
  state (all eight entries), depth/stencil state per technique (stencil cleared once per
  stencil-using technique), samplers, constant buffers, compute dispatch/storage UAVs, and
  `GenerateMips` when requested. Special uniforms (`frametime`, `framecount`, `timer`,
  `random`, `pingpong`, `date`, `overlay_open`, `overlay_active`, `overlay_hovered`,
  `screenshot`, `bufready_depth`) update each frame; `key`, `mousepoint`, `mousedelta`,
  `mousebutton`, `mousewheel` remain preset-driven until the host supplies input.
- **Steady effects, Real Distances and measured camera (`MSSteady.cpp`,
  `MSEffectRuntime.cpp`):** Steady reprojects the previous frame with the measured camera.
  It releases scene references before a resize, restores blend, rasterizer, every MRT slot
  and the scissor rect after its draws, reconstructs view z as `-view_distance`, and its
  encoded-depth LRU never evicts the serial the current frame is still using. A measured
  FOV expires after 500 ms without a fresh camera, so a lost camera stops patching FOV
  instead of freezing it. Real Distances converts depth to metric distance; MXAO and
  Zeal_RimLight keep raw depth on purpose, because metric depth rescales MXAO's AO radius
  and RimLight's normals by 5-8x. Combining MSAA depth to a single-sample source is
  intentional. `save_preset` owns only `Techniques`, `TechniqueSorting` and the per-effect
  uniform keys, starts from the loaded map, and writes a temporary file then renames it.
  INI parsing fails on a malformed line rather than silently skipping it.
- **Engine module host (`windows/proxy/MSProxyEffects.cpp`):**
  - `proxy_effects_init` (`:359`) creates an `MSEffectRuntime`, loads
    `<module dir>\PrismShadeEngine.ini` (fallback
    `%LOCALAPPDATA%\PrismShade\PrismShadeEngine.ini`), applies default search paths and
    `RESHADE_DEPTH_INPUT_IS_REVERSED=1` / `UPSIDE_DOWN=0` / `LOGARITHMIC=0` when the ini is
    missing/empty, adds `%LOCALAPPDATA%\PrismShade\user-effects\Shaders` and `\Textures` if
    present, loads `PrismShade.addon` from the same module directory (`load_addon`, `:115`),
    and calls `PrismShadeMenuInit` with the shared `MSEffectRuntime`, window and
    device/context. `MSEffectRuntime` compiles effects on a worker thread; until ready,
    `proxy_effects_present` still lets the menu draw and the overlay keep presenting.
  - `proxy_effects_present` (`:387`) renders the engine on the back buffer (when effects are
    enabled and ready), then calls `menu_render(backbuffer)`; `proxy_effects_render_to`
    (`:462`) runs the chain into a supplied target without drawing the menu or presenting.
  - `windows/proxy/MSDxgiProxy.cpp:788-821` exports `PrismShadeInitEngine`,
    `PrismShadeDrawFrame`, `PrismShadeDrawFrameTo`, `PrismShadeDrawMenu`,
    `PrismShadeShutdownEngine`, `PrismShadeUsesDepth`, plus test seams. `windows/CMakeLists.txt`
    copies the proxy DLL to `PrismShadeEngine.dll` beside the overlay; the kit also carries
    `dxgi.dll`. The overlay's `hostEngine` load checks a loaded `dxgi.dll` exporting
    `PrismShadeInitEngine` first, then falls back to `PrismShadeEngine.dll` beside
    `overlay.exe` (`MSWindowsOverlay.cpp:1130-1154`). The same module is intentionally not
    installed into the Roblox folder by the launcher; the stub is the client-side component.
  - `MSProxyEffects` logs engine lifecycle to `%TEMP%\prismshade-engine.txt`.
  - The older `windows/proxy/MSDxgiProxy.cpp` hooks (`hook_present`, `hook_set_shader`,
    factory hooks, `MSProxyDepth`) remain for the proxy/external/legacy routes and tests.
    `overlay_process()` refuses Proxy hooks in the overlay process (`PrismShadeOverlayDepthView`
    export detection, `:402-410`); the overlay uses the explicit engine exports instead.
  - Proxy depth and staging: a `TEXTURE2DMS` source is accepted and resolved through the
    shader resolve, not rejected. Staging is double-buffered and mapped with
    `DO_NOT_WAIT`, carrying a pending texture instead of stalling the frame. The context
    clone in `MSProducerEntry.cpp` copies 160 entries (`kCloneEntries`), matching
    `kTableSlots`. `dxgi.def` covers every named export of the system dxgi: the seven
    entry points the proxy implements itself, and the rest as lazy pass-through stubs.
    The bridge handoff file pointer is keyed by pid and process creation time, so a
    reused pid does not inherit a dead session's page.

## 6. Menu and add-on compatibility

`windows/addon/` builds `PrismShade.addon` with the `PrismShadeMenuHost` exports
(`windows/addon/MSMenuHost.h`):

- `PrismShadeMenuInit`, `PrismShadeMenuShutdown`, `PrismShadeMenuRender`,
  `PrismShadeMenuReleaseTargets`, `PrismShadeMenuOpen`, `PrismShadeMenuToggle`
  (`MSMenuHost.cpp:167-339`).
- `MSMenuHost.cpp` creates an ImGui context and Win32/DX11 backends on the overlay's
  window/device/context, subclasses the window WndProc, loads fonts (`MSMenuHost.cpp:124-150`:
  Segoe UI or the ImGui default, plus `fonts\fontawesome-webfont.ttf` from the add-on/kit
  folder merged when present), and registers the overlay hotkey from `[INPUT] KeyOverlay` in
  `PrismShadeEngine.ini` (default `36`, `VK_HOME`). `PrismShadeMenuRender` renders
  `prismshade::menu::draw_overlay`, saves/restores target/viewport, and draws onto the
  supplied back-buffer texture.
- The ported menu (`MSMenu.cpp`, `MSMenuShell.cpp`, `MSMenuTheme.cpp`, `MSMenuModel.cpp`,
  `MSMenuPrefs.cpp`, `MSEffectFiles.cpp`, `MSSystemStats.cpp`, `MSWidgets.cpp`,
  `MSMenuGrain.h`) calls the local `prism::` API in `MSCompat.cpp/.h`; `third_party/prism-api`
  is no longer present. `MSCompat` implements techniques, uniforms, presets, annotations,
  config file (`PrismShadeEngine.ini`), log (`%TEMP%\prismshade-menu.log`), and device
  resource helpers over `MSEffectRuntime`. Texture-variable enumeration, texture bindings,
  screenshot saving, and `open_overlay` are intentionally stubbed (`MSCompat.cpp:475-503`,
  `:775-861`): the advanced ReShade-hosted window and texture-variable UI do not exist on
  this path.
- Menu state/preferences live in `PrismShade.ini` beside the add-on; `Session.ini` supplies
  `snow=1` and accent/session values. Pages are Effects, Performance, Settings, About, and
  DLSS 5 only when the feeder files are present. The overlay uses the menu's posted
  `OverlayInputChord`/`OverlayInputOn`/`OverlayInputOff`, `OverlayFramePacing`,
  `OverlayCounters`, `OverlayMenu`, `OverlayDriverDepth`, and `OverlayRecord` messages.
- Uniform widgets follow the uniform's signedness (`as_int` for signed, `as_uint` for
  unsigned). Effect import is atomic and polled from `draw_overlay`, so a half-written
  file is never listed. Key matching uses the full chord, not just the last key. Menu
  preferences own the `PrismShadeRealDepth` and `PrismShadeMeasuredFov` switches and seed
  them from the preset on load; the engine does not re-override them every frame.
- The legacy overlay `resolve_addon_api()` lookup and its
  `PrismShadeAddonRenderEffects`/`EffectsEnabled`/`EffectsRuns` branches were removed in
  the optimisation pass; the current add-on exports only the `PrismShadeMenu*` functions
  above. The manual post-FX frame-generation path is selected by
  `PrismShadeDrawFrameTo` from the engine module, and `FRAME` no longer emits the old
  `FX runs=` field.

## 7. Offsets: cache, harvest, use

- `windows/loaders/MSOffsetDump.h` defines `OffsetDump` format 4: build identity
  (`client_size` = PE `SizeOfImage`, `client_stamp` = `TimeDateStamp`), module bases/sizes,
  the live OM route (`om_anchor_slot = 53`, `om_forward_slot = 33`, `om_table_object`,
  `om_clear_rva`, `om_forward_rva`), `present_rva`, `swapchain_object`, `wrapper_object`,
  `wrapper_table_rva`. Format 1-3 files still load, missing keys read 0.
- `prismshade-injector.exe dump <pid> [outdir]` (`windows/loaders/MSWindowsInjector.cpp:660`)
  calls `dump_offsets()` (`MSManualMap.cpp:2866`). It is read-only: reads the client's
  modules and bridge page when present (live route), otherwise falls back to a bounded
  swapchain/wrapper reference scan; writes `offsets.json`, `offsets.h`, and with default
  `shipKit=true` copies kit binaries into `<outdir>\bin`. Default outdir is
  `offsets-<pid>` beside the injector. It returns failure when `om_forward_rva == 0`.
  OM slot numbers are written and read in decimal; `prismshade_loader_bounds` round-trips
  them through a dump and a load to catch a base mix-up.
- Cache location: `%LOCALAPPDATA%\PrismShade\offsets\<TimeDateStamp:08x>-<SizeOfImage:x>\offsets.json`;
  the same key format is implemented in `launcher/src-tauri/src/offsets.rs:37-39`,
  `windows/external/MSExternalDepth.cpp:611-617`, and `windows/loaders/MSManualMap.cpp:2999+`.
- Launcher UI: `offsets_status()` checks the installed Roblox client's PE identity against
  the cache and marks outdated when the cache is missing, format < 3, or `om_forward_rva == 0`.
  `update_offsets()` calls `offsets::update()` (`offsets.rs:194`): starts the depth supervisor,
  waits for `bridge_is_live(pid) && is_armed(pid)` (up to 25 x 2 s), runs `dump` for the
  running client (or boots one when none is open), retries once, and leaves the client
  running.
- Consuming offsets: `manual_map_pid` reads `PRISMSHADE_OFFSETS` and validates
  `offsets_match_build` (client size + timestamp) before applying them (`MSManualMap.cpp:3769-3789`,
  `3099`); a mismatched file is rejected. The `external` host auto-harvests offsets before its
  map (`MSExternalDepth.cpp:1072-1079`, `630-686`), with `no-auto-offsets.txt` beside the host
  disabling it; it drops entries that fail to dump. The current launcher `mapdisguised` /
  `patchom` path resolves the live table/bridge directly and does not depend on
  `PRISMSHADE_OFFSETS`; the offset cache is the launcher's update/status data and the
  legacy/manual/external routes' build-specific data.

## 8. Build, package and give-out

- **Core Windows build/test/verify** (`tools/msdev.ps1`):
  - `./tools/msdev.ps1 windows verify` configures `windows/` with an installed Visual Studio generator x64
    (`-DBUILD_TESTING=ON`), builds Release with `/W4 /WX /permissive-` (project targets,
    dynamic CRT `/MD` as configured in `windows/CMakeLists.txt:19`), runs CTest, then
    `python tools/verify_repository.py --root <root>`. The script prefers the `py -3`
    launcher and picks the newest Visual Studio generator CMake knows, or the one an
    existing cache already chose. To pin a generator, use the equivalent direct commands:
    `cmake -S windows -B out/windows-x64 -G "Visual Studio 18 2026" -A x64 -DBUILD_TESTING=ON`,
    `cmake --build out/windows-x64 --config Release --parallel`,
    `ctest --test-dir out/windows-x64 -C Release --output-on-failure`, and
    `py -3 tools/verify_repository.py --root .`. The MSVC Windows CTest set currently has
    44 entries (40 Windows CMake tests excluding the MinGW-only capture-dispatch test, plus
    4 engine tests) with `PRISMSHADE_ALLOW_PIPE_PUBLISHER=ON` (42 with it off); old 21/22/39 counts are stale. `verify_repository.py`
    is green on tracked files with named warnings (tracked key material among them), so
    no claim in this file rests on a checker that was red.
  - `windows build` / `windows test` / `windows package` / `windows launcher` are the other
    actions. `package` runs `tools/package_windows.py --build out/windows-x64/artifacts`
    producing a test kit zip plus manifest/checksums; `launcher` stages `out/launcher-kit`
    and builds the Tauri installer.
  - `-Nvidia` switches the output folder and overlay name to `eurotrucks2.exe` for the
    filename experiment.
- **Standalone engine** (`windows/engine/CMakeLists.txt`): `prismfx` static library,
  `prismfx-compile`, `prismfx-runtime-test`, `prismfx-alignment-test`, CTest entries
  `fx_compile_sample`, `fx_runtime_offscreen`, `fx_alignment`, `prismshade_steady`. Build/test commands are in
  `windows/engine/README.md` (`cmake -S windows/engine -B out/engine-build ...`).
- **Current single-file give-out** (`tools/build-spoofed.ps1`):
  - Configures/builds the spoof tree (`-DPRISMSHADE_SPOOF=ON -DPRISMSHADE_PROTECT=ON`) for
    `overlay injector prismshade-logview`, matching `PRISMSHADE_PAYLOAD_KEY`/log key. The
    guard runs last, after scrub, obfuscate and signing: `tools/pe_guard.py` seals the
    code section (located by `IMAGE_SCN_CNT_CODE`, not by name), then
    `tools/pe_guard.py --check` must report `armed=yes` for `eurotrucks2.exe` and
    `injector.exe`, and the build fails otherwise. A protector that owns image integrity
    replaces this step.
  - Configures/builds the plain tree for `PrismShadeDepthStub`, `PrismShadeAddon`,
    `prismshade-injector` (so the kit gets fresh stub, add-on and depth host).
  - Stages the kit from `out/windows-x64/artifacts` / `out/windows-x64/Release` plus assets:
    `prismshade-injector.exe`, `prismshade-depth.exe`, `prismshade-depth-host.exe`,
    `prismshade-render.exe`, `PrismShadeRuntime.dll`, loader fixtures, `graphics_cache.dll`,
    `PrismShade.addon`, `PrismShadeEngine.dll`, `dxgi.dll`, `PrismShade.ini`,
    `PrismShadePreset.ini`, `PrismShadeEngine.ini` (assets), `PrismShadeProducer.dll`,
    `windows-kit.json`; replaces the overlay/controller with the spoofed
    `eurotrucks2.exe`/`injector.exe`; copies VC++ runtime DLLs, starter shaders/root
    library, fonts and licenses; removes `Zeal_RimLight.fx` (copyright) and key-like files;
    scrubs/obfuscates PE metadata and optionally signs. A wanted file that is missing is a
    hard error, not a warning, and the assembled kit must pass
    `tools/verify_distribution.py` (required files, forbidden extensions, hashes) before it
    is zipped.
  - `-Portable` writes `out/spoofed/PrismShade/` loose kit + `PrismShade.exe` and
    `PrismShade-portable.zip`.
  - Default path builds the launcher (`npm run tauri -- build --no-bundle [--features spoof]`),
    zips the kit, encrypts with `payload_crypt.exe` (unless `-NoEncrypt`) into `kit.psa`, embeds
    it as a `.pskit` PE section with `tools/embed_payload.py`, optionally signs, and builds the
    NSIS installer (`tools/spoofed-installer.nsi`) into `out/spoofed/PrismShade-Setup.exe` plus
    `PrismShade.exe`, `README.txt`, `licenses`. The version comes from
    `launcher/src-tauri/tauri.conf.json`, the one version source for the payload and the
    setup. `-SkipWindows` / `-SkipLauncher` reuse prior
    outputs; `-NoGuard` uses the plain tree and no spoof hooks; `-Thumbprint` signs
    images/setup with a certificate in the user's store (the private key is never
    exported as a PFX). `-NoEncrypt` ships the kit unencrypted and guards its own cleanup so
    it does not remove a `$null` path.
  - `tools/build-single-exe.ps1` is the older C# bootstrap wrapper path for a ZIP (outputs
    `PrismShade.exe` with embedded ZIP and `.sha256`); `tools/test-single-exe.ps1` tests
    extraction, hashes, repair, and preset/effect preservation against
    `%LOCALAPPDATA%\PrismShade\bootstrap-last-run.json`. `tools/build-zip.sh` is the macOS/Linux
    MinGW cross-build path producing `out/PrismShade-Windows-x64.zip` and verifying with
    `tools/verify_distribution.py`.
  - `tools/verify_distribution.py` requires the kit's binary/asset manifest entries and
    matching hashes/archive contents; `tools/test_distribution.py` and
    `windows/tests/test_windows_package.py` are the packaging regression tests.
  - The NSIS installer (`tools/spoofed-installer.nsi`) installs the new launcher over the
    old one before deleting anything, so a failed write leaves the old install intact. It
    stops only processes whose executable path is under the install folder or
    `%LOCALAPPDATA%\PrismShade`, matched by path and PID and excluding itself, never by
    image name alone. Its version is the same `tauri.conf.json` value.

Known release blocker: key material is still tracked in the index
(`build-signing.pfx`, `tools/harden/keys/runtime.key`, `dist/harden/runtime.key`).
`verify_repository.py` warns about it; it must be rotated and removed before a release.
Signing uses a certificate thumbprint from the user's store, never a PFX export.

## 9. Tests and diagnostics

- **CTest in `windows/CMakeLists.txt`** (source of truth for the current list; counts in old
  docs are stale): portable checks include `prismshade_windows_contract`,
  `prismshade_depth_packet`, `prismshade_color_packet`, `prismshade_frame_pacer`,
  `prismshade_overlay_launch`, `prismshade_capture_policy`, `prismshade_control`,
  `prismshade_menu_model`, `prismshade_material_color`, `prismshade_color_scale`,
  `prismshade_depth_codec`, `prismshade_loader_preflight`, `prismshade_input_shortcut`,
  `prismshade_overlay_window`, `prismshade_process_log`, `prismshade_logcrypt`,
  `prismshade_fixture_shutdown`, plus Python repository coverage/package/fixture checks.
  Newer portable entries: `prismshade_protect`, `prismshade_bridge_layout`,
  `prismshade_loader_bounds`, `prismshade_runtime_host` (only with the pipe publisher on),
  and `prismshade_spoof_self` / `prismshade_spoof_guarded` in spoof builds. With
  `BUILD_TESTING=ON` and the pipe publisher on the MSVC set is 44 entries (42 with it
  off); the 8 `windows_*_control` tests need an elevated shell and return Win32 error 740
  when run unelevated.
  Windows GPU controls include `prismshade_windows_gpu_control`,
  `prismshade_windows_automatic_control`, `prismshade_windows_observation_control`,
  `prismshade_windows_manual_control`, `prismshade_windows_capture_preflight_control`,
  `prismshade_windows_loader_control`,
  `prismshade_windows_restricted_loader_control`,
  `prismshade_windows_window_capture_control`, `prismshade_stub_self`,
  `prismshade_color_ring`, `prismshade_overlay_manual`, `prismshade_proxy_self`,
  `prismshade_sky_cluster`, `menu_host_offscreen`, `proxy_host_offscreen`,
  `proxy_effects_offscreen`, and `prismshade_windows_capture_dispatch` on MinGW.
  `prismshade_overlay_manual` (`windows/tests/MSOverlayManualTest.cpp`) is the offscreen
  control for the paired shared colour/depth -> raw pass -> engine manual post-FX chain ->
  processed output / idle reuse / cropped scene-rect path.
- **Pair diagnostic** (`tools/diag/pair-align.cpp`, README `tools/diag/README.md`):
  read-only bridge pair reader; opens the colour slot and paired depth slot as shared D3D11
  textures on the same adapter, copies to staging under the colour key (3 ms timeout), and
  reports `SPATIAL` shift scan, `DIFFLAG` change-map lag scores, and `VERDICT`. Build/run
  commands are in `tools/diag/README.md`; `--dump`, `--wait-motion`, and
  `--motion-threshold` options exist. It read the pre-fix live pair in
  `docs/re/2026-12-19-pair-measurement.md` (measurement at commit `2d1deb0`).
- **Overlay logs** in `<kit>\logs\overlay-<timestamp>.log`: `ENGINE overlay-process ...`,
  `ENGINE init=...`, `START backend=d3d11 ...`, `COLOUR source=client|window capture`,
  `COLOUR bridge=live|absent`, `SYNC ... pair=delayed|presented|previous changes=...`,
  `FRAME ... frame-gen=... frame-gen-now=... paired=1 depth-sampled=1`,
  `IMPORT calls/ok/busy`, `CAPTURE ...`.
- **Stub/depth diagnostics**: depth handoff file `%TEMP%\prismshade-bridge-<pid>.txt`,
  `%TEMP%\prismshade-engine.txt`, `%TEMP%\prismshade-menu.log`, depth supervisor log,
  `logs\depth-<pid>.log`; `PRISMSHADE_DEPTH_DIAG=1` in the stub is read from the client's
  environment, but the launcher's `patchom` route does not propagate a host env var into the
  client, so it is not effective there. Pass-order recording is enabled by the menu's
  `Record pass order` setting (`%TEMP%\prismshade-pass-order.flag`).

## 10. Known limits and unverified items

- **Pair fix verification:** `docs/re/2026-12-19-pair-measurement.md` measured the one-frame
  depth lead on commit `2d1deb0`. Commit `50c402c`/fgfix7 delayed the published depth slot
  one pair and was live-verified on the 0.751 client (`pair=presented`, `paired=1`,
  `depth-sampled=1`). Commit `3fe34be` adds rotating-wrapper detection and parked-depth
  pairing (`pair=delayed`) with mock-client validation during development and failure
  guards, but it is not covered by an automated CTest and no live `pair-align`
  measurement after `3fe34be` is recorded in this repository; `pair=delayed` is not
  live-verified here. `prismshade_overlay_manual` covers the overlay raw/manual path, not
  the stub delayed-pairing code. The prediction in the measurement document
  (`DIFFLAG +0`) is not a live-verified result for `3fe34be`.
- **Frame generation:** 50/50 cross-fade between two processed frames, capped at 2x, not
  motion-compensated; fast motion shows ghosting. With the own engine, the manual post-FX
  path runs the chain once per new client frame with that frame's paired depth and only
  cross-fades already-processed frames; duplicate/idle menu draws reuse the last processed
  frame. This path is selected only when `PrismShadeDrawFrameTo` is present and
  `ensure_postfx_targets()` succeeds; otherwise the own-engine entry disables interpolation.
  No live measurement of the 2026-12-19 manual path is recorded in this repository.
- **Output scaling:** the overlay swapchain stays at client/window size; `outputHeight` only
  enables 5-tap sharpening at native size. It is not supersampling. `PRISMSHADE_UI_SCALE` is
  normally cleared.
- **Engine/colour format:** sample/target source images decode to RGBA8; inputs requiring
  RGBA16F/R32F precision sample the same 8-bit values. The engine's default settings report
  `BUFFER_COLOR_FORMAT = 87` (B8G8R8A8_UNORM), sRGB, 8-bit to effects; the stub/overlay
  accept R10G10B10A2 client targets as well, but the engine settings are not switched from
  the runtime target format in `MSProxyEffects`. Multisampled game depth is resolved by the
  stub's shader pass before the overlay sees it; a multisampled depth passed directly to
  `MSEffectRuntime` is not resolved. Input-driven special uniforms and screenshots are not
  wired (menu `save_screenshot` is a no-op).
- **Legacy / fallback paths:** `PrismShadeRuntime.dll` and the MinHook pipe publishers,
  `windows/external` external-depth/raster, the `client/` prebuilt folder, and window capture
  fallback remain in the tree/some kits but are not the current launcher path. Window capture
  has no paired client depth; it is a fallback when the bridge colour is absent.
- **Platform:** D3D11 only (no DX12/Vulkan); before-UI parity is not claimed; the camera
  block is measured from the client's own matrices, and nothing is invented when they are
  implausible (the block stays invalid); depth-only effects depend on the D3D11 paired depth path.
  The stub arm is one-shot per client; a graphics-level change requires restarting Roblox.
- **Scene-rect crop in stub:** the copy path contains crop fields, but `gSceneLeft/Top/Right/
  Bottom` are never updated in this commit; full target depth is copied and the overlay's
  `depthRectUV_` remap handles the published scene viewport.
- **Under-UI:** the scene handshake has no automated end-to-end test; it needs a live client
  and overlay. The bridge-layout test checks its regions, not the round trip.
- **Menu compat gaps:** `MSCompat` stubs texture-variable enumeration/bindings, screenshots,
  and `open_overlay`; there is no external PrismShade advanced window or legacy add-on host.
  The legacy optional `PrismShadeAddonRenderEffects`/`EffectsEnabled`/`EffectsRuns` symbols
  are neither exported nor looked up by the current overlay.

## 11. Historical / superseded documents

| Document | Status |
| --- | --- |
| `windows/README.md` | Historical 2026-10 window-capture/ReShade-era record; current orientation is this document. |
| `windows/bridge/README.md` | Rewritten to describe the current bridge; old MinHook pipe/thumbnail path is noted as history. |
| `docs/re/client-boundary.md` | Historical "depth only in client" rule; current stub publishes colour + paired depth. |
| `docs/re/2026-12-14-colour-depth-alignment.md` | Historical old-client pairing rule (copy previous presented buffer); superseded by the 2026-12-19 rotating-wrapper measurement and `3fe34be` parked-depth pairing. |
| `docs/re/2026-12-19-pair-measurement.md` | Accurate measurement at `2d1deb0` (pre-fix); follow-ups are `50c402c`/fgfix7 (live-checked `pair=presented`) and `3fe34be` (delayed pairing, mock-validated only, no automated CTest or live `pair-align`). |
| `docs/open-issues.md` | ReShade-era work queue kept as history, with a current-state note at the top. |
| `windows/engine/README.md` | Corrected for the current host integration, lazy-load claim, `SkipLoadingDisabledEffects` key, `third_party/reshadefx` path and limits; `client\` is documented as the older prebuilt direct-client folder. |
| `windows/overlay/README.md`, `windows/addon/README.md` | Updated with current-version banners and corrected host/file references; older ReShade/window-capture prose remains marked historical. |
| `launcher/README.md` | Older status/architecture framing in its body; use this document for the current path. |
| `tools/diag/README.md` | Accurate for `pair-align`; run it against a live session after launching the current kit. |
