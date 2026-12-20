# Open issues

Written 2026-11-22, after the spoofed build, the macOS theme port, the offline
renderer and the effects installer work. Everything here is **not fixed**, with what
is known about it and what it needs to be fixed properly. Nothing in this list is
closed by being mentioned; it is a work queue, not a changelog.

> **Current state note (2026-12-20, `new-engine` @ `060cb4e`).** The rest of this
> file is the ReShade-era work queue (written 2026-11-22 and updated through
> 2026-12-14), kept as history. The current build does not host or install ReShade:
> - **Own engine and menu:** the overlay loads the own D3D11 FX engine and
>   `PrismShade.addon` through `PrismShadeEngine.dll` / the kit's `dxgi.dll`; the
>   engine uses `PrismShadeEngine.ini` and `prism::` compatibility layer
>   (`windows/addon/MSCompat.cpp`), not ReShade config or the ReShade add-on API.
> - **Colour and depth:** the mapped client stub (`graphics_cache.dll`) publishes
>   client colour and paired depth into shared rings through the bridge page. Window
>   capture is only a fallback. Pair measurement at `2d1deb0` found live depth led
>   colour by one frame
>   ([2026-12-19-pair-measurement.md](re/2026-12-19-pair-measurement.md)). Commit
>   `50c402c`/fgfix7 delayed the published depth slot one pair and was live-verified on
>   the 0.751 client (`pair=presented`, `paired=1`, `depth-sampled=1`). Commit `3fe34be`
>   adds rotating-wrapper parked-depth pairing (`pair=delayed`, with ring-epoch,
>   consecutive-present and shape guards; fail-closed); that delayed path is
>   mock-validated only and has no automated CTest coverage, not live-tested in the
>   recorded evidence. No live `pair-align`
>   measurement after `3fe34be` is recorded in this repository; run
>   `tools/diag/pair-align` against a live session to confirm `DIFFLAG +0` / same-frame.
> - **Frame generation:** the current own-engine path is the manual post-FX path in
>   `windows/overlay/MSOverlayRender.cpp` (`manualMode`): the raw scene plus paired
>   depth is drawn into one of two `postFxTexture_[2]` targets, the engine chain runs
>   once per new client frame via `PrismShadeDrawFrameTo`, and only the two processed
>   frames are cross-faded (50/50, 2x cap). Idle/menu draws reuse the last processed
>   frame. Offscreen control: `prismshade_overlay_manual`
>   (`windows/tests/MSOverlayManualTest.cpp`). The old ReShade `render_effects` /
>   automatic-Present notes below describe the previous host and are historical. Live
>   measurement of the 2026-12-19 manual path is not recorded here.
> - **Automated overlay frame-path coverage:** the earlier "no automated test covers the
>   overlay frame path" statement below is superseded in part; `prismshade_overlay_manual`
>   now offscreen-tests the paired colour/depth import, raw pass, engine manual post-FX
>   chain, idle reuse, cropped scene rect and stale import. It still does not cover a live
>   capture/client session.
> - **Output scale:** sharpen-only at the game window's resolution; the swapchain no
>   longer grows to `outputHeight`.
> - **Open issues still current:** depth with a game/upscaler-owned depth buffer;
>   live verification of the parked-depth pairing and manual post-FX frame generation;
>   the overlay frame path has no automated live-capture test; the unsigned installer
>   and AV false positives; menu clipping reports; effects-install collection failures;
>   no hardware ray tracing. See
>   [ARCHITECTURE-2026-12-19-new-engine.md](ARCHITECTURE-2026-12-19-new-engine.md)
>   for the current pipeline and limits.
> - **Release blocker:** key material is still tracked in the index
>   (`build-signing.pfx`, `tools/harden/keys/runtime.key`, `dist/harden/runtime.key`).
>   It must be rotated and removed; `verify_repository.py` warns, and signing uses a
>   certificate thumbprint from the user's store rather than a PFX export.

Historical orientation after the 2026-12-14 performance fix pass: the live state was
summarised in "Current after 2026-12-14 performance fix pass" below; older
descriptions that the overlay or logging changes superseded are kept as history and
marked inline.

## Blocking — need a report from an affected machine

### 1. Scene depth falls behind; MXAO shows trailing ghosts

Seen on two machines, only with MXAO. The effect samples depth hardest, so it is the
one that shows a depth copy that missed its key.

Shipped: the key wait in `OverlayRender::draw` went from 2 ms to 6 ms, and the overlay
counted both sides — `FRAME … depth=<frames> missed=<misses>`.
**Historical:** the `depth=` and `missed=` fields are gone from the current `FRAME`
line, which now prints unconditionally every second. Current depth state appears on
the SYNC line (`depth=colour=120/s seen=120/s lag-binds=0 src=present` in the live
capture check). `PRISMSHADE_DEPTH_DIAG` is not effective on the patchom route.

Needed: a live sample from a machine while the trails are visible. Current capture
evidence shows clean paired depth (`lag-binds=0`); the issue remains open for a
reproduction with MXAO trails.

### 2. The menu can be clipped, and then drifts

Reported with upscaling **off**, so the supersample revert did not address it (it was
reverted for its own reason, see 6). A menu laid out at one size and presented at
another, sliding slowly.

Shipped: `FRAME client=… swap=… dpi=… monitor=…` once a second when any of the four
changes. **Historical:** the current `FRAME` line prints every second unconditionally
while the client/swap/DPI/monitor log values are computed only in the cached 1 Hz
block. Win32/environment values are now cached; alignment is only recomputed when
needed and invalidated by `WM_*` display/DPI/move/size/DWM messages, with the target
window polled roughly every 200 ms.

Needed: that line while it is happening. `dpi` against `monitor` says it is a
DPI-awareness bug; `client` ≠ `swap` says it is the resize path; `monitor` smaller
than `client` says the game is off the edge of the display.

### 3. Effects install: whole collections fail

One machine reported 1,000 failed / 900 succeeded against a catalog of 1,088.

Shipped: the selection is de-duplicated by `(name, url)` before anything is
downloaded, and a failing collection is reported once with its reason and then its
effects — so the counts cannot double-count.

Not fixed: *why* those collections fail. Each one is a single `fetch_archive` →
`prepare_package` step, and the failure reasons in the result list say which. Needed:
the failed list from a run, or the collection names.

### 4. Antivirus detections

Microsoft Defender flagged the installer on a friend's machine; VirusTotal read the
first installer at 8/65, all lazy-packer families.

Shipped: the payload is a `.pskit` section rather than appended bytes; a portable zip
(`-Portable`) with loose files; a plain profile (`-NoGuard`) with every hook removed;
signing plumbed end to end (`tools/sign-spoofed.ps1`, `-Pfx`/`-Thumbprint`).

Not fixed: it is unsigned. That needs a certificate (Azure Trusted Signing, OV, or
EV) and the publisher's identity. False-positive submissions are the other half, and
they are a person's job, not a build script's.

## Known limitations — by design, documented, not bugs

### 5. Supersampling above the display size is reverted; output scale is sharpen-only

**Historical.** Composing larger than the window and letting Windows present it down
scales ReShade's menu with the picture, because both are in one swapchain; a true
supersampling solution would need the menu on its own layer. Current after the
2026-12-14 optimisation: `outputHeight` no longer grows the swapchain or window.
`MSOverlayRender::resize` keeps the swapchain at the game window's resolution and
turns on the existing 5-tap sharpening pass when the requested output height exceeds
is non-zero (`p1080` or `p1440` both enable the 5-tap sharpen at the window's native
resolution; off/0 disables it). That removes the 1.78×
ReShade effect pixel cost, oversize overlay composition, 2560×1440 → 1080p Present
stretch and menu UI rescale. Depth and colour remain resampled together into
`outputDepth_` (same size as colour / ReShade `DEPTH`), and `read_frame` depth uses
colour's dimensions under output height. `PRISMSHADE_UI_SCALE` is derived from the
renderer's actual `present_size` and normally cleared (the add-on falls back to 1.0).
This is sharpening at game-window resolution, not supersampling.

### 6. Frame generation is a cross-fade

**Current (2026-12-19 own-engine path).** Frame generation remains a 50/50 cross-fade
between two frames, capped at 2×, not motion compensation; fast motion shows a double
image. With the own engine attached, `MSOverlayRender::draw` uses the manual post-FX
path when `frameGeneration_` is on and `PrismShadeDrawFrameTo` is available: the raw
client scene and its paired depth are drawn into `postFxTexture_[current]` (depth
written into `outputDepth_`), the client colour key is released, the engine chain runs
once per new client frame into that target via `PrismShadeDrawFrameTo`, then the
interpolated Present cross-fades the two already-processed `postFxView_` targets with
depth disabled and the real Present shows the newest processed target. The menu is
drawn on both Presents. Idle/menu draws reuse the last processed frame without calling
the chain; `frame-gen-now=0` only when a draw did not interpolate. If the engine frame
entry is present but `ensure_postfx_targets()` fails, the non-manual path disables
interpolation (`drawFrame_ != nullptr`) so colour and depth stay paired. Offscreen
control: `prismshade_overlay_manual`. No live measurement of this 2026-12-19 manual
path is recorded in this repository; the earlier 2026-12-14 live frame-generation
numbers below were for the previous ReShade-hosted path.

**Historical (ReShade-host):** the overlay rendered the chain once per client frame
into a post-FX target via the add-on's manual `render_effects` export and suppressed
ReShade's automatic Present chain for both Presents; `previousColor_` existed only on
the automatic-Present fallback while frame generation was enabled and was copied per
frame. `depthKeepState_` kept previous depth on interpolated Presents; the manual path
ping-ponged processed post-FX targets instead.
Output scale and frame generation are independent controls: selecting output scale in
the launcher no longer forces frame generation on; only the combined Quality enhancer
switch sets both. The 2026-12-14 pass live-verified sharpen-only output scaling
(`outputHeight=1440`, swapchain stays 1920x1080), frame generation with ReShade
effects off (present 236 fps for a 118 fps client), and with ReShade effects on
(single pass, present 120 fps).

### 7. The offline renderer resamples, it does not run effects

`prismshade-render.exe` decodes, resamples (box down / bilinear + unsharp up), encodes
and carries the depth sidecar. It still does not load a preset or run the FX chain; the
preset name is carried into `render.json` only. The own engine now has a real compiler
and offscreen runtime (`windows/engine/tools/MSFxCompile.cpp`,
`prismfx-runtime-test`), but the take renderer is wired only to resampling.

### 8. `validated=0` with `shared=1`

**Historical wording:** the client's own depth surface was treated as authoritative and
the probe only validated a reconstructed take. Current client-colour path binds paired
depth only and never falls back to the live shared depth surface; a zero paired depth
handle clears the binding, and the capture-fallback shared-depth path runs only when
client colour is not active. The host still does not emit the reserved validated-depth
state.

### 9. No hardware ray tracing

The capture path has no camera matrices and no geometry; only screen-space effects are
reachable. Hardware tracing would need in-client work.

## Parity with the macOS build

Recorded in `docs/ui-parity.md`. Updated 2026-12-14: the launcher web UI was rewritten
with BLOWOUT Material 3 HCT dark schemes for five accent seeds, local Jua + Roboto
fonts, unified tokens and M3 controls; the in-game shell was restyled from a friend's
standalone PrismShade menu (tonal backdrop/flare, logo mark, rail vector icons, status
chip, tonal cards, stat tiles + graph, empty/loading states) while keeping its pages
and performance fixes. Jua now ships in the fresh asset
(`windows/assets/fonts/Jua-Latin.ttf`) and `Font=.\fonts\Jua-Latin.ttf` loads; Segoe UI
remains the fallback when that asset is absent. Still open: Material Symbols not
adopted (in-game uses Fork Awesome + shell vector icons), launcher light mode not
added, in-game four-theme combo kept without system-following, custom accent still
fixed swatches + custom picker, statistics per-effect cost (frame-history graph now
present), preset rename/duplicate/reorder, an in-menu log page, first-run walkthrough
and background-image port, a compact layout for narrow windows, typed slider values,
and ellipsis discipline on long labels.

## Hygiene and technical debt

- The Rust suite is green: 53 lib tests pass (up from 42 passed, 1 ignored at the
  time of writing), including new tests added with the 2026-12-14 pass. The old
  `Shaders/Color.fx` failure was the test comparing a Windows backslash path against a
  slash string, not a staging bug.
- No automated test covers a live overlay frame capture path (GPU + live client needed).
  The offscreen `prismshade_overlay_manual` / `prismshade_color_ring` controls cover the
  paired shared ring, raw pass, manual post-FX chain and idle reuse without Roblox. The
  depth probe, the recorder and the colour scaler do have tests.
- `tools/stage-test-kit.ps1` is still run by hand between builds. Every packaging
  script copies the kit, so a stale staging folder can ship a stale binary — that is
  exactly how the depth stub went out with two exports missing.
- The Ansel installer section has never been run on a clean machine without NVIDIA's
  own copy of the folder.
- `stop_session` posts `WM_CLOSE` to the controller and overlay. The depth host's
  lifetime after Stop has not been verified in a session that outlives the game.
- Build outputs under `out/` are not tracked and not reproducible from a clean clone
  without the MSVC SDK, the Windows SDK signing tools, NSIS and Node.
## Where the overlay stands

**Historical:** the overlay and its renderer were pinned at `109d5cf` (21 Nov), the
last build whose window and input rules were known good, after two days of changes
made the menu flicker, hide and stop appearing. That pin was reverted rather than
patched further. The live overlay has since moved well past that commit, including
the 2026-12-14 performance pass (high-resolution timer pacing, paired depth, cached
Win32 state, rate-limited diagnostics, no unconditional RT clear).

Everything above it is current: depth pill, inline combos, transparent-menu switch,
quality enhancer, close-Roblox toggle, Post processing, GPU line on Statistics,
installer components page with the Ansel option, upgrade clean-up, self-healing stale
overlays, payload hashing.

Support kept on the overlay: capture exclusion (`WDA_EXCLUDEFROMCAPTURE`) only while
our own capture (window or desktop fallback) is active, so normal sessions stay
capturable (Snipping Tool, PrintScreen, display capture and screenshare show the
shader output and menu); `CAPTURE overlay-excluded=0/1` logs the state, and
`DesktopCapture` saves/restores the previous affinity instead of forcing `WDA_NONE`.
Known limitation: window/game capture of the Roblox window still sees the raw game
because the overlay is a separate top-level window; full-screen/display capture and
direct overlay-window capture (if listed) show the shaders. ReShade screenshot path
is fixed to `[SCREENSHOT] SavePath=%USERPROFILE%\Pictures\PrismShade` (not the
ignored `ScreenshotPath`); ReShade's default screenshot key is PrintScreen. Also
kept: a one-pixel black stand-in so the menu has a frame to draw into, the recorder's
capture rate, the depth wait (MXAO), and the FRAME line (client, swap, DPI, monitor,
draw cost).

Redesigning that window and input layer properly is its own piece of work: it has to
be designed against Windows.Graphics.Capture and the click-through requirement, not
adjusted one gate at a time.

## Where effects live, and what an uninstall may touch

Every effect a person installs or imports lives in
`%LOCALAPPDATA%\PrismShade\user-effects`. The kit is disposable: an update replaces
it, and nothing in it belongs to the person.

- The catalog installer writes `user-effects\Shaders\...`, `Textures\...` and
  `Licenses\...`. **Import .fx** writes loose `.fx`/`.fxh` files at the folder's root.
- **Current host:** the own engine reads `PrismShadeEngine.ini` (not ReShade.ini) and
  resolves each search-path key against the config folder; the launcher writes single
  unquoted globs (`.\prismshade-shaders\Shaders\**`,
  `.\prismshade-shaders\Textures\**`) and the controller mirrors `user-effects` into
  the kit search tree. The old ReShade error-123 note below is historical.
- (Historical) This ReShade resolves `EffectSearchPaths` and `TextureSearchPaths` as
  **one glob** each. The two-entry form (`...\Shaders\**;...\user-effects\**`) failed as
  a single path with error 123. Current defaults repair both settings to a single
  unquoted glob (`.\reshade-shaders\Shaders\**`,
  `.\reshade-shaders\Textures\**`) in the launcher, controller and kit installer, with
  errors 123 and missing-texture errors at zero in the live check. The controller still
  mirrors `user-effects` into the kit so one glob finds everything.
- The controller mirrors `user-effects\Shaders` to `kit\reshade-shaders\Shaders\User`
  and `user-effects\Textures` to `...\Textures\User`, and loose files to
  `...\Shaders\Imported`, once per session. Files are **hard-linked** where the
  volumes agree - no copy, no extra disk - and copied otherwise. Deleted effects are
  pruned from the mirror, so a search path never lists a file that no longer exists.
  Removing the kit removes only the links.
- An upgrade deletes the kit before the launcher runs, so the installer moves the old
  `kit\reshade-shaders` to `%LOCALAPPDATA%\PrismShade\pending-effects`. The launcher
  moves everything the payload did not ship into `user-effects`, then deletes the
  staging folder. `PrismShade.exe --extract-kit <real kit folder>` does the same, which
  is how that path is tested without opening a window.
- The uninstaller has a page listing the count of installed effects with two boxes,
  both on by default: keep them, and write a copy to `Documents\PrismShade Effects`.
  The copy is written before anything is removed; unticking Keep deletes the folder
  afterwards. A silent uninstall (`/S`) keeps the folder and writes no copy.
- The installer and uninstaller delete `...\PrismShade\kit` and `...\PrismShade\Logs`
  only. `user-effects` and the Documents copy are never removed by a wipe.

## Depth follows the frame when the output is scaled

**Superseded by paired depth.** The capture path used to present colour one frame
after the depth published for it. `MSOverlayRender` compensated by holding the
previous client depth beside the attachment while scaled; that held-depth description
is history.

Current design pairs depth with the colour frame in the stub: the pair attempt runs
once per presented frame, locks the slot first, copies depth into the slot, then
copies colour only if depth succeeded. Failure releases the key without advancing or
publishing the slot. Client colour never falls back to live shared depth; paired depth
only, the draw uses `pairedDepthSrv_` for client colour regardless of legacy
shared-depth readiness, and a zero `pairedDepthHandle` clears the binding. Frame
generation refinement keeps previous depth through `depthKeepState_` for interpolated
presents; the no-depth draw keeps a cleared far plane. Output scaling is sharpen-only
at the game window's resolution: `resize` keeps the swapchain/window at client size
and turns on the 5-tap sharpen pass when requested `outputHeight` exceeds window
is non-zero (p1080 or p1440 both enable the sharpen at the window's native resolution;
off/0 disables it), with colour and depth resampled together at the same UVs into `outputDepth_`
(same size as colour / ReShade DEPTH) and `read_frame` depth dimensions matching
colour. Upscale (5-tap unsharp) and downscale (4-tap box) branches remain mutually
exclusive; the 2026-12-14 pass did not live-measure frame generation or sharpen-only
output scaling (`outputHeight=0`, `frameGeneration=0`).

## Current after 2026-12-14 performance fix pass

Resolved or improved (see `docs/re/2026-11-22-performance-audit.md` for the audit and
`docs/re/2026-11-22-hardening-summary.md` for log sealing):

- Overlay pacing and Win32 churn: bridge reader waits on stopped+timer with a
  high-resolution waitable timer; refresh interval is set on all colour paths so
  display pacing no longer draws and `Present(0,0)`s every pass; `drawRegardless`
  includes editing/menu open. `PRISMSHADE_UI_SCALE` only on change, alignment only
  when needed and invalidated by `WM_*` display/DPI/move/size/DWM messages, target
  window poll ~200 ms, hotkey poll ~60 Hz, and `GetClientRect`/DPI are log-only inside
  the 1 Hz block.
- Overlay render: unconditional full-frame RT clear removed; refine frame generation
  only creates/copies/binds `previousColor_` when enabled, with format/size checks and
  lazy ensure (`ensure_previous_color` does not clobber `lastResult_`); `presented_` set
  only on a successful `Present`; paired depth only for client colour, and the draw's
  depth binding is `pairedDepthSrv_` for client colour regardless of legacy shared-depth
  readiness; stale paired pointers are reset on generation/session change and key-busy
  imports; capture-fallback shared-depth held/driver block only when not client colour.
  Output scaling is sharpen-only at the game window's resolution: `resize` keeps the
  swapchain/window at client size and enables the 5-tap sharpen pass when requested
  `outputHeight` is non-zero (p1080 or p1440 both enable the sharpen at the window's
  native resolution; off/0 disables it), removing the 1.78× ReShade effect pixel cost,
  oversize overlay composition, 2560×1440 → 1080p Present stretch and menu UI rescale.
  `set_source_size` is recomputed at the end of `resize` so stale scale flags clear;
  colour and depth are resampled together at the same UVs into `outputDepth_` (same
  size as colour / ReShade `DEPTH`); recording `read_frame` depth dimensions match
  colour under output height; `PRISMSHADE_UI_SCALE` is derived from the renderer's
  actual `present_size` and normally cleared (the add-on falls back to 1.0).
- Stub: one pair attempt per presented frame with slot locked first and publish only
  on depth+colour success; original frame-depth predicate order kept (the
  published-view short-circuit was reverted: alternating views need the original
  downsize-counter semantics); live `gpu_copy_colour` early-returns unless ring want
  pending; MSAA resolve SRV/RTV cached by source/target and released on
  device/change/teardown.
- Diagnostics: `BRIDGE` GPU handle and `DEPTH` status/source log at most 1 Hz in steady
  state (state changes immediate, all fields/transitions kept).
- Startup/efficiency: `SkipLoadingDisabledEffects=1` default in `ReShade.ini` and
  payload; the controller defaults template also writes `SkipLoadingDisabledEffects=1`
  and inserts missing search paths under `[GENERAL]`; Home has an explicit "Load
  installed effect library" control that writes `0` and reloads next frame. Live startup
  compiled 1-8 active effects (~1-2 s) instead of 653 (74 s). Menu maps, effect-list
  clipper, uniform-definition cache, async duplicate scan (worker wrapped in try/catch
  so a filesystem failure ends the scan without terminating the overlay), preset/DLSS5
  caches and cached depth-view binding (reset on reload/absent view) reduce churn.
- Logging: `MSLogCrypto::LogSealer` seals append-only with per-file creation-identity
  and offset tracking, 8 MiB chunks and 64 MiB `.plog` rotation to `.plog.1`; controller
  500 ms thread and startup use it (startup append-seals to avoid racing live writers)
  and exit seals remaining data. Only closed plaintext logs are deleted; a log another
  writer still holds open is left sealed in place so truncation cannot lose appends.
  Live `ReShade.plog` stayed ~10 KB in a 20 s session (previously ~627 MB in 18 min).
- Launcher/loader: payload single unquoted search paths; controller defaults repair
  both search paths as single globs and insert missing keys under `[GENERAL]`;
  ReShade.ini/ReShade2.ini/Session.ini no longer restored, only PresetPath, and the
  payload prefers the stored user preset and validates `PresetPath` exists (falling
  back to `PrismShadePreset.ini`); adaptive depth supervisor; overlay process name via
  Mutex (the processes refresher rechecks the name each cycle instead of pinning the
  first fallback); kit LogCache; offsets update waits for bridge+armed with at most two
  dump attempts; bring-up handoff writes swapchain pointer so patchom reuses it
  (`PATCHOM swapchain reused=1`, live patchom 1328 ms), plus fast committed
  `MEM_PRIVATE` table scan with counters and 6 GiB caps.
- Screenshot/capture: overlay startup no longer sets `WDA_EXCLUDEFROMCAPTURE`; exclusion
  is applied only while our own capture is active (`set_capture_exclusion(capture.active())`,
  logged `CAPTURE overlay-excluded=0/1`) and `DesktopCapture` saves/restores the previous
  affinity; normal sessions stay capturable. ReShade screenshot path fixed to
  `[SCREENSHOT] SavePath` (default PrintScreen). Known limitation: window/game capture of
  the Roblox window still sees raw game because the overlay is a separate top-level
  window; full-screen/display capture and direct overlay window capture (if listed) show
  shaders.
- Font: `Jua-Latin.ttf` now ships in `windows/assets/fonts` so the config loads it.
- Desktop capture fallback poll 2 ms → 8 ms.

Still open:

- Game-upscaler-owned depth (when a game or upscaler replaces the depth buffer) is not
  handled; paired depth depends on the client path publishing it.
- RTGI shader X3020 remains a shader-side failure; not fixed by the overlay pass.
- Frame generation was not live-verified (`frameGeneration=0`), and sharpen-only
  output scaling was not live-measured (`outputHeight=0`); both need a config with
  them enabled.
- Cache pruning is not implemented; caches grow until their owning folder is cleaned.
- The overlay frame path still has no automated test (GPU + live capture needed).
- The old non-performance items above remain open, including menu clipping reports
  needing a live sample and the unsigned installer.

Live evidence from the pass: `SYNC depth=colour=120/s seen=120/s lag-binds=0 src=present`;
`present=119-120fps`, draw 0.4-0.5 ms; overlay/launcher/injector CPU lower; GPU overlay
~28-30% versus ~41% before; 7 effects compiled in ~1 s; error123/missing textures/font
errors 0; `ReShade.plog` ~10 KB; overlay log a few KB/min. Measurements cover only what
was run; no output-scale/frame-gen numbers are claimed.

### 10. Cold-start depth arming waits for the client swapchain

The launcher arms depth from `prismshade-injector.exe mapdisguised` followed by
`patchom`. Roblox creates its loading window before its D3D swapchain, so a launch
started immediately by the app found no swapchain in bring-up (`MANUALMAP section
bring-up no-chain`, `PATCHOM swapchain not-found`), left the stub Present hook
unarmed with a zero chain, and the overlay fell back to window capture with no
client depth (`depth pipe failed`, `COLOUR bridge=absent`). Restarting the app
against an already-warm client is why toggling output scale appeared to fix it;
the swapchain size itself was unchanged (1920x1080 in both modes).

`MSManualMap.cpp` now retries `manual_map_find_swapchain` in both
`manual_map_bringup_section` and `manual_map_patch_om` (60 attempts, 500 ms apart,
logged as `swapchain-wait`), and `patchom` only applies the Present tables once a
chain is resolved and returns non-zero otherwise. Verified on a cold launch from
the installer: the bridge came up live, `COLOUR stage=13`, `CAPTURE released:
client colour live`, `DEPTH source=shared`, `COLOUR source=client`.

The installer built by `tools/build-spoofed.ps1` also embeds the app-local VC++
runtime DLLs (`vcruntime140`, `vcruntime140_1`, `msvcp140`, `msvcp140_1`,
`msvcp140_2`) beside the kit binaries so a fresh tester machine needs no separate
redist.

## DLSS 5

The launcher has a DLSS 5 page that downloads the feeder (pinned SHA-256), the
neural runtime (release digest), and takes the two NVIDIA DLLs the person already
has. Install writes a journal of every file it touches; Remove restores it. The
in-game menu grows a DLSS 5 page only while `dlss5-feed.addon64` and
`DLSS5_Feed.fx` are in the kit, and carries the RTX 50 warning for every other
card. Nothing is bundled: the feeder and OptiScaler are other people's work, and
the NVIDIA runtimes are not redistributable.
