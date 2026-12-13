# PrismShade — state of play, 2026-12-13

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
- `%TEMP%\ps-depth-diag.txt` and the supervisor log are the two files to ask a
  tester for.

## Where the code is

- `main` @ `d54c4a2` (latest). Kit build: `out/spoofed/…`, setup in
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
