# Client colour, delivered beside depth (2026-12-02)

Live on Roblox `version-a6be0dc9d0dd480e` (749, PE stamp `d9a40754`), overlay
`bad87e4`-era menu code, colour hooks added on top.

## The producer

The depth stub already runs on the client's render thread from the host's
slot-33 write (`DxCacheOmRecord`).  The same call that publishes the frame's
depth carries the frame's **first render target**, so the colour copy is taken
there, after the depth handoff, on the same client frame:

- the target is this build's `R10G10B10A2_UNORM`, 4x multisampled, 1920x1080;
- `ResolveSubresource` lands it in a single-sample shared surface of the same
  format (a plain `CopyResource` would be refused for MSAA);
- the copy starts two seconds after the first frame bind, so start-up
  deserialisation is never inside it;
- only the immediate context carries the copy: the keyed-mutex pair around a
  deferred command list would release the key before the copy executed.

## Two slots, key 0 in and out

One shared surface with a key handoff (producer releases 1, consumer takes 1 and
returns 0) is throttled by the consumer: the producer cannot start the next copy
until the overlay has taken the previous one.  Measured: depth 357/s, colour
34/s.

Two alternating shared surfaces, both using **key 0 for acquire and release**,
behave as a plain lock:

- the producer locks the free slot, resolves into it, unlocks it, publishes
  `handle + frame`, then switches;
- the overlay locks whichever handle the client just published, copies it into
  its own texture, unlocks, and never holds the slot the producer is writing.

Result on the same session: `depth-rate=358/s colour-rate=358/s`, then
360/360, 363/363 â€” every client frame carries a colour copy.  A rare `stage=6`
is one frame skipped because the overlay still held that slot; the next frame
continues in lockstep.

## Frame identity and the proof line

The colour handoff publishes `gGpuFrames`, the same counter the depth handoff
wrote a moment earlier in the same bind, so **colour frame == depth frame by
construction**.  `ALIGN`/`SYNC` is logged once a second:

```
SYNC depth=2424 colour=1706 depth-rate=358/s colour-rate=358/s
SYNC depth=2790 colour=2072 depth-rate=360/s colour-rate=360/s
```

The absolute counters differ because colour started later (two-second arm); the
slopes are the two delivery rates and they match.

## Consumer

- `MSOverlayFeed::receive_bridge` reads the colour block beside the depth
  handoff (handle, width, height, frame, format, seen, stage, depth-at-copy,
  sync pair), logs a stage change, and publishes a `ColorFrame`.
- `OverlayRender::import_color` keeps two opened shared surfaces and locks the
  published one; key 0 both ways, `validate` accepts equal keys as a lock.
- The overlay prefers client colour over window capture; when it goes stale for
  a second the capture restarts on its own (`startable` refuses while fresh).

## Where it lives

```
windows/bridge/MSBridgeLayout.h        colour block at 0x1DC0..0x1E10
windows/stub/MSDepthStub.cpp           gpu_copy_colour, two slots, stage notes
windows/overlay/MSOverlayFeed.cpp      bridge read, ColorFrame, SYNC line
windows/overlay/MSOverlayRender.cpp    two-slot import, R10G10B10A2 support
windows/transport/MSWindowsFrame.cpp   equal-key lock accepted
```

Formats accepted by the producer: `R8G8B8A8_UNORM`, `B8G8R8A8_UNORM`,
`R10G10B10A2_UNORM`.  Anything else (HDR float, SRGB swapchain) is refused with
`stage=4` and the session stays on window capture.

## 2026-12-03 - MV's route finished: colour copied at Present

The composited-target route above was the interim.  MV's shape is now live and
survives: the client's own `IDXGISwapChain` table slot 8 is patched in dxgi's
read-only data, and the copied frame is the **presented back buffer**, not the
composited target.

### Install

`manual_map_patch_om` (`windows/loaders/MSManualMap.cpp`):

```text
find_present_tables   slot[8] == client dxgi base + probe_local_present_rva()
                      (0x84c0 on this Windows build; measured, never guessed)
seed write            bridge, bytes, original OM, 0, originalPresent
slot 33 write         the depth body, as before
apply_present_tables  four read-only swapchain tables, 8 bytes each
```

Order is find -> seed -> apply, so the hook can never go live with a zero
`originalPresent` behind it (that answers `E_FAIL` on the next Present).

### The crash, and what caused it

Every attempt that created the shared ring **inside Present** ended the client
within one frame, with no minidump and no log line.  A forward-only hook on the
same four tables ran 25 s untouched, so the table write and the forward were
never the problem.  The rule that came out of it:

- **nothing may be created inside Present.**  No `CreateTexture2D`, no
  `GetDevice`, no `GetImmediateContext`, no `SetMultithreadProtected`.  Present
  runs under dxgi's own locks; resource creation there is what killed it.
- the ring is created on the OM path (`gpu_copy_colour`), outside Present;
- the immediate context is **borrowed at the OM bind** (`context->AddRef()`),
  because that is the only place this image sees the client's own context;
- Present only does: `GetBuffer(GetCurrentBackBufferIndex())`, shape check,
  `AcquireSync(0,0)` -> `CopyResource` -> `ReleaseSync(0)` -> publish.

`ensure_function_table()` registers the mapped image's own `.pdata` with
`RtlAddFunctionTable` once.  Without it an exception inside our `__try` has no
unwind data and the process dies with `c0000409`
(`FAST_FAIL_STACK_COOKIE_CHECK_FAILURE`, `MISSING_GSFRAME`) in Roblox's own
frame.

### Ring selection

Three slots, and the Present body **scans** them instead of round-robin: the
slot the overlay is drawing from is skipped and a free one is used.  Round-robin
alone lost one publish in three to `stage=6` (measured 48-53/s against a 60 fps
client); with the scan it is a steady 60/s and `lag-binds` stays 0.

### Measured session

```text
COLOUR stage=13 seen=1920x1080 format=28 samples=1
DEPTH  source=shared 1920x1080
SYNC   depth=12576 colour=4071 depth-rate=183/s colour-rate=61/s lag-binds=0
FRAME  client=1920x1080 swap=1920x1080 draw=2.2ms present=84fps
```

`depth-rate` is three frame binds per presented frame, so 180/s is a 60 fps
client: colour matches the client's presented rate, and both handoffs carry the
same frame counter.

### Re-arm

`manual_map_patch_om(restore=true)` now puts the four Present slots back to the
seed's stored `originalPresent` as well as slot 33, so a stop cannot leave the
client pointing at a stub image that a later arm replaces.

## 2026-12-03 later - one producer, and the fps ceilings

Three separate things were capping the frame rate, all measured:

1. **Two producers into one ring.**  `gpu_copy_colour` (the composite fallback)
   kept publishing whenever Present had paused for 500 ms, and it wrote the same
   three surfaces at the start of every session.  The overlay therefore sampled
   a composite/present mix - the "not the present version" picture.  The stub now
   sets `gPresentColourArmed` on the very first entry to the Present body, and
   the composite path only *creates* the ring after that, never copies or
   publishes.  Ring creation stays outside Present, which is the one place it is
   safe.

2. **Sleep(1) is 15.6 ms.**  Without a 1 ms timer period, the overlay loop's
   `Sleep(1)` woke on the system tick and capped the whole overlay at ~64
   presents a second (measured 64 at 60 fps content, 20 under load).  The client
   colour branch yields with `Sleep(0)` again; Present paces the loop.

3. **The pacer thought every display was 60 Hz.**  `refresh_interval_seconds`
   was called with a null window at both sites, so it never reached
   `EnumDisplaySettings` and fell back to 1/60.  It is now called with the
   overlay window (measured `PACING refresh=165.00Hz` on this machine).
   The overlay swapchain also moved from bitblt `DISCARD`/2 buffers to
   `FLIP_DISCARD`/3 buffers: bitblt presents through a DWM copy and measured
   half the panel rate with 10.8 ms per Present; flip draws in 0.9-1.2 ms.

The overlay hands the colour key back **before** `Present`, not after: the hold
is now the draw submission (~1 ms) instead of a whole vsync interval, so the
client's copy never finds its slot busy.

### Evidence from one 20-second session

```text
stage11=0  stage13=1  stage5=0  stage6=0  stage15=0
SYNC ×20, lag-binds max=0 avg=0
SYNC depth=1780 colour=1658 depth-rate=61/s colour-rate=61/s lag-binds=0
FRAME draw=0.87-1.20ms present=84fps (60 fps client, 165 Hz panel pacing)
IMPORT calls=3544 ok=3544 busy=0
```

`stage11=0` is the important one: the composite target never publishes once
Present is armed, so the picture is the presented frame and nothing else.

## 2026-12-07 - the kit runs from memory, and the overlay's real costs

### Everything but files that must exist runs inside the launcher

`PrismShade.exe` carries the kit as a `.pskit` section and re-enters itself with
`--ps-run <image>` for each exe: the controller, the overlay and the depth host.
`launcher/src-tauri/src/ramhost.rs` maps the image (sections with RVA to file
offset translation, relocations, imports, TLS callbacks, per-section
protections) and calls its **entry point**. Arguments arrive through exported
`gHostArgumentCount` / `gHostArguments`, because the process command line is the
launcher's.

Extraction writes only what must be a file: every `.dll`, `PrismShade.addon`,
the `.ini` files, the `.fx` effects and `windows-kit.json` - measured 21 files,
zero executables.

### Four faults found by making it run

1. Calling the program's main directly skipped C-runtime init; function-local
   statics in `MSApiResolve.h` then never resolved (`kernel32()` returned 0
   while an inlined `GetModuleHandleW` call worked).
2. The same magic-static failure in `MSWindowCapture.cpp`'s WinRT lookup made
   window capture report "procedure not found" - the four statics there, in
   `MSAddonEntry.cpp`, `MSRecorder.cpp` and `MSExternalDepth.cpp` are now
   zero-initialised state.
3. `patchom` read the local context's vtable after releasing the context: a
   use-after-free that faulted intermittently.
4. The control pipe compares peer image names; hosted, both peers are the
   launcher, so the check now accepts it.

Verified on a live client: hosted controller -> hosted overlay ->
`CAPTURE mode=automatic supported=1` -> `STATUS Rendering`; `DEPTH source=shared`,
`COLOUR SOURCE present`, 120/120 with `lag-binds=0`.

### What the overlay actually costs, measured at a 120 fps client

```
draw=2.4-2.8ms   PRESENT=2.1-2.5ms   IMPORTMS=0.10ms
present=120 = capture=120 = colour-rate=120   seen=120   lag-binds=0
```

- Imports are now 1:1 with frames (were 250/s for 120 frames).
- At a 240 fps client the effect pass inflates to 7-9 ms while the game holds
  the GPU, which is what caps the overlay at ~124 there - the handoff itself
  (import + Present) stays under 4 ms. Effects off on the same client: draw 1.7
  ms, overlay 85-98 fps.
- A panel-rate draw cap and the flip-model swapchain were both measured and
  dropped: the cap saved nothing once the pass is GPU-bound, and flip measured
  identical (120/120, PRESENT 2.3-2.8 ms).

## 2026-12-07 - Home key, and what Ansel actually needs

### Home

The input chord (`Ctrl+Home` by default) switched the overlay into editing and
then called `SetForegroundWindow`, which Windows refuses unless the caller
already owns the foreground - the overlay's own log showed
`SetForegroundWindow returned=0`.  The window went editable but never focused,
so `Home` went to the game and ReShade's menu never opened.  `switch_input` now
attaches to the foreground thread's input queue for the call
(`take_foreground`).

### Ansel

MV's host dumps carry `NvCamera64.dll` and its own messages - `AnselSDK DLL
found in process`, `Loaded App: "%ls.exe"` - so Ansel's filters are applied by
NvCamera inside the host process, and the host integrates `AnselSDK64.dll`.

Two things gate it, and only one is ours:

1. **The image name.** Measured: rewriting the PEB `ImagePathName` to
   `eurotrucks2.exe` succeeds (`image name rewrote ... -> ...`) but
   `GetModuleFileName` inside the hosted overlay still reports `PrismShade.exe`,
   because it reads the loader's module list, not the PEB string.  NVIDIA's
   per-game arming is keyed on the process image, so a hosted process cannot
   present as another image from user mode.
2. **The SDK integration.** Our overlay never loads `AnselSDK64.dll`; MV's
   host does.

So Ansel needs a real `eurotrucks2.exe` image on disk (the user vetoed that),
and the SDK wiring on top.  Without the file, Ansel cannot arm, whatever the
packing.
