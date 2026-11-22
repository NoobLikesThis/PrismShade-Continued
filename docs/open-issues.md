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

- `shaders::collection_tests::stages_selected_effects_headers_textures_and_licenses_without_extra_effects`
  fails on `Shaders/Color.fx`. Pre-existing, untouched by this pass, and the only
  failing Rust test.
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
