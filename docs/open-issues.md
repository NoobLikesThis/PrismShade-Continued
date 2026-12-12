# Open issues

Written 2026-11-22, after the spoofed build, the macOS theme port, the offline
renderer and the effects installer work. Everything here is **not fixed**, with what
is known about it and what it needs to be fixed properly. Nothing in this list is
closed by being mentioned; it is a work queue, not a changelog.

## Blocking — need a report from an affected machine

### 1. Scene depth falls behind; MXAO shows trailing ghosts

Seen on two machines, only with MXAO. The effect samples depth hardest, so it is the
one that shows a depth copy that missed its key.

Shipped: the key wait in `OverlayRender::draw` went from 2 ms to 6 ms, and the overlay
now counts both sides — `FRAME … depth=<frames> missed=<misses>`.

Needed: one `FRAME` line from a machine while the trails are visible. A `missed`
close to `depth` means the copy is losing the producer and the fix is in the
handshake; a small `missed` means depth is arriving and MXAO is doing something else.

### 2. The menu can be clipped, and then drifts

Reported with upscaling **off**, so the supersample revert did not address it (it was
reverted for its own reason, see 6). A menu laid out at one size and presented at
another, sliding slowly.

Shipped: `FRAME client=… swap=… dpi=… monitor=…` once a second when any of the four
changes.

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

### 5. Supersampling above the display size is reverted

Composing larger than the window and letting Windows present it down scales ReShade's
menu with the picture, because both are in one swapchain. A correct implementation
needs the menu on its own layer. Until then a request the display cannot hold leaves
the overlay on the game's own rect.

### 6. Frame generation is a cross-fade

It blends the previous frame at 0.5, capped at 2×. Not motion compensation; fast
motion shows a double image. Documented in the plan, stated in the UI.

### 7. The offline renderer resamples, it does not run effects

`prismshade-render.exe` decodes, resamples (box down / bilinear + unsharp up), encodes
and carries the depth sidecar. It cannot execute a ReShade `.ini`, because ReShade has
no offline entry point. The preset name is carried into `render.json` only.

### 8. `validated=0` with `shared=1`

The client's own depth surface is authoritative; the probe only ever validated a
reconstructed take. Expected, not a fault.

### 9. No hardware ray tracing

The capture path has no camera matrices and no geometry; only screen-space effects are
reachable. Hardware tracing would need in-client work.

## Parity with the macOS build

Recorded in `docs/ui-parity.md`, still open: Jua and Material Symbols in the in-game
menu, a light theme, a seed-colour picker, statistics page parity (per-effect cost and
frame history), preset rename/duplicate/reorder, an in-menu log page, a first-run
walkthrough, a compact layout for narrow windows, typed slider values, and ellipsis
discipline on long labels.

## Hygiene and technical debt

- The Rust suite is green (`cargo test --lib`: 42 passed, 1 ignored). The old
  `Shaders/Color.fx` failure was the test comparing a Windows backslash path against a
  slash string, not a staging bug.
- No automated test covers the overlay frame path: it needs a GPU and a live capture.
  The depth probe, the recorder and the colour scaler do have tests.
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

The overlay and its renderer are pinned at `109d5cf` (21 Nov), the last build whose
window and input rules were known good. Two days of changes to that file made the
menu flicker, hide, and finally stop appearing; they were reverted rather than
patched again.

Everything above it is current: depth pill, inline combos, transparent-menu switch,
quality enhancer, close-Roblox toggle, Post processing, GPU line on Statistics,
installer components page with the Ansel option, upgrade clean-up, self-healing stale
overlays, payload hashing.

Kept on the pinned overlay, because they are support rather than window rules:
`WDA_EXCLUDEFROMCAPTURE` so the capture is not throttled by our own window, a
one-pixel black stand-in so the menu has a frame to draw into, the recorder's capture
rate, the 6 ms depth wait (MXAO), and the FRAME line (client, swap, DPI, monitor,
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
- This ReShade resolves `EffectSearchPaths` as **one glob**. Its log showed the
  two-entry form (`...\Shaders\**;...\user-effects\**`) failing as a single path with
  error 123, so `ReShade.ini` keeps the kit's original
  `EffectSearchPaths=.\reshade-shaders\Shaders\**`.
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

The capture path presents colour one frame after the client published the depth
that belongs to it, and output scaling makes that visible: a depth-reading effect
(a rim light, an AO pass) draws against the next frame and sits one edge off.

`MSOverlayRender` keeps the previous client depth beside the attachment. While the
output is scaled, the frame's depth and the view handed to effects and the add-on
are the previous frame's, so colour and depth are the same frame again. The first
frame after scaling starts has nothing to lag into, and uses the current depth.
The uploaded (non-shared) depth path keeps its behaviour.

## DLSS 5

The launcher has a DLSS 5 page that downloads the feeder (pinned SHA-256), the
neural runtime (release digest), and takes the two NVIDIA DLLs the person already
has. Install writes a journal of every file it touches; Remove restores it. The
in-game menu grows a DLSS 5 page only while `dlss5-feed.addon64` and
`DLSS5_Feed.fx` are in the kit, and carries the RTX 50 warning for every other
card. Nothing is bundled: the feeder and OptiScaler are other people's work, and
the NVIDIA runtimes are not redistributable.

## Depth/colour pairing (open, 2026-12-12)

Geometry is fixed: the shared depth is published at the drawable's size with the
scene at the top-left (DEPTH 1920x1080 against a 1920x1080 colour frame,
age=0ms, lag-binds=0, ahead=0 in every take).

Temporal pairing is NOT confirmed. The record's tag lane (the writer's publish
counter, carried through records' reserved field) reads 1 in every measured
take, with no failure tags, and the reader holds one surface (slots=1, h1=0).
So shared_depth_publish succeeds once and is never reached again: the
overlay samples one surface while the client writes it.

Ruled out: the consumer's keyed-mutex pair (acquire at MSOverlayRender.cpp:1082,
release at :1157) - straight-line code between them, no early return.

Next probe: log `best` and `candidatesCollected` at MSDepthCapture.cpp:637
(`if (candidatesCollected && now - lastCopy >= 100)`). If the site is reached
with a non-null `best`, the acquire path is at fault; if not, the candidate
collection gate (`collecting`, MSDepthCapture.cpp:580/698).

Related: MSSharedDepth alternates two surfaces on a publish counter; the reader
(MSOverlayRender) caches surfaces by handle. Both are on main but unproven
end-to-end.

## Depth pairing: two Present hooks (2026-12-12, later)

The attempt tag stayed at 1 even after adding no-best (0x80000000) and guard
(0x40000000) tags, so the depth detour stops doing work after the first frame
while the depth host keeps forwarding the stale record.

New suspect: the Present entry has two owners. `patchom` installs the stub's
own Present relay (MSManualMap.cpp:238 "Present hook claims a trampoline slot",
:457 "present relay"), and the runtime's MinHook detour (MSDepthCapture.cpp)
wants the same entry. Whichever installs second can bypass the other, which
matches exactly one publish followed by silence.

Next step: confirm the overlap - patch the OM route only (no Present relay) and
see whether the runtime's capture then runs for the whole session (tag climbs,
two handles appear). If it does, the fix is to keep Present single-owner: the
runtime captures, the stub only patches the OM bind.

## Depth pairing: Present bisect run (2026-12-12, later still)

Ran the OM-only bisect with the existing isolate switch `PRISMSHADE_SKIP_PRESENT=1`
on a fresh client: `PATCHOM present export-missing` (Present hook not installed),
OM slot 33 patched (`ok=1`). The record tag still read 1 in all 1086 takes and
the reader still held slots=1.

That REFUTES the two-Present-owners theory: the stub's Present relay is not what
stops the capture. The remaining suspect is the capture lifecycle itself -
`enabled` is only cleared by `capture_stop()`, which the runtime exports as
`DxCacheClose`/`DxCacheEnd`; if the loader calls the end export after
mapping, capture stops right after the first frame. Next probe: tag the detour
entry with `enabled` (or log DxCacheEnd calls), one armed run.
