# Performance audit

Written 2026-11-22. What was measured, what it cost, and what changed. See
"Current after 2026-12-14 performance fix pass" at the end for changes that supersede
some statements below; historical findings are kept as written.

## Launcher

The window polls four things on timers: the session (1.5 s), the kit (4 s), the
Roblox install (6 s) and the offsets cache (6 s). Two of those ran something
expensive every tick.

### Process snapshots - measured

`processes::snapshot` enumerates every process on the machine. On this box, with
about four hundred running:

```
raw name-only pass     10.8 ms per call
raw full snapshot      11.9 ms per call
```

Resolving every image path was not the cost - the enumeration is. Nor was the cache
the answer: sharing one snapshot for 750 ms took a call from 11.9 ms to 0.57 ms, but
somebody still paid the 11 ms whenever that window expired, on a command thread.

So the enumeration moved off the callers entirely. One background thread takes a
snapshot every 900 ms; every caller - the session poll, the Roblox poll, the boot
wait, the page mounts - reads the last one.

```
snapshot from the cache   10 ns per call
watching from the cache    9 ns per call      (was 10.8 ms per boot-wait second)
```

Nothing on the UI thread enumerates processes any more. The cost is one background
thread waking a little more than once a second, which is what a status poll is.

The exe path is still resolved, but only for the handful of processes whose name is
in question (`overlay_name`, `eurotrucks2.exe`), which is what tells our overlay
apart from a game that happens to share its name.

### ReShade.log - measured

`kit::inspect` read the whole of `ReShade.log` to find two start-up lines, every
four seconds, for the life of an install. A log a few megabytes long was a few
megabytes of I/O per tick for a string that appears in its first kilobyte. It reads
the last 64 KB now (`logs::tail_text`, which already existed for the injector log).

### Overlay, per frame

**Historical:** this audit originally stated there was no allocation or filesystem
call in the frame path and resources were created once in `initialize` and re-created
only on resize. That was contradicted later: the overlay did per-pass Win32/environment
churn, an unconditional full-frame RT clear, per-pass frame-generation work even when
disabled, and repeated state/present work on skipped display-pacing passes. The
2026-12-14 pass (below) records the current state and fixes. Three things were worth
changing at the time:

- **The depth probe** short-circuits after one successful verification
  (`if (verified_) return true`), so it costs nothing once depth is confirmed. While
  unverified it runs at most every 40 ms, not every frame.
- **The 32-band depth pass** exists so ReShade's Generic Depth add-on notices the
  draw as a depth user. It ran unconditionally when no depth had been copied - but
  with effects on there is no depth attachment bound, so the bands were 32 viewport
  changes and 32 draw calls for a single frame of pixels. They now run only when a
  depth attachment is actually bound.
- **Recording** is the only path that reads pixels back to the CPU, and only while
  the Record switch is on.

## What is left

- The refresher thread wakes every 900 ms and costs ~11 ms of a core while it runs.
  Nothing depends on that number: it is off the UI thread by design.
- `start_session` takes one snapshot on a blocking thread (correct - it must not
  block the UI thread), and the window draws while it waits.
- The effect library is 100 MB of `.fx` files on disk. It is read by ReShade, not by
  us; nothing in the launcher walks it.

## How to reproduce

```
cd launcher/src-tauri
cargo test --release bench_snapshot -- --ignored --nocapture
```

## Current after 2026-12-14 performance fix pass

Findings that supersede parts of this audit:

- **Overlay frame path.** The bridge reader waits on stopped+timer using a
  high-resolution waitable timer. `BRIDGE` GPU-handle and `DEPTH` status/source logs
  are rate-limited to at most 1 Hz in steady state (state changes and all fields kept).
  Thumbnail fallback reads are skipped while GPU shared depth is live. Refresh interval
  is set on all colour paths so display pacing no longer draws and `Present(0,0)`s on
  skipped passes; `drawRegardless` includes editing/menuOpen. Win32 and environment
  state is cached (`PRISMSHADE_UI_SCALE` re-read on change, alignment only when needed
  and invalidated by `WM_*` display/DPI/move/size/DWM messages, target-window poll
  ~200 ms, hotkey poll ~60 Hz, log-only `GetClientRect`/DPI inside the 1 Hz block). The
  unconditional full-frame RT clear is removed. Refine frame generation creates,
  copies and binds `previousColor_` only when `frameGeneration_` is enabled, checks
  format/size, ensures lazily (`ensure_previous_color` does not clobber `lastResult_`),
  and interpolated present keeps previous depth via `depthKeepState_`; `presented_` is
  set only on a successful `Present`. Upscale (5-tap unsharp) and downscale (4-tap box)
  branches are mutually exclusive. Output scaling is sharpen-only at the game window's
  resolution: `MSOverlayRender::resize` keeps the swapchain and window at the client
  size and turns on the existing 5-tap sharpening pass when requested `outputHeight`
  is non-zero (p1080 or p1440 both enable the 5-tap sharpen at the window's native
  resolution; 0/off disables it), removing the 1.78× ReShade
  effect pixel cost, oversize overlay composition, 2560×1440 → 1080p Present stretch
  and menu UI rescale. `set_source_size` is recomputed at the end of `resize`, clearing
  stale scale flags; colour and depth are resampled together at the same UVs into
  `outputDepth_` (same size as colour / ReShade DEPTH), and recording `read_frame`
  depth dimensions match colour under output height. `PRISMSHADE_UI_SCALE` is derived
  from the renderer's actual `present_size` and normally cleared (the add-on falls back
  to 1.0). Client colour uses paired depth only and never falls back to live shared
  depth; `depthBinding` uses `pairedDepthSrv_` for client colour regardless of legacy
  shared-depth readiness; a zero `pairedDepthHandle` clears the paired pointers and
  stale paired pointers are reset on generation/session change and on a key-busy
  import. No-depth draw keeps a cleared far plane; the capture-fallback shared-depth
  held/driver block runs only when not client colour and treats plain-shared depth as
  held without a key wait.
- **Stub.** One pair attempt per presented frame (`attemptedPresents` marker), slot
  locked first, depth copied then colour only if depth succeeded (stage 13 success,
  stage 14 failure, key released, slot not advanced or published on failure).
  `DxCacheOmRecord` keeps the original frame-depth predicate order (the published-view
  short-circuit was reverted: alternating views need the original downsize-counter
  semantics). Live `gpu_copy_colour` early-returns unless ring want pending. MSAA
  resolve SRV/RTV are cached by source and target and released on device change or
  teardown.
- **Startup.** `SkipLoadingDisabledEffects=1` is the default in `ReShade.ini`,
  `client/ReShade.ini`, payload config, installer and `verify_distribution.py`, and the
  controller defaults template also writes it; the add-on no longer forces `0`. The
  controller defaults template inserts missing `EffectSearchPaths`/`TextureSearchPaths`
  under `[GENERAL]` and repairs both as single unquoted globs. Home has an explicit
  "Load installed effect library" control while skip-loading is active, writing `0`
  through runtime config and calling `reload_effect_next_frame(nullptr)`. A live
  startup compiled 1-8 active effects (~1-2 s) instead of 653 (74 s).
- **Menu.** Effect-list order/index/copy/listed maps are precomputed in cached
  `FrameData`; the list is O(n) with `ImGuiListClipper` for collapsed rows and an
  unclipped path for expanded rows. Uniform definitions cache for 250 ms and
  invalidate on reload/preset change; duplicate scan runs on an async worker joined on
  shutdown (wrapped in try/catch so a filesystem failure ends the scan without
  terminating the overlay); `current_preset_path` caches 500 ms and `dlss5_installed`
  1 s; `MSEffectFiles` duplicate/scan uses hash sets/maps; `bind_overlay_depth` caches
  the last shared-depth view binding and resets it on reload or an absent shared view.
- **Logging.** `MSLogCrypto` has incremental append-only `LogSealer` with per-file
  creation-identity and offset tracking, 8 MiB chunks and 64 MiB `.plog` rotation to
  `.plog.1` (LogView reads `.plog`). The controller's 500 ms thread uses it (no
  re-encrypting the same bytes, no truncating open logs); startup append-seals to avoid
  racing live depth logs, and exit seals remaining data. Only closed plaintext logs are
  deleted: a log another writer still holds open is left sealed in place so truncation
  cannot lose appends. `ReShade.plog` stayed ~10 KB in a 20 s live session versus
  ~627 MB in 18 min before.
- **Launcher and loader.** Launcher payload config writes single unquoted search paths;
  never preserves/restores `ReShade.ini`/`ReShade2.ini`/`Session.ini`, keeps the last
  chosen `PresetPath` via `presets\preset-path.txt` or the old store, prefers the stored
  user preset and validates it exists, falling back to `PrismShadePreset.ini`. Depth
  supervisor polls adaptively (2 s idle, 500 ms active, reused `sysinfo::System`);
  overlay process name updated via `Mutex` and the processes refresher rechecks the
  name each cycle instead of pinning the first fallback; kit `LogCache` avoids
  re-reading unchanged `ReShade.log`; settings parse once; offsets update waits for
  bridge+armed with at most two dump attempts. Loader bring-up handoff
  `%TEMP%\prismshade-bridge-<pid>.txt` adds a third token (swapchain pointer, 0 when
  none) with the first two unchanged; patchom reuses and validates it (`PATCHOM
  swapchain reused=1` live, skipping a duplicate multi-GB scan) and its fast table-scan
  pass covers committed writable `MEM_PRIVATE` regions (live: 473,309,184 bytes, 356
  regions, 1 found; fallback full scan unchanged), with byte counters and 6 GiB caps.
  Live patchom elapsed 1328 ms.
- **Capture/screenshot.** Overlay startup no longer sets `WDA_EXCLUDEFROMCAPTURE`;
  normal sessions stay capturable so Snipping Tool/PrintScreen/display capture/
  screenshare show shader output and the menu. The overlay is excluded only while our
  own capture (window or desktop fallback) is active:
  `set_capture_exclusion(capture.active())` logs `CAPTURE overlay-excluded=0/1`, and
  `DesktopCapture` saves/restores the previous affinity instead of forcing `WDA_NONE`.
  Known limitation: window/game capture of the Roblox window still sees raw game because
  the overlay is a separate top-level window; full-screen/display capture and direct
  overlay-window capture (if listed) show the shaders. The host fixes ReShade's
  screenshot path to `[SCREENSHOT] SavePath=%USERPROFILE%\Pictures\PrismShade` (the
  previously ignored `ScreenshotPath` key is fixed); ReShade's default screenshot key
  is PrintScreen.
- **Capture fallback.** Desktop capture `kPollMilliseconds` 2 → 8 (~125 wakeups/s).
- **Font asset.** `build-spoofed` now ships `windows/assets/fonts/Jua-Latin.ttf` so
  `Font=.\fonts\Jua-Latin.ttf` loads.
- **Tests.** The Rust suite passes with 53 lib tests, including new tests for the
  launcher/settings/loader-adjacent changes (e.g. preset-path persistence, search-path
  repair, adaptive supervisor and offsets update).

Live evidence from the pass: `SYNC depth=colour=120/s seen=120/s lag-binds=0 src=present`;
`present=119-120fps`, draw 0.4-0.5 ms; overlay/launcher/injector CPU lower; overlay GPU
~28-30% versus ~41% before; 7 startup effects compiled in ~1 s; error123, missing
textures and font errors 0; `ReShade.plog` ~10 KB; overlay log a few KB/min.

Not verified live this pass: sharpen-only output scaling (`outputHeight=0`) and frame
generation (`frameGeneration=0`) had no live measurements. Still open: game-upscaler-owned
depth, RTGI shader X3020, frame-gen live re-check, output-scale live check, cache pruning
(not implemented), and the absence of an automated overlay frame-path test.
