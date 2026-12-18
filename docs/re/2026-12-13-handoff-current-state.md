# PrismShade — state of play, 2026-12-13

> **Historical snapshot.** This describes the 2026-12-13 build (`main` @
> `d54c4a2`). For current behaviour see the "Current state (2026-12-14 audit
> fix pass)" section at the end (updated with the later 2026-12-14
> scaling/capture/UI/review changes) and
> `docs/re/2026-12-14-colour-depth-alignment.md` §9. The main hash below is
> historical; the audit pass was live-tested on build sha256
> `50B8FB37E2BD8161D42C4C8A47CE05A7682C9F7317ABCB91F28B3829DE9C27D2`.
> Corrections to this snapshot: supervisor polls 500 ms while active and 2 s
> while idle; launcher logs seal incrementally (plaintext logs remain readable;
> the earlier "deleted every 500 ms" claim was false and is removed);
> `delayDepth`, `depth_shader_view()` and `depth_accessor()` behaviour is
> updated in the current-state section.

For whoever picks this up. Everything here is what was **measured or observed**, not
what was intended. Where a claim is untested it says so.

## What works

- **Client colour.** Colour is read from the client's own presented buffer, not a
  window capture. Evidence: `COLOUR source=client`, `CAPTURE released`,
  `src=present`, and `ALIGN colour-frame=N depth-frame=N delta=0` once a second at
  60 Hz and at 120 Hz.
- **Alignment** with the game's upscaler **off**: `delta=0` every sample, confirmed
  visually on the rim light.
- **Depth** with the upscaler off: `DEPTH status=7 … shared=1 validated=1`, depth
  copied once per frame at the same boundary as the colour copy.
- **Effects library outside the kit.** `%LOCALAPPDATA%\PrismShade\user-effects`
  (≈2780 files) is never shipped, never deleted by an install, and is added to
  ReShade's search paths by `configure_reshade_cache` in
  `launcher/src-tauri/src/payload.rs`. A junction was tried first and **does not
  work**: ReShade's recursive scan skips reparse points, so only the 4 effects the
  kit ships were listed.
- **Zeal's Rim Light is excluded from the installer** (copyright) by a filter in
  `tools/build-spoofed.ps1` that deletes `Zeal_RimLight.fx` from the staged kit and
  prints a line per removal. The author's own copy lives in
  `user-effects\Shaders\Zeal_RimLight.fx` and is unaffected.
- **The installer builds** end to end: `tools/build-spoofed.ps1`, output
  `out/spoofed/PrismShade.exe` (kit embedded, encrypted payload) and
  `PrismShade-Setup.exe`.

## What is broken

### 1. Depth with the game's upscaler ON — open, unresolved

Symptom: no depth at all (`DEPTH status` absent, overlay falls back to capture).

Established by measurement:
- with upscaling off, depth is present and correct
- three different surfaces were tried for effects and each fails differently:
  | surface handed to effects | result |
  |---|---|
  | the depth attachment | no depth once the game upscales |
  | the held/previous copy | depth present, **one frame off** |
  | the shared depth directly | no depth once the game upscales |
- the stub's own shape rule was suspected and a "same aspect ⇒ adopt on first
  sighting" variant was **reverted**: dynamic resolution changes size every frame,
  so the shared surface was rebuilt continuously and it **crashed the client**.
  `const unsigned needed = smaller ? 60u : 3u;` is back as it was.

Unknown: whether the stub publishes at all under upscaling. That is what the
diagnostic below answers.

### 2. Launcher never injected the depth host — fixed, needs confirmation

`logs\depth-<pid>.log` (written by `depth::spawn`) and `logs\depth-supervisor.log`
did not exist on a launch where Roblox was running, i.e. the map/patchom never ran.
The supervisor only started inside the `start_session` action.

Changed:
- `launcher/src-tauri/src/depth.rs`: the supervisor finds `RobloxPlayerBeta.exe`
  itself (one `sysinfo` refresh, no shared snapshot thread) and writes
  `logs\depth-supervisor.log` on every decision.
- `launcher/src-tauri/src/lib.rs`: `depth::start(dir)` is called from the Tauri
  `setup` hook, so it runs when the app opens, not only from a session action.

Status: built and shipped, **not yet confirmed on a live launch**.

### 3. Crash on injection — one cause found and reverted

The same-aspect rebuild rule above crashed the client. Reverted in `d54c4a2`.
If a crash still happens with that build, the remaining new code in the stub is the
diagnostic writer (`depth_diag`, one file write a second from the render thread);
gate it behind an env var and re-test.

## The diagnostics that exist now

- `%TEMP%\ps-depth-diag.txt` — written by `depth_diag` in
  `windows/stub/MSDepthStub.cpp`, once a second, naming the gate that stopped the
  copy and the sizes it saw:
  `stage=desc|msaa-refuse|shape-wait in=WxH fmt=F shared=WxH sharedfmt=F mismatch=N scene=l,t,r,b`
- `%LOCALAPPDATA%\PrismShade\kit\logs\depth-supervisor.log` — `armed pid N`,
  `no client`, or the failing command.
- `%LOCALAPPDATA%\PrismShade\kit\logs\overlay-*.log` — plaintext; `.plog` is
  encrypted and needs a viewer built with the same key
  (`out/spoofed/PrismShade-LogView.exe`, **not shipped in the installer**).
  Look for `DEPTH status`, `COLOUR source`, `CAPTURE released`, `ALIGN …`.
  Logs seal incrementally; plaintext logs remain readable. The earlier claim
  that logs were "deleted every 500 ms" was false and is removed.
- `%TEMP%\ps-depth-diag.txt` and the supervisor log are the two files to ask a
  tester for. Limitation: the `PRISMSHADE_DEPTH_DIAG` env gate is not active on
  the `patchom` route, so `depth_diag` is unavailable there.

## Where the code is

- `main` @ `d54c4a2` (historical 2026-12-13 snapshot; superseded by the
  2026-12-14 audit fix pass). Kit build: `out/spoofed/…`, setup in
  `C:\Users\Kai\Downloads\PrismShade-ship\`.
- stub: `windows/stub/MSDepthStub.cpp` — `DxCacheOmRecord` (the export the host
  patches into the context's OM slot), `gpu_copy_depth`, `copy_presented_colour`,
  `attach_swapchain` (MV's copied-table Present hook), `depth_diag`.
- overlay: `windows/overlay/MSOverlayRender.cpp|.h` — the final pass compiles one
  shader that samples colour, depth, and the previous frame; `SV_Depth` is written
  from `rawDepth` at output UVs, which is the only resampled depth surface that
  exists. `delayDepth` is `!directColour_` (capture path only);
  `depth_accessor()` decides which surface effects get.
- launcher: `launcher/src-tauri/src/{depth.rs,payload.rs,lib.rs}`.
- docs: `docs/re/2026-12-12-present-code-detour.md`,
  `docs/re/2026-12-12-under-ui-handoff.md`,
  `docs/open-issues.md` (scaling section), `docs/re/2026-12-02-client-colour.md`.

## Rules that cost the most time (do not relearn these)

- **Never write into a live swapchain vtable or patch dxgi code in this client.**
  Both kill it. MV's install — copy the chain's method table, redirect Present,
  flip the object to the copy (`attach_swapchain`) — does survive.
- **No GPU work inside Present.** Measured 118 → 22-28 fps. The hook only records
  the chain and counts presents; the copy runs on the OM export.
- **Depth is copied once per frame**, at the same point as the colour copy.
  Copying on every bind made the newest depth the post-render one, a frame apart.
- **`patchom` must patch the OM slot before it scans for the swapchain.** A scan
  that dies otherwise costs depth as well as colour.
- **A junction inside the kit is not seen by ReShade.** Use search paths.
- **Do not test installer changes on the release kit.** `%LOCALAPPDATA%\PrismShade\kit-test`
  exists for that. Every "no depth" that was really "no stub" this week came from
  testing a launcher build with no supervisor log.

## Next steps, in order

1. Install `d54c4a2`, open the launcher, start Roblox. Read
   `depth-supervisor.log`. Confirm `armed pid N` exists. If not, the launcher still
   is not injecting and nothing else matters.
2. With injection confirmed, read `ps-depth-diag.txt` with upscaling on. The
   `stage=` field names the gate; `in=` vs `shared=` says what the size difference
   is. That decides whether the fix belongs in the stub (never publishes) or the
   overlay (receives but mishandles).
3. Only then choose the depth surface for effects. The three candidates and their
   measured failure modes are in the table above.
4. After depth is settled: re-check `ALIGN … delta=0` with upscaling on.
   (Note: `ALIGN delta=0` is bookkeeping only, not proof of pixel pairing; see
   2026-12-14 doc §1 and §7.)

---

## Current state (2026-12-14 audit fix pass)

Live-tested on build sha256
`50B8FB37E2BD8161D42C4C8A47CE05A7682C9F7317ABCB91F28B3829DE9C27D2`; later
2026-12-14 scaling, capture/screenshot, UI and review changes are folded in and not
all live-measured (output scaling/frame generation remain `outputHeight=0`,
`frameGeneration=0`).

- **Overlay depth selection.** `delayDepth` is `!directColour_ && !clientColour_`
  (capture path only). For client colour, `depth_shader_view()` returns
  `outputDepthSrv_` (written by the final pass, which samples colour and the
  paired depth `pairedDepthSrv_` together at output UVs). `depth_accessor()`
  decides which surface effects receive. Client colour never falls back to the
  live `sharedDepthSrv_`; `pairedDepthHandle == 0` clears the paired pointers,
  `draw` binds `pairedDepthSrv_` regardless of legacy shared-depth readiness, and
  stale paired pointers are reset on generation/session change or key-busy
  import.
- **Stub pairing.** Pair attempt once per presented frame (`attemptedPresents`
  marker); `copy_presented_colour` locks a free colour slot, copies depth into
  that same slot via `gpu_copy_depth`, copies colour only if depth succeeded
  (stage 13 success / stage 14 failure; fail-closed: key released, slot not
  advanced, nothing published). `DxCacheOmRecord` runs on every OM call and
  keeps the original frame-depth predicate order (pair attempt once per present;
  the published-view short-circuit was reverted for resize/alternating-view
  correctness). `gpu_copy_colour` returns early on the live fast path unless
  `kColourWant` is pending. Present forwards only; no GPU work in Present; no
  cross-process key wait.
- **Bridge/layout.** Colour block `0x1DC0`, paired depth handle `0x1E40`;
  separate RPM reads per block (double-read per block, not one combined read).
  `adopt_shared_depth` first-seen handle pinning is unchanged legacy; client
  colour depth no longer samples that surface. `draw` uses `pairedDepthSrv_` for
  client colour regardless of legacy shared-depth readiness; stale paired
  pointers are reset on generation/session change and on a key-busy import.
- **Launcher.** Supervisor polls 500 ms while active, 2 s while idle. Log
  sealing is incremental: `LogSealer` tracks per-file creation identity and
  offset, startup append-seals, and only closed plaintext logs are deleted (an
  open writer's log is left sealed in place); `ReShade.plog` stayed ~10 KB, not
  hundreds of MB. Payload prefers the stored user preset and validates
  `PresetPath` exists; controller defaults template writes
  `SkipLoadingDisabledEffects=1` and inserts missing search paths under
  `[GENERAL]`; processes refresher rechecks the overlay name each cycle. Loader:
  `PATCHOM swapchain reused=1`, private table scan 473 MB vs multi-GB full scan,
  `patchom` 1328 ms.
- **Overlay perf/logging.** BRIDGE/DEPTH status logs rate-limited (state changes
  immediate, steady repeats <= 1 Hz); bridge wait uses a high-resolution
  waitable timer on `{stopped event, timer}`; thumbnail RPM reads skipped while
  GPU shared depth is live; Win32/env churn cached; unconditional
  `ClearRenderTargetView` removed; MSAA resolve caches SRV/RTV; frame-gen
  `previousColor_` only when `frameGeneration_` true (`ensure_previous_color`
  does not clobber `lastResult_`); sharpen/box and downscale/upscale flags
  exclusive; `presented_` increments only on successful Present; `drawRegardless`
  includes `editing`/`menuOpen`; display refresh interval set for all colour
  paths. Output scaling is sharpen-only at the game window's resolution: `resize`
  keeps swapchain/window at client size and enables the 5-tap sharpen pass when
  requested `outputHeight` is non-zero (p1080 or p1440 both enable the sharpen at native
  resolution; 0/off disables it), removing the 1.78×
  ReShade effect pixel cost, oversize overlay composition, Present stretch and
  menu UI rescale. `set_source_size` is recomputed at the end of `resize`;
  colour/depth resample together into `outputDepth_` (same size as colour /
  ReShade DEPTH); `read_frame` depth dimensions match colour; `PRISMSHADE_UI_SCALE`
  comes from actual `present_size` and is normally cleared (add-on falls back to
  1.0).
- **Capture/screenshot.** Overlay startup no longer sets
  `WDA_EXCLUDEFROMCAPTURE`; exclusion is applied only while our own capture
  (window/desktop fallback) is active (`CAPTURE overlay-excluded=0/1`), and
  `DesktopCapture` saves/restores the previous affinity instead of forcing
  `WDA_NONE`. Normal sessions stay capturable so Snipping Tool/PrintScreen/
  display capture/screenshare show the shader output and menu; window/game
  capture of Roblox still sees raw game because the overlay is a separate
  top-level window (full-screen/display capture and direct overlay-window
  capture, if listed, show shaders). ReShade's screenshot path is fixed to
  `[SCREENSHOT] SavePath` (ignored `ScreenshotPath` fixed); default key is
  PrintScreen.
- **UI.** Launcher web UI rewritten with BLOWOUT Material 3 HCT dark schemes for
  five accent seeds, local Jua + Roboto fonts, unified tokens and M3 controls
  (npm tests 25 passed, typecheck and vite build pass); in-game shell restyled
  from the friend's standalone menu reference, keeping pages and performance
  fixes (see `docs/ui-parity.md`).
- **ReShade.** Startup compiles only preset/active effects (1-8 vs 653) with
  `SkipLoadingDisabledEffects=1`; no error 123/texture-not-found/font errors.
  Duplicate scan runs on a worker wrapped in try/catch; `bind_overlay_depth`
  caches the shared-depth view binding and resets on reload/absent view.
- **Evidence.** `SYNC depth-rate=120/s colour-rate=120/s seen=120/s lag-binds=0
  src=present`; `FRAME present=119-120fps draw=0.40-0.48ms present=0.33-0.39ms`.
  Frame generation and output scaling code was fixed but not live-measured in
  this run (`Session.ini outputHeight=0 frameGeneration=0`).
- **Limitations.** `depth_diag` env gate not active on the `patchom` route;
  overlay swapchain remains bitblt `DISCARD`/2; `ALIGN delta=0` is not proof of
  pairing.
