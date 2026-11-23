# PrismShade audit, consolidated
Generated from reports/audit/*.md. Each section is one auditor's report, unedited.


---

## 01-overlay-depth-colour

# Audit 01 — Overlay host and bridge: shared depth adoption, colour lane, frame generation, supersampling, pacing

Read-only audit. Nothing was edited, built, or run.

## Scope

| Item | Path |
|---|---|
| Overlay rendering | `windows/overlay/MSOverlayRender.cpp`, `MSOverlayRender.h` |
| Overlay feed | `windows/overlay/MSOverlayFeed.cpp`, `MSOverlayFeed.h` |
| Render loop / window | `windows/overlay/MSWindowsOverlay.cpp`, `MSOverlayWindow.cpp`, `MSOverlayCapture.cpp` |
| Pacing | `windows/overlay/MSFramePacer.h` |
| Capture sources | `windows/overlay/MSWindowCapture.cpp`, `MSDesktopCapture.cpp` |
| Recorder readback | `windows/overlay/MSRecorder.cpp`, `MSRecorder.h` |
| Bridge producers | `windows/bridge/MSSharedDepth.cpp`, `MSDepthPublisher.cpp`, `MSColorPublisher.cpp` |
| Bridge layout / contract | `windows/bridge/MSBridgeLayout.h`, `windows/transport/MSDepthPacket.h`, `windows/transport/MSWindowsFrame.cpp` |
| Colour consumer leg | `windows/external/MSExternalDepth.cpp:477-610` (relay into `DepthHeader`) |
| Depth probe | `windows/overlay/MSDepthProbe.cpp`, `MSDepthSamples.cpp` |

Method: full read of `MSOverlayRender.cpp`, `MSOverlayFeed.cpp`, `MSFramePacer.h`,
`MSSharedDepth.cpp`, `MSDepthPublisher.cpp`, `MSColorPublisher.cpp`, `MSBridgeLayout.h`,
`MSDepthPacket.h`, `MSWindowsFrame.cpp`, the two capture sources, and the render loop in
`MSWindowsOverlay.cpp:840-1453`; targeted reads of the external relay and the stub colour
lane to establish who writes and reads each bridge field. Findings are code-derived; none
were reproduced live. Claims that depend on shipped driver or WinRT behaviour are marked
**unverified**.

`MSFramePacer.h` and `MSDepthSamples.cpp` were read against their tests
(`windows/tests/MSFramePacerTests.cpp`) and produced no findings.

---

## Severity summary

| # | Finding | Severity |
|---|---|---|
| 1 | Header-sourced colour can never import: viewport size stays zero and the refusal is silent | **Critical** |
| 2 | Shared depth is sampled outside the keyed mutex on the primary path (effects, probe, band shader) | **High** |
| 3 | Exact-size copy gate makes the supersampled session always take the unlocked path; `delayDepth` is dead code | **High** |
| 4 | `read_frame` staging textures never resize: out-of-bounds row reads after a resolution change | **High** |
| 5 | Colour updates ride the depth frame counter: a depth stall freezes colour and hides the overlay | **High** |
| 6 | Window capture returns the previous frame to the pool without `IClosable::Close` | **High** |
| 7 | Frame payload at `0x1000` is unbounded and overwrites the shared-colour record at `0x1DC0` | **High** |
| 8 | Frame generation presents the interpolated frame unpaced; 2x cannot be observed | Medium |
| 9 | Depth keyed-mutex key never alternates; 2 ms producer vs 6 ms consumer starves the producer | Medium |
| 10 | A transient resize/Present failure is escalated to a fatal session exit | Medium |
| 11 | Colour generation and session are pinned to `1`, so a recycled handle keeps a stale surface | Medium |
| 12 | Exact DXGI format comparison rejects SRGB-typed producer descriptors | Medium |
| 13 | Depth adoption debounce can lock onto the wrong view permanently | Medium |
| 14 | Shared-depth producer refuses >4096, MSAA and typeless surfaces with no published reason | Medium |
| 15 | `upload_depth` accepts a zero-dimension `DepthBytes` header and indexes an empty vector | Medium |
| 16 | Desktop duplication wakes the render loop every 2 ms regardless of the pacer | Medium |
| 17 | `import_color` / `adopt_shared_depth` leave `lastResult_` stale on refusal, hiding the cause | Medium |
| 18 | `DepthProbe::validated()` latches across depth-source changes and feeds the menu status | Low |
| 19 | Bridge fallback ignores `kGpuMode`, hardcodes the thumbnail layout, re-resolves the process every 16 ms | Low |
| 20 | Dead code, double-counted capture metrics, permanent colour-publisher exit, first-frame UI scale | Low |

---

## 1. Colour lane (`stub → bridge → header → import`)

### 1.1 Critical — the header colour frame is rejected by its own validator, every time

`windows/overlay/MSOverlayFeed.cpp:132-149`

When the depth pipe delivers a header carrying a colour handle, the feed builds a
`ColorFrame` for `OverlayRender::import_color`:

```cpp
shared.frame.flags = ColorValid | ViewportValid | KeyedMutex;
shared.frame.session = 1;
shared.frame.index = header.colorFrame;
shared.frame.generation = 1;
shared.frame.adapter = header.colorAdapter;
shared.frame.colorHandle = header.colorHandle;
shared.frame.colorWidth = header.colorWidth;
shared.frame.colorHeight = header.colorHeight;
shared.frame.colorFormat = static_cast<TextureFormat>(header.colorFormat);
shared.frame.acquireKey = 1;
shared.frame.releaseKey = 0;
```

`viewportWidth` and `viewportHeight` are never assigned and default to zero.
`validate()` (`windows/transport/MSWindowsFrame.cpp:112-120`) requires them to be non-zero
whenever `ViewportValid` is set:

```cpp
const bool viewportMetadata = color && viewport && frame.viewportWidth > 0
   && frame.viewportHeight > 0 && viewportFits;
if (color ? !viewportMetadata : !emptyViewport) return Error::Viewport;
```

`import_color` gates on exactly that call (`windows/overlay/MSOverlayRender.cpp:255`), so every
frame from the bridge/external relay is refused at `Error::Viewport`. The only producer that
sets viewport dimensions is the development pipe publisher
(`windows/bridge/MSColorPublisher.cpp:235-236`), which is compiled out unless
`PRISMSHADE_ALLOW_PIPE_PUBLISHER` is defined (`MSColorPublisher.cpp:94-102`). The product
colour lane therefore never imports.

Impact: the whole shared-colour feature is dead. The overlay falls back to window capture
after 1.5 s (`MSWindowsOverlay.cpp:867-876`) and logs "colour feed silent", which describes a
pipe that is in fact delivering metadata. The game's own backbuffer (10-bit, HDR-capable,
no capture border, no DWM latency) is never used.

Fix: set `shared.frame.viewportWidth = header.colorWidth;` and `viewportHeight =
header.colorHeight;` in the synthesized frame (the viewport is the whole surface), and add the
one test that would have caught it: feed a synthetic `DepthHeader` with `colorHandle != 0`
through the feed conversion and assert `validate(frame) == Error::None`.

### 1.2 High — colour only advances when the depth frame advances

`windows/overlay/MSOverlayFeed.cpp:112-149`

The colour block sits inside the depth delivery guard:

```cpp
if (header.frame <= lastFrame || now < header.capturedMilliseconds
    || now - header.capturedMilliseconds > staleMs) continue;   // :121
...
if (header.colorHandle != 0 && header.colorWidth > 0 && header.colorHeight > 0) { ... }  // :132
```

In the runtime route the header frame comes from `publisher_shared_depth`
(`windows/bridge/MSDepthPublisher.cpp:57-73`), which is only called when a depth candidate
exists and a readback is due (`windows/bridge/MSDepthCapture.cpp:633-688`, gated by
`now - lastCopy >= 100`). `MSColorPublisher` publishes colour independently, every Present
(`MSColorPublisher.cpp:220-223`). When the client binds no depth candidate — a menu, a loading
screen, a pass that clears the depth target — the depth frame number freezes while colour keeps
changing.

Impact: colour stops updating, `color_fresh(...,1000)` expires, `hasColor` goes false and the
overlay hides mid-game (`MSWindowsOverlay.cpp:877, 1204-1205, 1290`). One stalled lane takes the
other down.

Fix: move the colour update above the depth `continue`, dedupe it with its own
`lastColorFrame`, and let each lane carry its own freshness.

### 1.3 Medium — generation and session are constants

`windows/overlay/MSOverlayFeed.cpp:135-137`, `windows/overlay/MSOverlayRender.cpp:256`

`import_color` treats a change in handle, generation or session as the cue to reopen and
rebuild the private colour texture. The feed pins `generation = 1` and `session = 1`.

Impact: the kernel reuses handle values. If the client recreates its colour texture on a resize
or format change and the new `GetSharedHandle` lands on the old numeric value, `changed` is
false, `copiedIndex_` differs, and the overlay keeps copying into a texture whose producer
surface is gone — frozen or black colour until the next rebuild that happens to change the
handle.

Fix: publish the stub's `gColorGeneration` (`windows/stub/MSDepthStub.cpp:382, 484`) through the
bridge (a new `BridgeSharedColor` word, or the high bits of `colorReserved`) and use it as
`frame.generation`.

### 1.4 Medium — exact format match rejects SRGB-typed producers

`windows/overlay/MSOverlayRender.cpp:268-271`, `windows/bridge/MSColorPublisher.cpp:132-141`,
`windows/stub/MSDepthStub.cpp:436-451`

The overlay requires the opened texture's format to equal `color_format(frame.colorFormat)`,
which maps the enum to the UNORM families only. `MSColorPublisher` normalises the export format
(`export_format`), so the runtime route passes. The stub creates its shared surface from the
client's descriptor verbatim and only records an sRGB-less enum
(`DXGI_FORMAT_R8G8B8A8_UNORM_SRGB` → `TextureFormat::Rgba8`), so an sRGB backbuffer is exported
as `_SRGB` and then rejected by the comparison. Latent while 1.1 keeps the stub route dead;
it will surface the moment 1.1 is fixed.

Impact: silent colour-lane refusal on sRGB and HDR clients, with no log naming the format.

Fix: create the shared surface in the UNORM family (as the publisher already does) or accept the
sRGB counterpart in the comparison and build an `_SRGB` view deliberately; log the actual and
expected formats once on mismatch.

---

## 2. Shared-depth adoption

### 2.1 High — the client's depth surface is sampled outside the keyed mutex

`windows/overlay/MSOverlayRender.cpp:640-704`, `MSOverlayRender.h:83-93`

The key is acquired, the surface copied, and the key released before anything reads it:

```cpp
sharedHeld = SUCCEEDED(sharedDepthOwnership_->AcquireSync(0, 6));   // :649
...
if (haveShared && sharedDepth_ && sharedHeld) { ... CopyResource(outputDepth_, sharedDepth_); }  // :660-681
if (sharedHeld) { sharedDepthOwnership_->ReleaseSync(0); }          // :682-685
if (haveShared || depthReady) probe_.tick(..., depthInput);         // :687, depthInput == sharedDepthSrv_
ID3D11ShaderResourceView *resources[] = {colour, haveShared ? depthInput : ..., ...};  // :702
```

`depthInput` stays `sharedDepthSrv_` — the live cross-process surface — in three places after the
release: the probe, the band draw's `SV_Depth` sampling, and `depth_shader_view()`
(`MSOverlayRender.h:89-92`), which is what the ReShade add-on binds to the DEPTH semantic
(`PrismShadeOverlayDepthView`, `MSOverlayRender.cpp:39-42`). The copy into `outputDepth_` is
only used for the depth attachment.

Impact: the producer copies into that surface on its own Present
(`windows/bridge/MSSharedDepth.cpp:80`) at the same time ReShade's effects, the probe and the
band shader read it. A torn read is a half-updated depth buffer: rim light / AO ghosting on
moving edges, a probe that validates a frame no effect ever saw, and ReShade's generic depth
copying a surface mid-write. The keyed mutex exists for precisely this and is released one
statement too early.

Fix: never hand out `sharedDepthSrv_`. `outputDepthSrv_` is an `R32_FLOAT` view of the
attachment that was filled under the key — return that (or `previousDepthSrv_` when the pairing
below is fixed), and bind it as `resources[1]` and to `probe_.tick`.

### 2.2 High — the exact-size gate means supersampled sessions always take the unlocked path, and `delayDepth` can never run

`windows/overlay/MSOverlayRender.cpp:653-681`

```cpp
const bool delayDepth = upscale_ && previousDepth_ != nullptr;
...
const bool same = source.Width == target.Width && source.Height == target.Height && ...;
if (same) {
   if (delayDepth) { ... previousDepthValid_ = true; depthInput = previousDepthSrv_.Get(); }
   else { CopyResource(outputDepth_, sharedDepth_); }
   depthCopied = true;
}
```

`outputDepth_` is created at the **swap-chain** size (`MSOverlayRender.cpp:220-231`), which with
`PRISMSHADE_OUTPUT` is larger than the window (`:196-203`). `upscale_` is true exactly when the
captured colour differs from the swap-chain size (`MSOverlayRender.h:37`). The client's depth is
at the game's render size. Therefore:

- `upscale_ == true` ⇒ client depth size ≠ `outputDepth_` size ⇒ `same == false` ⇒ no keyed
  copy, no `delayDepth` branch, `previousDepthValid_` stays false forever;
- `upscale_ == false` ⇒ `delayDepth` is false by definition.

`previousDepthValid_` is only ever set true at `:674`, inside the branch that requires
`upscale_`, inside the gate that `upscale_` makes false. The frame-pairing fix described in the
headers (`MSOverlayRender.h:85-91`, "the mirror below keeps the pair on the same frame") is
unreachable code, and the only depth the GPU gets in a supersampled session is the unlocked
sample from 2.1 written by 32 band draws.

Impact: supersampling — the one configuration that needs a resampled, synchronised depth copy —
is the one that never gets it. Effects read depth at the wrong resolution (bilinear-sampled from
the full-res attachment UV) and without synchronisation. Removing the dead branch would be
honest; implementing it means resampling, not copying.

Fix: add a staging `D32_FLOAT` texture at the *source* size, copy into it under the key, and
resample it into `outputDepth_` with the existing fullscreen pass (or a dedicated
point/bilinear depth pass); set `previousDepthValid_` from that path. If resampling is out of
scope, refuse shared depth whenever `source` and `target` differ and keep the reconstruction,
rather than sampling the producer's surface unlocked.

### 2.3 Medium — the key never alternates and the two timeouts are asymmetric

`windows/bridge/MSSharedDepth.cpp:18, 78-81`, `windows/overlay/MSOverlayRender.cpp:649`

```cpp
const HRESULT acquired = ownership->AcquireSync(0, kAcquireTimeoutMilliseconds);  // 2 ms
context->CopyResource(shared.Get(), depth);
ownership->ReleaseSync(0);
```

Producer releases key 0; consumer acquires 0 and releases 0. The mutex is serialised but the key
conveys nothing, so the producer can re-acquire immediately after the consumer releases and
before the consumer's next draw. Meanwhile the consumer waits up to **6 ms** (a full refresh at
165 Hz) while the producer waits only **2 ms**, so the producer loses the race it must win to
keep the surface fresh. The colour lane does it correctly — producer 0→release 1, consumer
1→release 0 (`MSColorPublisher.cpp:209-218`, `MSOverlayRender.cpp:284, 300`) and the bridge
README documents that handoff.

Impact: systematic skipped publishes; the overlay then samples whatever the surface last held
(2.1) and effects trail. The comment at `MSOverlayRender.cpp:645-648` already describes this
symptom ("trailing ghosts") and treats the 6 ms wait as the cure.

Fix: use the alternating keys (`AcquireSync(0, t)` / `ReleaseSync(1)` in the producer,
`AcquireSync(1, t)` / `ReleaseSync(0)` in the consumer), and make the producer's timeout at
least the consumer's hold. Or double-buffer two shared surfaces and alternate, which removes the
contention entirely.

### 2.4 Medium — the debounce can pin the wrong depth view for the session

`windows/overlay/MSOverlayRender.cpp:506-520`

```cpp
if (!first) {
   if (pendingDepthHandle_ == header.drawVertices) ++pendingDepthSightings_;
   else { pendingDepthHandle_ = header.drawVertices; pendingDepthSightings_ = 1; }
   if (pendingDepthSightings_ < 3) return true;   // claims success, keeps the old surface
}
```

The comment says some graphics levels alternate between two depth views, which is why a shape
change needs three consecutive sightings. If the client alternates every frame, the count never
reaches three, `adopt_shared_depth` returns true on every call, and the **first** surface ever
adopted is used forever — even if that surface was a shadow atlas and the scene depth is the
other one.

Impact: permanently wrong depth (shadows or a cascade atlas) with no log, while the menu reports
"shared".

Fix: rank candidates by the header's vertex count (already carried in `drawVertices` before it
was repurposed for the handle) or by size, and keep the best over a window; log
`DEPTH adopted ... abandoned=<handle> sightings=<n>` when a pending surface is dropped.

### 2.5 Medium — the producer refuses the common formats and sizes silently

`windows/bridge/MSSharedDepth.cpp:28-42, 67-73`, `windows/bridge/MSDepthCapture.cpp:645-646`

```cpp
if (source.Width > 4096 || source.Height > 4096) return false;
if (source.SampleDesc.Count != 1) return false;
...
D3D11_TEXTURE2D_DESC description = source;   // format copied verbatim, typeless included
description.BindFlags = D3D11_BIND_SHADER_RESOURCE;
description.MiscFlags = D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX;
```

- 5K and super-ultrawide clients (5120 wide) publish nothing; the consumer's own limits are
  8192 (`windows/external/MSExternalDepth.cpp:554`, `MSOverlayRender.cpp:191`), so the producer
  is the tight one.
- Typeless depth (`R32_TYPELESS`, `R24G8_TYPELESS` — the normal way games create depth) is
  copied into a shared texture with the same typeless format. D3D11 shared resources are
  restricted to non-typeless formats (**unverified** for this exact runtime, but the failure, if
  it occurs, is a `CreateTexture2D` returning a failure once per frame with no record).
- None of these branches writes anything to the bridge page, while the colour lane has a
  dedicated `BridgeColorStatus` reason word and the overlay prints it
  (`MSWindowsOverlay.cpp:1132-1159`).

Impact: no shared depth on large or typeless clients, and nothing in the log or the page to
explain it; the only clue is the generic 4 s "DEPTH none" notice
(`MSWindowsOverlay.cpp:1267-1273`).

Fix: raise the cap to 8192 (matching the reader), map typeless to a copyable typed format
(`R32_TYPELESS → D32_FLOAT`, `R24G8_TYPELESS → D24_UNORM_S8_UINT`), publish a depth reason word
(`BridgeSharedDepth` already has `reserved`), and cache the refusal so a failing format does not
allocate once per Present.

### 2.6 Low — the probe's validation latches across sources

`windows/overlay/MSDepthProbe.h:34`, `windows/overlay/MSOverlayRender.cpp:494-568`

`validated()` returns `verified_`, cleared only by `release()`/`reset()`, which the renderer
never calls outside construction. Once a 640×360 reconstruction validated, the latch stays true
after `adopt_shared_depth` replaces the source, after `upload_depth` rebuilds it, and after a
resize. `MSWindowsOverlay.cpp:1214-1215` feeds that latch into `overlay_depth_status`.

Impact: the menu says "validated" for a surface the probe never saw, and the 4 s "no shared
surface" notice is suppressed by `shared_depth_live()` regardless.

Fix: call `probe_.reset()` from `adopt_shared_depth` on every accepted handle change and from
`upload_depth` when the texture is recreated.

---

## 3. Frame generation

### 3.1 Medium (High if 2x is a claimed feature) — the interpolated frame is unpaced and unmeasurable

`windows/overlay/MSOverlayRender.cpp:727-733, 763-765`, `MSWindowsOverlay.cpp:1357`

```cpp
if (frameGeneration_ && previousColorView_) {
   set_blend(0.5f);
   Draw(3, 0);
   swap_->Present(0, 0);      // no wait
   ++presented_;              // counts the Present call, not a displayed frame
}
set_blend(0.0f);
...
lastResult_ = swap_->Present(waitForRefresh ? 1 : 0, 0);
```

Three defects in eight lines:

1. The interpolated present does not wait. The real present then runs microseconds later. DWM
   composites the newest queued buffer, so the interpolated frame is usually overwritten before
   any composition — the "2x" is extra GPU work.
2. `waitForRefresh` is `!windowCapture` (`MSWindowsOverlay.cpp:1357`), so on the window-capture
   path even the real present is immediate and both frames are guaranteed to collapse into one
   composition.
3. `presented_` counts `Present` calls, and the `FRAME`/`START` log lines never pair captured
   frames with presented frames, so nothing in the session can show whether an interpolated
   frame reached the display.

The blend is a fixed 50/50 lerp (`set_blend(0.5f)`, shader `:152-155`) regardless of the actual
interval between the two captures. On the stub colour route the colour index advances at 10 Hz
(`MSDepthStub.cpp:584-588` `colour_due()`), so the blend spans up to 100 ms — a double image,
not an interpolated frame.

Impact: doubled fullscreen draws and presents per captured frame for a feature that usually
does not reach the screen; visible ghosting when it does; and no instrumentation to tell either
case apart.

Fix: only enable generation when pacing is `display` and the source rate is below the refresh;
present the interpolated frame and wait one refresh (waitable swap chain / `Present(1,0)`), then
present the real frame on the next; set the blend from the measured capture interval, clamped;
and log `FRAMEGEN captured=<n> presented=<n>` once a second so the ratio is observable. If the
capture path keeps `Present(0)`, disable generation there explicitly.

---

## 4. Recorder readback

### 4.1 High — staging textures never follow a resize, and the row loops trust the new size

`windows/overlay/MSOverlayRender.cpp:354-404`, `resize()` `:208-215`

`recordColor_` and `recordDepth_` are created once, from whatever `color_`/`outputDepth_` were
at the first recording frame, and never invalidated:

```cpp
if (!recordColor_) { D3D11_TEXTURE2D_DESC staging = colour; ... CreateTexture2D(...); }
...
bool succeeded(CopyResource(recordColor_.Get(), color_.Get()))  // return value ignored
...
bgra.resize(width * height * 4);                               // width/height from colour_
for (y < height) memcpy(..., mapped.pData + y * mapped.RowPitch, width * 4);  // staging is old size
```

`resize()` resets `outputDepth_`, `previousDepth_` and `controlDepthReadback_` but not
`recordColor_`, `recordDepth_`, or `controlReadback_`. `import_color`'s rebuild path resets
`controlReadback_` but not the recorder staging.

After a window resize, an output-height change, or a client resolution change while recording:
`CopyResource` fails (silently — the HRESULT is discarded), `Map` succeeds on the old allocation,
and the loop reads `height` rows of `RowPitch` from a buffer sized for the old height. That is a
read past the mapped staging allocation — garbage frames at best, an access violation at worst.
The depth copy has the same shape, and `mappedDepth`'s `RowPitch` is the *swap-chain* pitch while
`width` is the *colour* width, so on a supersampled session the depth rows are also a top-left
crop of the wrong geometry even without a resize.

Impact: overlay crash or corrupted `depth.bin` / `color.mp4` after any resolution change during a
take; `read_depth` and colour disagree on size so the sidecar never lines up with the video.

Fix: recreate each staging texture whenever its descriptor differs from the source
(`recordColor_` from `colour`, `recordDepth_` from `outputDepth_`), check the `CopyResource`
result and bail for that frame, and either resample depth to the colour size or return the
swap-chain size for both and let the recorder downscale once. Reset all three staging handles in
`resize()`.

---

## 5. Frame pacing and capture

### 5.1 High — the returned capture frame is released without `Close()`

`windows/overlay/MSWindowCapture.cpp:482, 488-497, 451`

```cpp
bool WindowCapture::next_frame(...)
{
   state.frame.Reset();          // :482 — previous frame dropped without IClosable::Close
   while (...) { ... if (state.frame) close(state.frame.Get()); state.frame = candidate; }  // :493
```

The pool is created with three buffers (`:192, :400`). Superseded candidates are explicitly
`close()`d, which shows the pool requires `IClosable::Close` to take a buffer back; the one
frame held across calls is only released by `ComPtr::Reset`, and `stop()` (`:451`) does the same.
Depending on when WinRT reclaims an unclosed frame (**unverified** — if the buffer returns at
final release this is only a leak of the frame object), the pool starves after three passes and
`TryGetNextFrame` returns null for the rest of the session.

Impact: capture stops after a few frames on the shipping Roblox path — a black or frozen overlay
with `CAPTURE frame failed` never logged.

Fix: `close(state.frame.Get()); state.frame.Reset();` in both places, exactly as the candidate
loop already does.

### 5.2 Medium — desktop duplication wakes the loop every 2 ms regardless of the pacer

`windows/overlay/MSDesktopCapture.cpp:24, 206-212, 328-331`, `MSWindowsOverlay.cpp:147-164, 1449-1452`

The desktop source has no frame event, so it hands the loop a high-resolution 2 ms auto-reset
timer as `frame_event()`. `wait_for_next_pass` waits on `{frameEvent, paceTimer}` and returns on
the **first** signalled handle, so `untilDue` (the pacer's next draw, up to 10 ms away) is
pre-empted by the capture timer every 2 ms. Each pass then calls `AcquireNextFrame(0, ...)`,
which returns `WAIT_TIMEOUT` almost always.

Impact: a 500 Hz loop for a 60 Hz source: constant timer wakeups, `AcquireNextFrame` churn and
`GetTickCount64`/QPC calls on the render thread. Frame times gain jitter from the constant
pre-emption; laptop battery suffers for no frame.

Fix: return `nullptr` from `DesktopCapture::frame_event()` (the interface already allows it,
`MSCaptureSource.h:42-44`) so the loop waits on the pacer timer only, and let `AcquireNextFrame(0)`
poll after that wait; or set the timer period to one refresh as a floor and keep `untilDue`.

### 5.3 Medium — resize and Present failures kill the session instead of retrying

`windows/overlay/MSWindowsOverlay.cpp:1315-1318, 1369-1372`

```cpp
if (!renderer->resize(width, height, outputHeight)) { ... fatal = true; break; }
...
if (!drew) { ... fatal = true; break; }
```

`ResizeBuffers` fails with `DXGI_ERROR_INVALID_CALL` whenever any reference to a back buffer is
outstanding. ReShade is loaded in this process and holds the swap chain's buffers in its own
runtime (`MSWindowsOverlay.cpp:905-919`); a mode switch, an F11 transition, or a DPI move is
exactly when that reference is live. The renderer releases only its own views
(`MSOverlayRender.cpp:207-215`).

Impact: a transient, recoverable resize failure ends the overlay process (`fatal = true`), and
the user sees the "send the devs the log" dialog. The same is true of a `Present` that returns
`DXGI_STATUS_OCCLUDED` on a hidden window.

Fix: on resize failure hide the window, wait for the next pass (bounded, e.g. 2 s), and retry;
treat only `DXGI_ERROR_DEVICE_REMOVED`/`DEVICE_RESET` as fatal. Log the HRESULT per attempt so
`INVALID_CALL` (held reference) is distinguishable from a shape the swap chain refuses.

---

## 6. Bridge page layout

### 6.1 High — the frame payload is unbounded and overwrites every record above `0x1000`

`windows/transport/MSDepthPacket.h:62, 233`, `windows/bridge/MSDepthPublisher.cpp:110-139`,
`windows/bridge/MSBridgeLayout.h:63-97`

`BridgePayloadOffset` is `4096` and `bridge_write` copies `depth_payload_bytes(header)` bytes
there whenever they fit in the 20 MB page:

```cpp
const bool fits = bytes != 0 && pixels.size() >= bytes / sizeof(float)
   && bytes <= bridgeSize - BridgePayloadOffset;
...
if (fits) std::memcpy(bridgeBase + BridgePayloadOffset, pixels.data(), bytes);
```

Every field the layout header places above `0x1000` is inside that copy's range:

| offset | field |
|---|---|
| `0x1500` | `kDsvTable` (8 × 6 words) |
| `0x1688` | `kDepthProbeHeader` |
| `0x16D0` | `kGpuHandle` / `kGpuWidth` / `kGpuHeight` / `kGpuFrame` |
| `0x1700` | `kDepthProbe` grid (24 × 16 floats) |
| `0x1DC0` | `BridgeSharedColor` (the colour lane's handle record) |
| `0x1E00` | `BridgeColorStatus` |

In the runtime route a completed 100 ms depth readback
(`MSDepthCapture.cpp:669-678`, `publish_depth` → `bridge_write`) writes a full-resolution take:
1280×720×4 = 3,686,400 bytes, `0x1000` through ~`0x385000`. That memcpy lands on the shared-colour
record `MSColorPublisher` wrote on an earlier Present, so the external relay
(`windows/external/MSExternalDepth.cpp:576-592`) can read a handle/format/size decoded from depth
float bits. It also destroys the stub-route `kGpuHandle` and probe regions if both routes ever
share a page.

Impact: intermittent colour adoption failure in the runtime route, exactly when depth readbacks
are running; any future field added above `0x1000` inherits the same silent corruption. The
layout header's own premise — "a new field is an edit in one place" — is not enforced against the
payload.

Fix: declare the payload window in the layout header (`kPayloadBytes`), cap `BridgePayloadOffset
+ kPayloadBytes <= first record offset`, and `static_assert` every record against it. Since the
page is 20 MB and the payload is the only variable-size region, move all records above the
maximum payload (e.g. `0x100000`) and assert that too. Keep `publisher_shared_depth`'s missing
`bridgeSize` check (`MSDepthPublisher.cpp:57-73` checks only `bridgeBase`) consistent with
`publisher_shared_color`.

---

## 7. Silent failure paths

### 7.1 Medium — `import_color` and `adopt_shared_depth` do not record why they refused

`windows/overlay/MSOverlayRender.cpp:252-282, 494-568`, `MSWindowsOverlay.cpp:1115-1119`

`import_color` returns false at the freshness/validation gate (`:255`), the open failure
(`:265`), the metadata mismatch (`:272`) and the view creation (`:275-276`) without touching
`lastResult_`. `adopt_shared_depth` records `sharedError_` only for the two GPU calls, not for
the reason mismatch or the token/dimension checks. The overlay's only log line compares
`renderer->last_result()` to the previous value:

```cpp
if (!imported && renderer->last_result() != loggedImportResult) { ... }
```

`lastResult_` is still `S_OK` from the previous successful draw, so the first failure after a
successful frame never logs at all; a later failure logs an unrelated HRESULT left by something
else. This is the mechanism that made 1.1 invisible for the life of the feature.

Fix: set `lastResult_` to a named value at every refusal (`E_INVALIDARG` for validation,
`DXGI_ERROR_NOT_FOUND` for the open, `E_FAIL` for a shape mismatch) and log the first failure
per session with the handle and dimensions.

### 7.2 Medium — `upload_depth` accepts a zero-dimension `DepthBytes` header

`windows/overlay/MSOverlayRender.cpp:435-468`, `windows/transport/MSDepthPacket.cpp:39-46, 71-72`

```cpp
if ((reason != Candidate && reason != DepthBytes)
   || depth_payload_bytes(header) != pixels.size() * sizeof(float)) return false;
...
const bool bridgeTake = reason == DepthBytes && header.width <= 64 && header.height <= 64;
```

`depth_payload_bytes` returns 0 when either dimension is 0, and `0 == 0` passes the gate.
`bridgeTake` is then true (0 ≤ 64), so the `scene_dimensions_match` gate is skipped and the
resampler runs with `header.width == 0`:

```cpp
const std::uint32_t sourceX = std::min(header.width - 1, ...);   // 0xFFFFFFFF
resampled[...] = pixels[0];                                      // empty vector
```

`decode_depth` accepts the same header because the dimensions bound only checks the upper limit.

Impact: an out-of-bounds read in the overlay driven by a client-side record, then a full-frame
`UpdateSubresource` of whatever was read. The external relay can produce a zero-size header when
the record is cleared mid-write.

Fix: reject `header.width == 0 || header.height == 0` before the payload comparison, and make
`decode_depth` require non-zero dimensions for `DepthBytes` as well as `Candidate`.

---

## 8. Low findings

### 8.1 `OverlayFeed` bridge fallback trusts the page

`windows/overlay/MSOverlayFeed.cpp:258-263, 318-352, 354-369`

- The thumbnail layout is hardcoded (`kThumb = 0xC00`, `kHeader = 0xB88`, 32 × 18) while
  `psbridge::kDepthThumbHeader/kDepthThumb/kDepthThumbWidth/kDepthThumbHeight` exist
  (`MSBridgeLayout.h:40-43`). A layout move updates the header and silently stops this reader.
- `kGpuMode` (`0x16F0`, documented "0 = count only") is never read, so a mode-0 session still
  adopts the legacy handle if one is left in the page.
- The 40-byte header read and the 2304-byte grid read are separate `ReadProcessMemory` calls
  with no sequence re-check, so the header can describe a different write than the grid.
- The process is reopened, the temp file re-read, and `OpenProcess`/`CloseHandle` run every 16 ms
  on the GPU path (`:308-325, 351`), where the external host caches its resolution once.

Impact: diagnostic-only paths that can report a stale or torn thumbnail as depth; syscall churn
at 60 Hz. No product-path effect while the external relay is present.

Fix: use the layout constants, read `kGpuMode` and require `1`/`2`, bracket the header read with
a sequence check, and cache `{base, process}` per pid.

### 8.2 `OverlayCapture::frames()` double-counts across a backend switch

`windows/overlay/MSOverlayCapture.cpp:104-107`, `MSWindowsOverlay.cpp:1040-1049`

`frames()` sums the window and desktop counters, which both retain their totals when the active
source switches. `captured_frames += capture.frames() - framesBefore` therefore jumps once per
switch.

Impact: the reported captured-frame count (and any rate derived from it in the add-on) spikes.
Cosmetic.

Fix: report the active source's counter, or keep a monotonic total updated on switch.

### 8.3 `MSColorPublisher` worker exits for good on one pipe-creation failure

`windows/bridge/MSColorPublisher.cpp:37-42` vs `MSDepthPublisher.cpp:145-150`

The depth publisher retries pipe creation forever (it only exits on a stop event); the colour
publisher `return`s from `serve()` on the first failure, leaving `connected` false and the lane
dead for the process. A previous instance still owning the name at start-up is the normal way to
hit it.

Impact: colour never publishes for the session, with one log line. Depth keeps working, so the
session looks half-alive.

Fix: apply the depth publisher's bounded retry (250 ms) before giving up, and set `failure_` so
the overlay can report it.

### 8.4 `PRISMSHADE_UI_SCALE` is first computed against the initial 640×360 swap chain

`windows/overlay/MSWindowsOverlay.cpp:897-904`, `MSOverlayRender.cpp:186, 248`

The renderer's `window_height_` is 360 until the first real `resize`, so the ratio published
before ReShade loads is `outputHeight / 360` rather than `outputHeight / clientHeight`. The
add-on reads the variable per frame (`windows/addon/MSMenu.cpp:3510-3518`) and the loop corrects
it at `MSWindowsOverlay.cpp:1299-1303`, so the effect is one frame of a wrongly scaled menu; a
ratio of exactly 4.0 is also rejected by the add-on's `parsed < 4.0f` bound.

Fix: compute the ratio from the target's client height (already available as `targetBounds`)
before loading ReShade, not from `renderer->window_height()`.

### 8.5 Dead code

`windows/overlay/MSWindowsOverlay.cpp:363-398` — `scale_output_rect` is defined with a long
comment about growing the overlay window and is never called (the loop deliberately keeps the
window at client bounds, `:1261-1263`). Delete it; a reader looking for the supersample geometry
finds a second, contradictory explanation instead of the real one.

---

## Verified sound

- `MSFramePacer` matches its tests: display/match/limited semantics, the half-draw carry, the
  idle slack, and `next_draw` agree with `MSFramePacerTests.cpp:118-231`. No findings.
- The colour keyed-mutex handoff in the development publisher and `import_color` is correct
  (producer 0→1, consumer 1→0) and is the model 2.3 should copy.
- `import_capture`'s bounds check (`MSOverlayRender.cpp:310-311`) is correct and refuses a
  region that does not fit the delivered frame.
- `client_inside_monitor` (`MSCapturePolicy.h:84-97`) refuses a partially off-monitor client
  rather than clipping it, which is the right call given the overlay is sized to the client.
- `MSDepthSamples::has_scene_depth` handles NaN, constant frames and dominant buckets correctly.
- The bridge writers' odd/even sequence ordering is correct on the write side (barriers between
  every field group); see 8.1 for the reader side.

## Tests worth adding

1. Feed conversion: `DepthHeader{colorHandle, colorWidth, colorHeight, colorFormat}` →
   `ColorFrame` → `validate()` returns `Error::None` (catches 1.1).
2. Layout: `static_assert(BridgePayloadOffset + kMaximumPayloadBytes <= kDsvTable)` in
   `MSBridgeLayout.h` (catches 6.1 by compilation).
3. `read_frame`: import a 1280×720 colour, resize the output to 1920×1080, import again, and
   assert the second read returns 1920×1080 or fails — never reads the 720 staging (catches 4.1).
4. Adoption: 4 headers alternating between two handles; assert the higher-vertex-count handle
   is adopted (catches 2.4).
5. Frame generation: present count vs captured count over N frames with a fake swap chain;
   assert the interpolated present is gated on `waitForRefresh` (catches 3.1).


---

## 02-depth-stub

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


---

## 03-manual-map

# Audit 03 — Manual map and loader delivery

Read-only audit of `windows/loaders/*.cpp` and `windows/loaders/*.h`.
Static read only: nothing was built, nothing was run against a live target.
Every finding names the file and line it lives on.

Scope reviewed:

| File | Lines | Role |
|---|---|---|
| `MSManualMap.cpp` | 6910 | the mapper: PE layout, relocs, imports, sections, entry, hooks |
| `MSManualMap.h` | 139 | `ManualMapArg` layout and the public delivery surface |
| `MSNtSyscall.cpp/.h` | 398 / 99 | direct syscall stub builder |
| `MSLoaderInject.cpp/.h` | 595 / 24 | LoadLibrary route + DLL-notification mute |
| `MSTpDispatch.cpp/.h` | 855 / 26 | thread-pool dispatch (`NtSetIoCompletion`, TP_DIRECT) |
| `MSSeal.h` | 80 | payload unseal |
| `MSWindowsInjector.cpp` | ~1000 | commands, architecture/mitigation preflight |
| `MSDebugHold.cpp/.h` | 67 / 19 | debug-object soak holder |
| `MSOffsetDump.h`, `MSLoaderPreflight.h`, `MSWindowsLoader.h` | — | records and preflight helpers |

---

## Ranked summary

| # | Sev | Finding |
|---|---|---|
| M1 | High | A second `start` on a live pid maps a second image and orphans the first |
| M2 | High | Cached base is reused on `start` with no image-identity check |
| M4 | High | `resolve_imports` binds imports against the **injector's** DLLs, not the target's |
| S1 | High | `section_prot` emits RWX; the "no RWX" invariant is false for packed payloads |
| S2 | High | Protections land before the entry, so a self-unpacking DLL faults on its own `.text` |
| S3 | High | Protection walk is unbounded: a crafted section table flips pages outside the mapping |
| N1 | High | The "every primitive goes through the syscall layer" claim is false |
| N2 | High | SSNs come from the on-disk ntdll with no cross-check — one servicing shift calls wrong services |
| L1 | High | `MSLoaderInject` hard-codes `NtCreateSection` SSN `0x4A` |
| H2 | High | Every failure path leaks the private, bridge, trampoline, stub and clone allocations |
| R1 | High | The per-pid records are unguarded `std::map` globals in a threaded host |
| R4 | High | `manual_map_rearm_clear` writes into a pid with no creation-time check |
| H5 | Med | Temp-file handoff is trusted: any local process can redirect the runtime's argument page |
| H6 | Med | The loader route writes the **unsealed** PE to `%TEMP%` and never deletes it |
| H7 | Med | `TerminateThread` on a stuck `LoadLibraryW` can leave the target's loader lock held |
| M7 | Med | Out-of-range sections are skipped silently; the image still runs with holes |

---

## 1. Manual map correctness

### M1 — a second `start` stacks a second image (High)

`MSManualMap.cpp:3127`

```cpp
if (!start) {
   const auto cached = remoteBases.find(targetPid);
   ...
}
```

The cache is consulted only on `stop`. `start` never asks whether this pid already carries a
map, and the success path unconditionally overwrites the record:

```cpp
// MSManualMap.cpp:5560
remoteBases[targetPid] = CachedBase{ ... };
```

A repeated `start` therefore maps a fresh view, runs a fresh entry, installs a second Present
hook and a second OM relay, and drops the pointer to the first image. The first image stays
resident and executable with no record, so nothing can ever unmap it and `stop` will only
address the second. On a target that is already sensitive to a standing mapped image, this
doubles the surface for no gain.

Fix: at the top of `map_internal`, when `start` is true, refuse if a record exists and its
creation time still matches (`return false` with a named stage), or unmap the old one first.
Silently replacing is the one option that must not exist.

### M2 — the cached base is not proven to still be ours (High)

`MSManualMap.cpp:3128-3138`

The reuse check compares the process creation time, which proves the *process* is the same.
It does not prove the view at `cached->second.base` is still committed, still ours, or still
the image we mapped. `image_identity` (`:2645`) already exists and is used by the offsets
path to read a PE timestamp and `SizeOfImage` from a remote base; it is not called here.

A start that reuses a stale base writes the payload, the control block and the entry stub
into whatever now occupies that address. Failures are not detected — `write_remote` will
happily succeed into another allocation.

Fix: before reusing, `RemoteQuery` the base, require `MEM_COMMIT`, require
`AllocationBase == base`, and require the record's own stamped identity to match
(store `SizeOfImage` + `TimeDateStamp` alongside `creation`).

### M3 — `stop` with no valid cache maps and enters a second copy (High)

`MSManualMap.cpp:3143-3158`, `:5562-5567`

When `stop` finds no cache, or finds it stale, control falls through to `VirtualAllocEx` and
maps the image so it has something to call `DxCacheEnd` in. That is a *second* mapping
created at teardown time, entered on a target thread, purely to run a stop export — and
`mappedNow` is then true, so the `else` branch at `:5566` (`if (!mappedNow) VirtualFreeEx`)
does not free it. The image is left resident.

Fix: `stop` must refuse when there is no valid record. That is not a degraded stop, it is
the correct answer: nothing was mapped by this process, so there is nothing to call.

### M4 — imports bind to the wrong process's modules (High)

`MSManualMap.cpp:552-588`

```cpp
HMODULE mod = LoadLibraryA(dllName);          // :560
...
fn = GetProcAddress(mod, ibn->Name);          // :578
...
iatThunk->u1.Function = reinterpret_cast<ULONGLONG>(fn);   // :584
```

`LoadLibraryA` runs in the **injector**. The handle returned, and every address
`GetProcAddress` produces, is an address in the injector's address space. Those values are
then written into the target's IAT and called by the target.

This is correct only when every imported module in the target is byte-identical to the
injector's copy *and* mapped at the same preferred base. Both assumptions fail routinely:

- a system DLL updated between the injector's load and the target's (or a redirected copy);
- a target that already had a module loaded at a different base than the injector picks;
- a target-only dependency (a client-specific DLL not present in the injector at all) —
  in which case `LoadLibraryA` fails and the whole map is refused for a dependency that
  exists in the target.

The codebase already has the right primitive: `remote_export_address` (`:1354`) resolves an
export out of the *target's* module. It is used for `ntdll`, `kernel32`, `d3d11` and `dxgi`,
and `resolve_imports` is the one place that does not use it.

Fix: `remote_module_base(dllName)` in the target, then `remote_export_address`, and refuse
when the remote module is absent rather than loading locally.

Three adjacent gaps in the same function:

- **Bound imports.** `desc->OriginalFirstThunk ? desc->OriginalFirstThunk : desc->FirstThunk`
  (`:568`) assumes `FirstThunk` holds RVAs when `OriginalFirstThunk` is zero. For a bound
  image (`TimeDateStamp != 0`) the thunks hold build-machine VAs, which are then read as
  `IMAGE_IMPORT_BY_NAME` RVAs. A packer or a build with `/BIND` trips this.
- **Delay-load imports.** `IMAGE_DIRECTORY_ENTRY_DELAY_IMPORT` is never resolved. The target
  runs `__delayLoadHelper2`, which calls `LoadLibrary`/`GetProcAddress` inside injected code
  — precisely the call the guard terminates the thread over.
- **TLS.** `IMAGE_DIRECTORY_ENTRY_TLS` is never called. Packers commonly do their unpacking in
  the TLS callback, so a protected payload will map successfully and then do nothing.

### M5 — no optional-header magic check (Medium)

`:3096` validates `Signature` and `FileHeader.Machine` but never
`OptionalHeader.Magic == IMAGE_NT_OPTIONAL_HDR64_MAGIC`. `NumberOfSections` and
`SizeOfImage` bounds catch most malformed input afterwards, but the header is trusted before
those checks run (`:3101`).

### M6 — the mapped entry RVA is never range-checked (Medium)

`:3204` → `:3214`

`find_export_rva` (`:632`) returns whatever the export function table holds. There is no
check that the result is `< SizeOfImage`, and forwarders (`rva` pointing inside the export
directory) are not rejected — `remote_export_address` *does* reject them at `:1397`, so the
two lookups disagree about the same file.

`remoteEntry = base + entryRva` can therefore name an address outside the image, and the entry
stub calls it (`:4244`).

### M7 — an out-of-range section is skipped and the image still runs (Medium)

`:3185-3186` and `:3239-3240` both `continue` when a section does not fit. The image is then
mapped with a hole where that section should be, protections are not applied to it
(`:1307`), and the entry still runs. A truncated or deliberately malformed file should be
refused at the header stage, not half-mapped.

### M8 — the exception directory is passed unchecked (Medium)

`:3279-3295`

`excDirRva`/`excDirSize` come straight from the disk header and are handed to
`RtlAddFunctionTable` with `count = size / 12`. Nothing verifies the range lies inside
`SizeOfImage` or inside a written section. A malformed file gives the target's unwinder a
table over arbitrary memory.

### M9 — metadata scrub order is right, but partial (Low)

`scrub_image_metadata` (`:731`) correctly runs after `resolve_imports`, and correctly zeroes
the debug directory, import DLL names, and relocation blocks. It does not touch the export
name strings when `erase_export_directory` bails out early (`:690-696`: the directory is
out of range, so only the data-directory entry is cleared — the names stay). Not exploitable,
just an inconsistency in what "scrubbed" means.

---

## 2. Section protections vs packed DLLs

### S1 — RWX is reachable and the comment says it is not (High)

`MSManualMap.cpp:41` claims "no RWX", `:813` repeats it. The implementation:

```cpp
// :814
if (executable && writable) return PAGE_EXECUTE_READWRITE;
```

A packed or protected payload routinely marks a section `MEM_EXECUTE | MEM_WRITE` (the
unpacker stub's own section). That section becomes RWX and stays RWX for the session. The
guarantee in the header is false for exactly the payload class this audit was asked about.

Decide which it is: either refuse `EXEC|WRITE` sections, or make the comment say what the
code does.

### S2 — protections land before the entry, so unpacking cannot happen (High)

`:4171` applies per-section protections. `:4490` dispatches the entry.

A self-unpacking DLL writes decrypted bytes into its own `.text` (now `PAGE_EXECUTE_READ`)
on first entry. The first store faults. The only way out would be `VirtualProtect` from
inside the target, which the guard kills — the file's own comments record that
(`:3516-3518`, `:826-831`).

So the loader supports *unpacked on disk* payloads only. That is a legitimate design
constraint for the shipped runtime, but it is not stated anywhere, and the header comment
implies the opposite.

### S3 — the protection walk has no upper bound (High)

`:1303-1317`

```cpp
const DWORD vsize = section->Misc.VirtualSize ? ... ;
const DWORD pages = (vsize + 0xFFFU) & ~0xFFFU;
protect_remote(process, base + section->VirtualAddress, pages, section_prot(...));
```

No check that `VirtualAddress + pages <= SizeOfImage`. The section-copy loop has exactly that
check (`:3239`); the protection loop does not. `NtProtectVirtualMemory` will protect from the
given base for the given length across allocation boundaries in the target, so a section table
claiming `VirtualAddress = SizeOfImage - 0x1000`, `VirtualSize = 0x100000` flips protection on
the slack page (which holds the live entry stub at `remoteBytes + imageSize`) and on whatever
follows.

Fix: clamp to `SizeOfImage` exactly as the write loop does, and refuse the whole map if a
section does not fit.

### S4 — page-shared sections: last writer wins (Medium)

Sections are section-aligned in well-formed images, so `align(VirtualSize)` never crosses into
the next section and the loop is equivalent to the loader. A packer that emits a
non-page-aligned `VirtualAddress` makes two sections claim one page; the second
`protect_remote` wins, so a code page can end up `PAGE_READONLY`. Refuse non-page-aligned
`VirtualAddress` rather than silently mis-protecting.

### S5 — the slack stays writable (Medium)

The whole view is `VirtualAllocEx(..., PAGE_READWRITE)` (`:3148`) and only mapped sections are
re-protected. The gap between the last section and `SizeOfImage`, plus the two slack pages,
stays `PAGE_READWRITE`. A normal load would not have a private RW region glued to the image
tail. Since the stub page lives there it has to be writable at some point — but it is
`PAGE_EXECUTE_READ` after `:4166`, and the region *between* the last section and the slack
could be `PAGE_NOACCESS` at no cost.

### S6 — `PAGE_NOACCESS` for a section with no access bits (Low)

`:823`. A section with `Characteristics & (READ|WRITE|EXECUTE) == 0` becomes `PAGE_NOACCESS`
in the target, where the loader would map it readable. Cosmetic, but it is a crash if it ever
happens.

---

## 3. Export lookup

### E1 — two copies of the same parser, already divergent (Medium)

`MSManualMap.cpp:632` `find_export_rva` and `MSNtSyscall.cpp:67` `read_export_rva` do the same
job. They already differ: the syscall copy checks `in_bounds(size, nameRva, 1)` before touching
the name, the mapper copy clamps with `min(128, size - nameRva)`; the mapper copy caps counts
at 65536, the syscall copy at the same value but different ordering. Two parsers over
attacker-controlled data means two places to get it wrong. Collapse to one.

### E2 — `erase_export_directory` is only half effective (Medium)

`:685-724` zeroes the module name, every export name, and the directory struct, then clears the
data-directory entry **in the shadow header**. For the manual-map route the header is zeroed
anyway (`:3228`), so the directory entry write is redundant. For the section route
(`manual_map_section`, `:6143`) the header is the kernel's and is never erased, so the
directory entry stays live while its contents are zeros in the target — a zeroed export
directory at a valid RVA is a scanner signature in its own right.

### E3 — `find_export_rva` reads `wanted[c]` without a length (Low)

`:663`. Safe today: both call sites pass a NUL-terminated literal or `PS_OBF` string. It is a
latent out-of-bounds read the moment someone passes a counted buffer.

### E4 — remote export names are read with one fixed-size read (Low)

`remote_export_address` `:1391` reads 127 bytes from `base + nameRvas[i]`. A name that ends
within the last 127 bytes of a page fails the read and is skipped — a correct export silently
missed. Retry with a shorter read (or page-clamped length).

---

## 4. Syscall layer

### N1 — coverage claim vs. reality (High)

`MSNtSyscall.h:8-16` and `MSManualMap.cpp:48-49` both claim every memory, process and thread
primitive crosses the direct-syscall layer. It does not. Direct Win32 calls in the mapper
alone:

| API | Uses (approx) |
|---|---|
| `ReadProcessMemory` | 60+ |
| `WriteProcessMemory` | 20+ |
| `VirtualAllocEx` / `VirtualFreeEx` | 15+ |
| `VirtualProtectEx` / `VirtualQueryEx` | 20+ |
| `CreateRemoteThread` | 1 |
| `CreateToolhelp32Snapshot` / `Module32*` | 8 |
| `OpenProcess` / `OpenThread` | 6 |
| `DuplicateHandle`, `DebugActiveProcess` | dispatch, debug hold |

`ProcessSuspension` (`:1007-1016`) resolves `NtSuspendProcess`/`NtResumeProcess` by
`GetProcAddress` — the exact user-mode surface the layer exists to avoid. `MSTpDispatch` uses
`NtQueryInformationProcess`, `NtQueryObject`, `NtSetIoCompletion`, `NtQueryInformationWorkerFactory`
and `DuplicateHandle` straight off the import table.

This is a documentation defect more than a functional one — the operations still work — but it
is the difference between "no user-mode hook sees the operation" and "most of them do", and
the anti-cheat analysis in the comments is written as if the former were true.

### N2 — SSNs from the on-disk file with no validation (High)

`MSNtSyscall.cpp:142-185`. The numbers are read from `%SystemRoot%\System32\ntdll.dll` on disk
and used verbatim. They are correct only while the disk file and the mapped image are the same
build. Windows servicing can leave the on-disk file updated and the loaded image old until
reboot; a staged update, a WOW64 redirection, or a system directory that has been touched by
anything at all shifts every number by one. The failure mode is not an error return — it is a
*different syscall* being invoked with the intended syscall's arguments.

Nothing verifies this: no call to the loaded `ntdll`'s own stub to compare numbers, no
`IsProcessorFeaturePresent`/version gate, no probe of a harmless syscall before use.

Cheap mitigation: call one stub (e.g. `NtClose(nullptr)`) and require
`STATUS_INVALID_HANDLE`; on anything else, refuse to initialize.

### N3 — all-or-nothing initialization (Medium)

`:174-182`. One missing export or one unrecognized prologue returns `false` and disables the
whole layer, including the eleven stubs that resolved fine. Falling back per-symbol to the
loaded `ntdll` address would degrade rather than break.

### N4 — no shadow space in the emitted stubs (Medium)

`:192-203`. `mov r10, rcx; mov eax, ssn; syscall; ret` with no `sub rsp, 0x28`. Correct for NT
calls in practice (the kernel does not read the shadow), wrong the moment one of these stubs is
reused for a Win32 wrapper. Worth a comment so the next person does not extend it.

### N5 — dead surface that reads like coverage (Medium)

`NtClose`, `NtCreateSection`, `NtMapViewOfSection`, `NtUnmapViewOfSection` are declared,
implemented and essentially unused: `map_internal` uses `VirtualAllocEx` (`:3148`), and
`manual_map_section` (`:6148-6151`) resolves the same two calls by `GetProcAddress`. The mapper
header comment (`MSManualMap.cpp:37`) still describes the `NtCreateSection` route as step 2.
Delete the dead wrappers or use them.

### N6 — `kFailure` is indistinguishable from a real refusal (Low)

`:36`, `:274`. `STATUS_UNSUCCESSFUL` when the layer never initialized looks exactly like a
kernel refusal. `initialize()` should be checked once by the caller and reported as a distinct
stage.

---

## 5. Error handling

### H1 — `GetLastError()` after an `Nt*` call reports nothing (High)

`write_remote` (`:152-163`) discards the NTSTATUS into a `DEBUG` line and returns `bool`.
Every caller then logs `GetLastError()`:

```cpp
// :3165-3167, and ~40 more
if (!write_remote(...)) {
   log("MANUALMAP write-section-failed section=%u error=%lu\n", i, GetLastError());
```

`NtWriteVirtualMemory` does not set the Win32 last error, so those `error=%lu` values are
whatever the *previous* Win32 call left behind. The one number that explains the failure is
printed only by the `DEBUG` line, which goes to stderr in a different format.

Fix: have `write_remote`/`read_remote`/`protect_remote` return or out-param the NTSTATUS, and
log that.

### H2 — allocations leak on every failure path (High)

`bail()` (`:3164`) frees the view and nothing else. Live allocations at the time of the first
plausible failure:

| Allocation | Size | Freed by |
|---|---|---|
| `privateData` (`:3268`) | 8 KB | nothing |
| bridge page (`:3314`) | 1 MB | nothing |
| trampoline (`:3660`, `:3677`) | 32 KB | nothing |
| context clone (`:5327`) | 544 B | nothing |
| `ownStub` / `fakePage` (`:4433-4436`) | 2 × 4 KB | nothing |
| code cave (`:932`) | 12 B in a signed module's `.text` | nothing |

None of these are freed by `stop` either. `stop` frees the view and erases the record; the
1 MB bridge, the trampoline page, the private argument page and any cave thunk in `dxgi` stay
committed until the target exits. On a client that runs for hours that is a standing footprint
and a standing detection surface.

### H3 — two teardown paths are compiled out (High)

```cpp
// :5535
static volatile LONG kClearSlackAfterEntry = 0;
// :5552
static volatile LONG kDropViewOnFailure = 0;
```

Both comments describe what *would* happen. Neither can run. `:5544-5554` returns `false` for
a failed start and leaves the entire mapping resident, which the comment at `:5546` states
plainly — but the comment above `bail()` still promises the opposite. Pick one behaviour and
make the two comments agree.

### H4 — `log()` is the only observability and it is a console (Medium)

`:110-117`. ~200 call sites, unbuffered `stdout`/`stderr`, no sink indirection, no severity, no
file. Several format strings carry stray escapes (`"MANUALMAP exec-region ... %s\x0a"` at
`:4193`). A GUI or service build has no console and loses everything. The `MANUALMAP watch`
spin at `:4755-5076` exists purely because the log is the only record — that loop is a
debugger written as a printf.

### H5 — the temp-file handoff is a trust boundary (Medium)

Three files in `%TEMP%`, keyed by pid only:

- `prismshade-maparg-<pid>.txt` (`:3994`) — the address the runtime reads to find its argument
  page.
- `prismshade-bridge-<pid>.txt` (`:3355`, `:6109`, `:6315`) — bridge base read back by
  `manual_map_bridge_address` (`:6838`).

Problems:

1. `%TEMP%` for the current user is writable by that user's other processes. Anything running
   as the same user can pre-create or rewrite `prismshade-maparg-<pid>.txt` and point the
   runtime at a page it chose. That is arbitrary argument struct delivery into the client.
2. No creation-time or PID-reuse guard on either file. A stale file from an earlier process
   with the same pid is accepted as current.
3. `manual_map_bridge_address` parses with `std::strtoull` and checks only `end != nullptr &&
   *end != 0` (`:6849-6852`) — a file containing `zz` parses as 0 and is then rejected, but
   `"0x41414141 junk"` is accepted with `end` past the junk and the size field parsed from
   whatever follows. No digit validation, no format check, no length check.
4. Neither file is ever deleted.

Given the runtime *only* learns where its argument page is from this file, this is the weakest
link in the delivery chain.

### H6 — the loader route leaves the unsealed payload on disk (Medium)

`MSLoaderInject.cpp:343-370`. When the payload is sealed, it is unsealed and written to
`%TEMP%\ps-loader-<pid>\<name>`, and that path is what `LoadLibraryA` is given. Nothing removes
it — not on success, not on failure, not at process exit. The entire point of the seal
(`MSSeal.h:4-15`) is that no PE exists on disk; this route puts one there permanently.

The same route narrows the path at `:434` (`imagePath.string()`) and passes it to
`LoadLibraryA`. A non-ANSI-representable user profile path fails with no distinct stage.

### H7 — `TerminateThread` on a stuck loader call (Medium)

`MSWindowsInjector.cpp:77-84`:

```cpp
if (waited == WAIT_TIMEOUT) TerminateThread(thread.get(), 0);
```

The thread is inside `LoadLibraryW`/`LoadLibraryA`. Terminating a thread that holds the
loader lock leaves that lock held forever: the target does not fail, it hangs, and every
subsequent module operation in the client deadlocks. A bounded wait is right; killing the
thread is the one way to turn a timeout into a permanent hang.

### H8 — the notification restore ignores failure (Low)

`MSLoaderInject.cpp:221-234`. Every `write_remote` result is discarded. A failed restore
leaves the client's DLL-notification list unlinked — its own load monitor silently off — with
no log line and no stage. The mute window is also the entire 10-second module wait (`:528`),
so an anti-cheat notification queue sees nothing for that whole period.

### H9 — bisect routes leak on several branches (Low)

`install_context_capture` (`:1050-1301`) frees the clone only on explicit failure
(`:1242`, `:1272`); the `noFlip` return at `:1259` leaves both the clone and both cave thunks
live. `wrapper_spy` (`:2072`) returns at `:2141` with the page committed. These are behind
flag files, not on the default route, but the bisect switches are exactly what gets used when
something goes wrong.

---

## 6. One map per pid

Four separate records, all keyed by `DWORD pid`:

```cpp
// MSManualMap.cpp:92-102
std::map<DWORD, CachedBase>  remoteBases;    // base + creation time
std::map<DWORD, std::uintptr_t> progressWords;  // no identity
std::map<DWORD, BridgePage>  bridgePages;    // no identity
// :175-181
DWORD gRearmPid; void *gRearmEntry; unsigned char gRearmPatch[12], gRearmOriginal[12];
```

### R1 — no synchronization at all (High)

`grep -E "std::mutex|lock_guard|unique_lock|CreateMutex|std::atomic"` over
`windows/loaders/` returns nothing. The host is a console **and** tray controller with
background work (`README.md:29-35`), so `start`, `stop` and `watch` can be in flight
concurrently. `std::map` mutation during a concurrent read is a data race, and the failure mode
is not a wrong answer — it is a corrupted map.

### R2 — `start` does not refuse, it overwrites (High)

Covered as M1. Recorded here because it is the core of the one-map invariant: the record is
written unconditionally on success and the previous entry is dropped without teardown.

### R3 — two of the three maps have no process identity (High)

`CachedBase` carries `creation` (`:86-88`) and is checked on reuse (`:3131`). `progressWords`
and `bridgePages` carry a bare address. After Windows recycles the pid:

- `manual_map_progress_address(pid)` (`:6858`) returns a pointer into a **stranger's** address
  space, and the caller reads it as a stage word.
- `manual_map_bridge_address(pid)` (`:6823`) returns a 1 MB region in a stranger's address
  space, and the reader treats it as depth frames.

Neither map is erased when a `start` fails partway, so a failed start leaves records for an
image that never ran.

### R4 — `manual_map_rearm_clear` writes by pid, unchecked (High)

`:6871-6892`

```cpp
if (!gRearmReady || pid == 0 || pid != gRearmPid) return false;
HANDLE process = OpenProcess(PROCESS_VM_OPERATION | PROCESS_VM_WRITE | PROCESS_VM_READ, FALSE, pid);
...
protect_remote(process, gRearmEntry, ..., PAGE_EXECUTE_READWRITE, &previous);
write_remote(process, gRearmEntry + 2, gRearmPatch + 2, 10);
write_remote(process, gRearmEntry, gRearmPatch, 2);
```

`gRearmPid` is a pid and nothing else — no creation time, unlike `CachedBase`. If the target
exits and the pid is reused, `pid != gRearmPid` passes, and this writes a 12-byte jump into the
new process's code at an address that used to be the old process's `d3d11` entry. It does not
read back the bytes at `gRearmEntry` to confirm they still match `gRearmOriginal` before
patching.

Also single-slot: two live target pids, one rearm state. The second map wins and the first can
never be re-armed.

### R5 — `stop` erases before it knows the outcome (Medium)

`:5562-5576`. `remoteBases`, `progressWords` and `bridgePages` are all erased before `:5590`
returns, and the erase happens regardless of whether `DxCacheEnd` returned `ERROR_SUCCESS` at
`:5543`. A failed stop leaves a live image with no record, so no later stop, watch or read can
find it.

### R6 — the record does not name the payload (Medium)

`CachedBase` holds base and creation time. It does not hold the DLL path, the image
`TimeDateStamp`, `SizeOfImage`, or the export that was used. A `start` of a *different* DLL
against a pid that already has a base reuses that base and writes the new image over the old
one (M2), then `stop` calls whatever export the new image happens to carry. There is no point
at which the code can answer "which image is mapped in this pid".

---

## What is right

Worth recording so the fixes above stay proportionate:

- Header parsing is bounded: `e_lfanew` range (`:3087-3094`), section count and `SizeOfImage`
  ceilings (`:3101-3108`), 64 MB file cap (`:126`).
- Relocations refuse a directory that points outside the image (`:599-600`) and bound every
  block against the remaining bytes (`:605-607`).
- Headers are zeroed **before** they cross the process boundary in the private route
  (`:3226-3232`), so no `MZ`/`PE` signature is ever resident.
- Export erasure, metadata scrub, CFG clear and cookie seeding all happen in the shadow image
  before it is written — the ordering is correct (`:3217-3223`).
- `ManualMapArg` carries `structSize` and the stub gates on it, which is the right way to
  survive a host/runtime version skew.
- The entry tail is located by pattern rather than by a hard-coded offset (`:4265-4282`), and
  the code refuses to dispatch when it is not found. That comment records a real bug and the
  fix is the right shape.
- `CachedBase`'s creation-time check (`:3131`) is the correct idea — it is applied in one of
  four places that need it.
- The entry wait drops out when the target exits (`:4618`) instead of sitting out the timeout.
- `NtProtectVirtualMemory` is used for the section protections rather than `VirtualProtectEx`,
  and the trampoline page is allocated writable-only and flipped around each write (`:3660`,
  `:3671-3676`) — the "no standing RWX in the client" rule is genuinely followed on the
  trampoline and the syscall stub page.
- `MSDebugHold` sets `DebugSetProcessKillOnExit(FALSE)` before anything else (`:53`), which is
  the correct order.

## Style and build hygiene (Low)

- `MSManualMap.cpp` includes `<cwchar>` twice (`:24`, `:27`) and `<tlhelp32.h>` twice
  (`:11`, `:1892`).
- Two separate `namespace prismshade::windows {` blocks close and reopen at `:6867-6869`.
- `:4382` logs `"stub-image entry=%llu"` with a literal `0`.
- `:456-464` contains an empty `if` branch with only a comment
  (`// present relay: not the entry the re-arm writes`) followed by a bare `else` — the
  condition is inverted relative to its comment and the block does nothing on one side.

## Not verified

- Nothing was compiled; there is no build check behind any of this.
- No live target was used, so every claim about runtime behaviour is read from the code and
  from the comments in it, not observed.
- `MSWindowsInjector.cpp` was read selectively (~340 of ~1000 lines); the findings attributed
  to it are the ones in the sections read.


---

## 05-addon-menu

# Audit 05 — Add-on menu: effect list, library Load, preset save/export, settings

Read-only audit of `windows/addon/*.cpp` and `*.h`. Nothing was edited or built.
Every finding names the file and line it sits on.

## Scope reviewed

| File | Lines | Role |
|---|---|---|
| `MSMenu.cpp` | 3962 | the whole menu: preset row, effect list, library, settings, keybinds, prefs save |
| `MSMenuModel.cpp/.h` | 812 / 378 | `EffectList`, `preset_files`, `import_target`, `preset_for_folder`, `plan_widget` |
| `MSMenuPrefs.cpp/.h` | 363 / 105 | `Prefs`, parse/serialize/save, `fit_menu_window` |
| `MSEffectFiles.cpp/.h` | 356 / 66 | search paths, duplicate scan, set-aside moves |
| `MSMenuShell.cpp/.h` | 1085 / 155 | widgets, pane, path row, list row |
| `MSAddonEntry.cpp` | 355 | event registration (`reshade_overlay`, `reshade_open_overlay`, init/shutdown) |
| `MSReShadeWidgets.*`, `MSMenuTheme.*`, `MSImGui.h` | 480 / 150 | consulted where the menu calls them |

Callers outside the folder consulted: `windows/controller/MSWindowsController.cpp:190-358`
(the other writer of `loaded-effects.txt` and of the `Shaders\User` mirror).

Method: full read of the effect-list, library, preset and prefs paths; targeted read of
the settings page, keybind sync, window draw and init/shutdown. Nothing compiled, nothing
run.

---

## Ranked findings

| # | Sev | Area | One line |
|---|---|---|---|
| P1 | High | Save as | Saving over an existing name loads that file first, then writes it back: the edits are lost |
| P2 | High | Reload | Preset switch, arrows, Reload, folder change and import all bypass `save_before_reload`; edits age < 1 s are discarded |
| P3 | High | Export | `export_preset` creates a shell dialog with no COM init on the draw thread; the failure is swallowed |
| P4 | High | Preset list | Every `.ini` is listed as a preset, including `ReShade.ini` and `PrismShade.ini` |
| L1 | High | Library Load | Load writes to the search root, the controller re-links the same file into `Shaders\User`: a duplicate every restart |
| L2 | High | Library Load | The `Community` copy branch copies to a parent that is never created; shallow paths fail outright |
| I1 | High | ImGui state | One static `FrameData` cache shared by every `effect_runtime`: foreign handles reach `set_technique_state` |
| C1 | High | Threading | The effect picker thread publishes a `std::vector` and two flags with no atomic and no barrier |
| L3 | Med | Library Load | `overwrite_existing` silently replaces a working file in the live path |
| L4 | Med | Import .fx | Copies into the one destination the Load path's own comment says ReShade ignores |
| L5 | Med | Library Load | `pending_effect` never expires; a failed compile force-enables a later same-named effect |
| P5 | Med | Preset load | Folder change and preset import skip `mirror_preset_effects`, so their techniques never resolve |
| S1 | Med | Prefs | `save_prefs` truncates in place: a crash mid-write loses the whole settings file |
| S2 | Med | Shutdown | `shutdown` flushes prefs but never a dirty preset |
| S3 | Med | Prefs | `initialize` forces `simple_view` on every launch and does not persist the `pass_order_log` reset |
| I2 | Med | Keybinds | `keys.synced` latches on the first runtime; if that is the setup preview, `game_window` never latches |
| E1 | Med | Effect list | Removing a mixed selection says "effects that were off" |
| E2 | Med | Effect list | `EffectList` keeps tag ids across a reload; the remove/restore set silently resets |
| I3 | Med | Uniforms | Matrices larger than 4×4 are clamped to 4×4: wrong widget, wrong values written |
| P6 | Low | Save as | No feedback when the write fails; the modal closes anyway |
| P7 | Low | Export | The dialog runs on the render thread and blocks presentation |
| P8 | Low | Save as | Empty preset path writes the new preset into the process working directory |
| I4 | Low | ImGui | `preset_save_open` is written and never read |
| I5 | Low | ImGui | Tooltips on disabled list rows never show (`AllowWhenDisabled` missing) |
| L6 | Low | Library | Rescan walks two trees on the render thread every 5 s, up to 400 rows drawn |
| L7 | Low | Library | An effect that compiles to zero techniques stays in the library forever |
| H1 | Low | Module ref | `GetModuleHandleExW(FROM_ADDRESS)` is given string data, not a function address |
| D1 | Low | Layout | Duplicate `SameLine()` in `draw_home`; window size is persisted from the drawn size, so it never re-defaults |

---

## P1 — Save-as over an existing name loses the current state (High)

`MSMenu.cpp:946-974`

```cpp
965: const fs::path current = fs::u8path(current_preset_path(runtime));
966: const fs::path folder = current.parent_path();
967: const fs::path target = folder / fs::u8path(clean + ".ini");
968:
969: runtime->set_current_preset_path(target.u8string().c_str());
970: runtime->save_current_preset();
```

`set_current_preset_path` loads the preset it names — the add-on relies on exactly that
in two places: `preset_picker` (`:838-839`) sets the path and then asks for a reload to get
a "full reload", and `add_library_effect` (`:4247-4254`) re-selects the *current* preset to
force a rescan. So when `target` already exists:

1. the path is set to an existing preset,
2. ReShade loads it, replacing every uniform value in memory with that file's,
3. `save_current_preset` writes those values straight back.

The names are not checked for existence, and the only guard on the name is a filter for
`\/:*?"<>|` (`:959-963`). "Save as" onto a name that already exists therefore discards the
work the user was saving, with no dialog and no notice.

Fix: refuse when `fs::exists(target)` and it is not the current file. A confirm dialog is
the friendly version; a refusal notice is the correct minimum. If overwrite is wanted,
copy the current preset into a temp file, set the path, and replace — never load the
target before saving.

Also at `:966`: with no preset loaded, `current` is empty, `parent_path()` is empty and
`target` is a *relative* `"name.ini"` — the process working directory, i.e. the game's
folder. Fall back to `state().addon_directory` and `create_directories` it.

---

## P2 — Every reload path skips the save it has a helper for (High)

`save_before_reload` exists and is correct:

```cpp
// MSMenu.cpp:2112-2120
if (menu.preset_dirty) {
   runtime->save_current_preset();
   menu.preset_dirty = false;
}
```

It is called from exactly three places: `set_performance_mode` (`:2128`),
`keep_one_copy` (`:2205`) and `put_duplicates_back` (`:2224`). The paths that re-read the
preset file do not call it:

| Path | Line | What it does |
|---|---|---|
| preset picker selection | `:836-841` | `set_current_preset_path` + reload |
| `step_preset` (arrows) | `:938-941` | `mirror_preset_effects` + set path + reload |
| Reload button (`MS_ICON_REFRESH`) | `:1639-1642` | `reload_effect_next_frame` |
| "Reload effects" (Home) | `:2387` | `reload_effect_next_frame` |
| folder change, preset-file branch | `:3165-3170` | `switch_to_preset` |
| folder change, copy branch | `:3193-3202` | save, copy, set path |
| preset import | `:1496-1497` | set path, clear dirty |

`save_preset_when_settled` waits `kPresetSaveDelaySeconds = 1.0` and `IsAnyItemActive()`
(`:561-571`). Any of the above pressed within a second of a slider or toggle — the common
case when an effect looks wrong and the user switches preset — writes the *old* file over
the in-memory values and the edit is gone with no trace.

Fix: call `save_before_reload(runtime)` at the top of each row of that table. Five one-line
inserts; no new state.

---

## P3 — Export cannot work on the draw thread (High)

`MSMenu.cpp:978-1021`

```cpp
988:  IFileSaveDialog *dialog = nullptr;
989:  if (FAILED(CoCreateInstance(CLSID_FileSaveDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&dialog)))
990:      || dialog == nullptr) {
991:     return false;
992:  }
```

Both file pickers in this file initialise COM on their own thread before creating anything:
`pick_preset_files:1034` and `pick_effect_files:1225` call
`CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE)` and
`CoUninitialize` (`:1087-1089`, `:1279-1281`). `export_preset` does not, and it is called
straight from the draw path (`preset_row:1632-1634`), which runs on ReShade's overlay
thread. A thread with no COM apartment gets `CO_E_NOTINITIALIZED` from
`CoCreateInstance`; a thread initialised MTA also fails, because `IFileSaveDialog` is STA.

The return value is then thrown away by the caller:

```cpp
// MSMenu.cpp:1632-1634
if (material_button(MS_ICON_FOLDER "##export_preset", ImVec2(button, button))) {
   export_preset(runtime);
}
```

So the button either works or does nothing, and the user cannot tell which.

Fix: the smallest correct change is `HRESULT apartment = CoInitializeEx(...)` at the top
of `export_preset`, `CoUninitialize()` only when `SUCCEEDED(apartment)`, and honour
`RPC_E_CHANGED_MODE` by refusing with a notice instead of creating the dialog. The proper
change reuses the existing `PresetImport` thread pattern with a save dialog, which also
fixes P7.

Return a `bool` the caller reports: on failure set a `Notice` ("Windows could not show the
save dialog" / "The preset was not copied"), on success name the file.

---

## P4 — The preset list contains ReShade's own configuration (High)

`MSMenuModel.cpp:317-346`

```cpp
323: bool is_preset = entry.is_regular_file(error) && entry.path().extension() == ".ini";
```

No content check. `looks_like_preset` already exists and is already used on import
(`read_preset:459-477`), but `preset_files` never calls it. The shipped layout puts
`ReShade.ini` and `PrismShadePreset.ini` in the same folder (`dist/.../bin/`,
`client/`), and `PrismShade.ini` lands there too (`kPrefsFileName`, `:67`, written beside
the add-on).

Consequences:

- the picker (`:826`, `:833-842`) lists `ReShade.ini` and `PrismShade.ini` as presets and
  loads one on click — a preset with no `Techniques` line, so the chain empties;
- the arrows (`step_preset:923-942`) step onto them, so "next preset" can clear the user's
  effects;
- `preset_for_folder` (`MSMenuModel.cpp:536-541`) does check content, so the two disagree
  about what a preset is.

Fix: in `preset_files`, skip a candidate whose size is 0 or above `kMaxPresetBytes`, and
keep it only when `read_limited` + `looks_like_preset` pass. It is one `read_limited` call
per `.ini` per folder listing, which is already the cost of `preset_for_folder`.

---

## L1 — Library Load manufactures a duplicate on every restart (High)

`MSMenu.cpp:4197-4257` versus `MSWindowsController.cpp:353-354`

```cpp
// add-on, on Load:
4203: const fs::path target = menu.addon_directory / "reshade-shaders" / "Shaders";
...
4218: fs::copy_file(entry.source, target / entry.source.filename(), ...);
4241: append_loaded(relative);

// controller, on every start:
353: mirror_preset_effects(person, shaders / L"User", currentPreset);
354: mirror_loaded_effects(person, shaders / L"User");
```

`append_loaded` writes the effect into `%LOCALAPPDATA%\PrismShade\loaded-effects.txt`, and
`mirror_loaded_effects` reads that file at the next start and links the *same* effect into
`<kit>\reshade-shaders\Shaders\User\...`. The Load path has already put a copy at
`<kit>\reshade-shaders\Shaders\...`. Both are under the single search glob
`.\reshade-shaders\Shaders\**` (`MSWindowsController.cpp:327`), so ReShade loads the file
twice — which is precisely the condition `duplicate_effects` reports and "Keep one copy of
each" tries to fix. Loading one library effect therefore guarantees a duplicate notice on
the next launch.

The add-on knows about the split: `add_library_effect:4200-4202` says copying into `User`
"looked equivalent and was not — ReShade never picked those files up on reload". That is
true mid-session, but the controller's mirror runs at start, where it does work. Two
writers, two destinations, one name.

Fix: one destination, decided once. Either `add_library_effect` copies into
`Shaders\User` (matching the controller and `import_effects:1335`) and accepts the reload
limitation, or `mirror_loaded_effects` skips a name that already exists at the kit root.
Deleting the copy in the root is not safe; skipping the second link is.

---

## L2 — The `Community` branch copies to a directory that does not exist (High)

`MSMenu.cpp:4203-4219`

```cpp
4205: fs::create_directories(target, error);            // only the root
4207: const fs::path relative = entry.relative;
4208: if (!relative.empty() && *relative.begin() == L"Community") {
4209:    fs::path root;
4210:    int parts = 0;
4211:    for (const auto &part : relative) {
4212:       root /= part;
4213:       if (++parts == 4) break;
4214:    }
4215:    fs::copy(entry.root / root, target / root,
4216:       fs::copy_options::recursive | fs::copy_options::overwrite_existing, error);
```

`entry.relative` is relative to the library root (`refresh_library:4155`), so a two- or
three-component Community path leaves `root` naming the *file*, not a pack folder. Then
`target / root` has a parent under `target` that was never created — `create_directories`
at `:4205` only makes `target`. `std::filesystem::copy` does not create intermediate
parents above its destination. A four-component path leaves `root` a directory one level
below `Community\Pack`; its parent chain is still missing.

Result: the branch the comment says exists for packs either fails with an error that is
reported as "Could not load ...: <system message>" or, when the parents happen to exist
from an earlier run, recursively copies a whole pack tree on a single "Load" click.

Fix: `fs::create_directories((target / root).parent_path(), error)` before the copy, and
compute `root` as the pack directory explicitly (for `Community\Pack\...`, `root` is
`Community\Pack` — two components), not "the first four components whatever they are".

---

## I1 — One static frame cache serves every runtime (High)

`MSMenu.cpp:4549-4560`

```cpp
4553: static FrameData cached;
4554: static ULONGLONG cachedAt = 0;
4555: const ULONGLONG cachedNow = GetTickCount64();
4556: if (cached.techniques.empty() || cachedNow - cachedAt >= 150) {
4557:    cached = read_frame(runtime);
4558:    cachedAt = cachedNow;
4559: }
4560: FrameData &frame = cached;
```

`FrameData` is a list of `effect_technique` handles, and handles belong to one
`effect_runtime`. The menu is registered per runtime (`MSAddonEntry.cpp:375`), the grain
textures are keyed by runtime (`MSMenu.cpp:52`, `4591-4623`), and ReShade creates one
runtime per swap chain — the setup preview is a second one. With two runtimes both drawing
the same window, the second can read the first's cached handles for up to 150 ms and pass
them to `set_technique_state`, `reorder_techniques` and `reset_uniform_value`.

That is not a stale display; it is a foreign handle crossing into a different runtime's
technique table. The visible symptom would be a toggle that flips another window's effect
or a crash inside ReShade.

Fix: key the cache on `runtime` (`std::unordered_map<effect_runtime *, FrameData>`, the
same shape as `grain_textures`), or drop the cache and read every frame. The comment's
premise — "~1000 techniques, sixty times a second" — argues for the map.

Related, same function: `cached.techniques.empty()` forces a full re-read every frame while
there is nothing loaded, which is the cheap case and fine.

---

## C1 — The effect picker publishes a vector across threads unsynchronised (High)

`MSMenu.cpp:1369-1382` writes, `:1424-1439` reads:

```cpp
// picker thread
1375: menu.effect_import_result = picked.result;
1376: menu.effect_import_files = std::move(picked.files);
1377: menu.effect_import_running = false;
1378: menu.effect_import_ready = true;

// draw thread
1428: if (!menu.effect_import_ready) return;
1432: menu.effect_import_ready = false;
1434: if (SUCCEEDED(menu.effect_import_result) && !menu.effect_import_files.empty())
1435:    import_effects(runtime, menu.effect_import_files);
```

`effect_import_ready`, `effect_import_running` and `effect_import_result` are plain
`bool`/`HRESULT`, and `effect_import_files` is a `std::vector` whose buffer pointer,
size and capacity are written by one thread and read by the other. There is no atomic, no
fence, no lock. This is a data race on a heap pointer: the draw thread can observe
`ready == true` (or read the vector) before the vector's pointer is visible, and read a
stale or torn value.

The preset picker next door does it correctly and is worth copying verbatim:

```cpp
// MSMenu.cpp:190-196, 1104-1106, 1524
std::atomic<bool> finished{false};
picker.result = picked.result;      // then:
picker.finished.store(true, std::memory_order_release);
// drawing thread:
picker.picking && picker.finished.load(std::memory_order_acquire);
```

Fix: give `effect_import_ready` a release store / acquire load (and make it
`std::atomic<bool>`), read it before touching the vector, and either move the vector out
under the same barrier or reuse the `PresetImport` struct for both pickers. The simplest
correct change is to make `effect_import` its own `PresetImport`-shaped struct and delete
the duplicate.

---

## L3 — Load overwrites a live file without asking (Med)

`MSMenu.cpp:4218-4227`

```cpp
4218: fs::copy_file(entry.source, target / entry.source.filename(),
4219:    fs::copy_options::overwrite_existing, error);
```

An effect of the same file name already in `reshade-shaders\Shaders` is replaced with the
library copy. If that file was hand-edited, or is a different version the preset was tuned
against, the user's version is gone with no notice. `import_effects` takes the opposite
decision a few dozen lines earlier and documents why (`:1286-1288`,
`:1318-1321`: a file already present is counted and left alone).

Fix: match `import_effects`: `copy_options::none`, and on `file_exists` treat it as
"already loaded" (or ask). Report the count in the notice the way `import_effects` does.

---

## L4 — Import .fx uses the destination the Load path rejects (Med)

`MSMenu.cpp:1331-1340` versus `:4247-4254`

```cpp
// import_effects
1335: const fs::path live = menu.addon_directory / "reshade-shaders" / "Shaders" / "User";
1336: fs::create_directories(live, mirrorError);
1338: fs::copy_file(source, live / source.filename(), ...);
...
1346: runtime->reload_effect_next_frame(nullptr);

// add_library_effect, about the same folder
4200-4202: // "Copying into a 'User' subfolder looked equivalent and was not -
            // ReShade never picked those files up on reload."
4247-4254:  // Re-selecting the preset is the full reload that does rescan.
            const std::string current = current_preset_path(runtime);
            if (!current.empty()) runtime->set_current_preset_path(current.c_str());
            runtime->reload_effect_next_frame(nullptr);
```

Two paths with the same job, disagreeing on both the destination and the reload recipe.
`import_effects` writes to `User` and only calls `reload_effect_next_frame`, which
`add_library_effect`'s comment says is not enough for a file that appeared after start-up;
`add_library_effect` writes to the root and re-selects the preset.

Fix: one helper — `stage_effect_file(source, relative)` — used by both, with the
re-select-then-reload recipe inside it, and one destination. Given the controller already
mirrors into `User`, `User` is the destination that survives a restart; the comment at
`:4200` then needs rewriting to say *why* the root was tried, not that `User` is dead.

---

## L5 — A failed compile arms the next same-named effect (Med)

`MSMenu.cpp:4242-4244`, `:4259-4276`

```cpp
4242: menu.pending_effect = ascii_lower(entry.name);
4243: menu.pending_technique = effect_technique(entry.source);
...
4263: for (const TechniqueView &technique : frame.techniques) {
4264:    if (ascii_lower(technique.effect_name) != menu.pending_effect) continue;
4265:    if (!menu.pending_technique.empty() && technique.name != menu.pending_technique) continue;
4266:    if (!technique.enabled) { runtime->set_technique_state(technique.handle, true); ... }
4270:    menu.pending_effect.clear();
```

`pending_effect` is cleared only on a match. A shader that fails to compile — the exact
failure the "Load" button exists to surface — leaves it set forever. Any later effect with
that file name (a different preset, a re-installed pack, a fixed build) is then switched on
by the *first* frame it appears, without the user asking, and `mark_preset_dirty` writes it
into the preset one second later.

Fix: stamp `pending_effect` with the tick count it was set (`ULONGLONG`, like
`library_scanned`), and clear it after ~10 s or on a reload that produced no matching
technique. If `get_technique_count` can be compared before/after, clearing on "reload
finished and the name is absent" is better still.

---

## P5 — Folder change and preset import never mirror effects (Med)

`MSMenu.cpp:3141-3145`, `1496-1497`

```cpp
3141: void switch_to_preset(effect_runtime *runtime, const fs::path &preset)
3142: {
3143:    runtime->set_current_preset_path(preset.u8string().c_str());
3144:    state().preset_dirty = false;
3145: }
```

`preset_picker` (`:837`) and `step_preset` (`:938`) call `mirror_preset_effects(file)`
first, for the reason written at `:847-849`: ReShade only compiles what it can see, so a
preset whose effects are installed but not copied into the search path loads with
techniques that never resolve. `switch_to_preset` — used by both branches of
`change_presets_folder` (`:3166`, `:3202`) and by nothing else — skips it, as does
`import_presets` before its `set_current_preset_path` at `:1496`.

So importing a preset from a friend, or pointing the Presets box at a folder of presets,
loads an empty chain where opening the same file from the picker would work.

Fix: put `mirror_preset_effects` inside `switch_to_preset` and call it from
`import_presets` before the path change. Then delete the two call sites at `:837` and
`:938` so there is one place that knows the rule.

---

## S1 — Settings are truncated in place (Med)

`MSMenuPrefs.cpp:406-417`

```cpp
406: bool save_prefs(const std::filesystem::path &path, const Prefs &prefs)
407: {
408:    std::ofstream file(path, std::ios::binary | std::ios::trunc);
409:
410:    if (!file) return false;
411:
412:    file << serialize_prefs(prefs);
413:
414:    return static_cast<bool>(file);
415: }
```

`trunc` empties the file before a single byte is written. A crash, a power loss, a full
disk or an antivirus scan inside the write leaves `PrismShade.ini` empty or half-written,
and `parse_prefs` then returns defaults: accent, tone, scale, opacity, window geometry,
shortcuts, corner, frame limit — all of it, silently. `save_prefs_if_changed`
(`MSMenu.cpp:4578-4587`) calls this repeatedly during normal use, so the window is entered
often, not just at shutdown.

Fix: write `PrismShade.ini.tmp` in the same folder, `FlushFileBuffers`, close, then
`ReplaceFileW` (or `MoveFileExW(MOVEFILE_REPLACE_EXISTING)`) onto the real name. Fifteen
lines, no new state. `load_prefs` needs no change.

Second, smaller gap in the same file: `save_prefs` does not create the parent directory.
`initialize` sets `prefs_file = addon_directory / kPrefsFileName` (`:4631`) and the add-on
directory exists by construction, so this is theoretical — but the same function is the
one to fix once, not once per caller.

---

## S2 — Shutdown saves preferences but not the preset (Med)

`MSMenu.cpp:4654-4683`

```cpp
4654: void shutdown()
4655: {
...
4661:    if (!same_prefs(menu.prefs, menu.written_prefs)) {
4662:       save_prefs(menu.prefs_file, menu.prefs);
4663:    }
```

`menu.preset_dirty` is never consulted. `save_preset_when_settled` (`:4749`) runs at the
end of the overlay draw with a one-second delay, so the last edit before the game is
closed, or before the overlay is hidden if ReShade stops firing `reshade_overlay`, is
dropped. The preset file keeps the old value and the change is unrecoverable.

Fix: in `shutdown`, before the prefs block:

```cpp
if (menu.preset_dirty) { /* runtime is not reachable here */ }
```

`shutdown` has no `effect_runtime`, so the honest fix is above it: flush in `close_view`
(`:2641-2652`) and in `on_open_overlay(open == false)` (`:4792`), where the runtime is in
hand. Both are one `save_before_reload(runtime)` call, and together they cover the hide
path and the quit path (ReShade closes the overlay before unloading add-ons).

---

## S3 — Two preferences are rewritten on every launch (Med)

`MSMenu.cpp:4625-4652`

```cpp
4632: load_prefs(menu.prefs_file, menu.prefs);
4633: // "The pass-order page switch is gone; make sure a flag left by an older build
4634: //  cannot keep the stub writing files."
4635: menu.prefs.pass_order_log = false;
4636: sync_pass_order_flag(menu.prefs);
4637: // "Every launch starts with PrismShade; the legacy editor remains an explicit action."
4638: menu.prefs.simple_view = true;
4639: menu.written_prefs = menu.prefs;
4640: sync_pass_order_flag(menu.prefs);          // second call, identical
...
4646: bool previous_default = pink_default || soft_blue_default;
4648: if (previous_default) { ...copy new accent... }
```

Three separate problems in twenty lines:

1. `pass_order_log` is forced false in memory but `written_prefs` is captured *after*
   the assignment, so `save_prefs_if_changed` never sees a difference and the stale
   `PassOrderLog=1` stays in the file for the life of the install, re-read and re-cleared
   every launch. The flag itself is removed from `%TEMP%` (`sync_pass_order_flag`), so
   the effect is invisible; the file is just wrong.
2. `simple_view` is forced true *and* captured in `written_prefs`, so the preference can
   never be persisted as false. `on_open_overlay:4779` and `toggle_window:2700` still
   branch on it, and `draw_switch_tab:4761` ("Open the simple view") sets it — to a value
   the next launch discards. Either persist it or delete the setting and the branch.
3. The accent migration runs *after* `written_prefs = prefs` (`:4639` vs `:4648`), so a
   migrated accent is dirty on the first frame and gets written — which happens to work,
   but by accident. Move the migration above the `written_prefs` assignment and the
   ordering is explicit.

Also `sync_pass_order_flag` is called twice with the same argument (`:4636`, `:4641`) —
harmless, and evidence the block was edited in a hurry.

Fix: compute the final `Prefs` first (migration, forced values), then
`sync_pass_order_flag(menu.prefs)`, then `menu.written_prefs = menu.prefs` — unless a
forced value actually differs from what was loaded, in which case leave it dirty so it is
written once. One `bool changed_on_load`.

---

## I2 — Keybind latch is global, so a preview runtime can eat it (Med)

`MSMenu.cpp:2523-2541`

```cpp
2534: if (!keys.synced) {
2535:    keys.synced = true;
2536:    HWND window = static_cast<HWND>(runtime->get_hwnd());
2537:
2538:    if (is_game_overlay(window)) {
2539:       keys.game_window = window;
2540:       keys.input_message = RegisterWindowMessageW(...);
2541:    }
```

`sync_keybinds` is called from `draw_overlay` for whichever runtime draws first.
`is_game_overlay` refuses the setup preview's ordinary window (`:2478-2486`), which is the
point — but `keys.synced` is then latched anyway, and every later sync returns early on the
`sync_countdown` path without ever retrying `game_window`. With the preview open first, or
with two runtimes in any order that puts the preview first, the in-game path never gets:
`update_input_chord` returns at `:2583`, the launcher never posts, and the overlay key over
the game does nothing for that session.

`keys` is also shared between runtimes: `loaded`/`wanted` are read from one runtime's config
and used to answer `on_open_overlay` for all of them.

Fix: keep the first-run config read, but latch `game_window` independently:
`if (keys.game_window == nullptr && is_game_overlay(window)) { ... }` on every sync
(the check is two `GetClassNameW`/`GetWindowLongPtrW` calls every 60 frames). For the
multi-runtime case, move `Keybinds` into the per-runtime map alongside the grain texture.

---

## E1 — Removal notice lies about a mixed selection (Med)

`MSMenu.cpp:1722-1725`

```cpp
1722: bool single = techniques.size() == 1;
1723: std::string text = single ? "Removed " + techniques.front()->label + "."
1724:                           : "Removed " + std::to_string(techniques.size()) + " effects that were off.";
```

The multi-selection path is reached two ways: "Remove effects that are off (N)"
(`:1852-1862`, all off — the text is right) and any multi-select removal the row menu
grows later. It has no select-many UI today, so the wrong text is not reachable *yet* —
but `remove_effects` is the public-shaped helper and already takes a mixed vector.

Fix: build the text from the data: `n on, m off` when both are present, "N effects" when
one kind. Three lines, and the sentence stays true when multi-select lands.

---

## E2 — Effect-list state resets on a rename and survives a reload (Med)

`MSMenuModel.cpp:13-41`

```cpp
16: if (preset != preset_) {
17:    preset_ = preset;
18:    used_.clear();
19: }
```

The list's identity is the preset *path string*. Two consequences:

- `save_preset_as` changes the path (`MSMenu.cpp:969`), so every `remove()`-ed effect is
  forgotten the moment the preset gets a new name, even though the technique states are
  unchanged. The comment on the class says removal lasts "until another preset loads"
  (`MSMenuModel.h:29-31`) — a rename is not another preset.
- A reload keeps `used_` full of old `effect_technique` handles. `shown_` filters by what
  is present, so the display self-heals, but `used_` grows with dead ids for the life of
  the session (one entry per reload per enabled technique).

Fix: key `used_` on names rather than handles, or clear it on a reload the add-on knows
about (`menu.list = EffectList{}` next to `duplicate_scan.stale = true` at `:1640`). The
name-keyed form fixes both bullets; handles are already re-resolved by name in
`undo_removal:1737`.

---

## I3 — Large matrices are silently truncated (Med)

`MSMenuModel.cpp:277-278`, `MSMenu.cpp:628-637`, `666-676`

```cpp
277: plan.rows = static_cast<int>(std::max(1u, std::min(rows, 4u)));
278: plan.columns = static_cast<int>(std::max(1u, std::min(columns, 4u)));
```

`kMaxComponents` is 16 (`MSMenu.cpp:66`) and `read_value`/`write_value` clamp to it
(`:505`, `:533`), so nothing goes out of bounds in this file. But the widget is built from
the *clamped* 4×4 and writes back only those 16 floats:

- a `float4x4` is exact, so the common case is right;
- an 8×4 or 8×8 uniform (some lighting and LUT effects use them) draws a 4×4 grid labelled
  as the whole uniform, edits rows 0-3, and `write_value` sends 16 of the 32/64 components.
  The remaining components keep whatever was in `UniformValue`, which is zero — so dragging
  one cell zeroes the rest of the matrix in the effect.

Fix: if `rows * columns > kMaxComponents`, draw a disabled line naming the size ("16 floats;
edit this effect in ReShade's editor") instead of a partial grid. Reading and writing a
partial uniform is worse than refusing to.

Related, same clamp: `draw_float_widget`'s `slider`/`drag` pass `plan.rows` as the component
count (`:650-657`), so a 4×4 matrix annotated `ui_type = slider` edits its first row only
and writes four floats back. Same fix: refuse the multi-row case for scalar widgets.

---

## P6 — Failed writes are invisible (Low)

`MSMenu.cpp:1653-1658`

```cpp
1653: if (entered || ImGui::Button("Save")) {
1654:    if (save_preset_as(runtime, menu.preset_save_name)) {
1655:       menu.preset_save_open = false;
1656:       ImGui::CloseCurrentPopup();
1657:    }
1658: }
```

`save_preset_as` returns false only for an empty name (`:955-957`). Everything after that
is unconditional: the path is set, the save is called, `true` is returned. `save_current_preset`
returns `void`, so a full disk, a read-only folder or an ACL refusal closes the modal and
says nothing. The user believes the preset exists.

Fix: after `save_current_preset`, check `fs::is_regular_file(target, error)` (and a size
above zero) and return false with a `Notice` naming the folder when it is not there. With
P1's existence check in place this is the only remaining failure the user can hit.

---

## P7 — Export blocks the overlay (Low)

`MSMenu.cpp:1005`

```cpp
1005: if (SUCCEEDED(dialog->Show(static_cast<HWND>(runtime->get_hwnd())))) {
```

`Show` is modal and runs on the thread that presents the overlay. For as long as the save
dialog is open, the overlay does not present — the same problem the preset and effect
pickers were moved to their own threads to avoid (`:1028-1030`, `:1094-1096`,
`:1384-1385`). The overlay is topmost over the game, so the dialog appears over a frozen
game view.

Fix: reuse `PresetImport` with a `save` flag and an `IFileSaveDialog` in the thread body.
The COM fix from P3 falls out of it.

---

## P8 — Empty preset path writes to the working directory (Low)

Covered with P1; recorded here because it is a separate reachable state. With no preset
loaded, `current` is empty and `folder` is empty (`:966-967`), so the new preset lands in
the game's working directory, where neither the picker nor the controller will ever find
it, and `set_current_preset_path` points ReShade at a relative path for the rest of the
session.

---

## I4 — `preset_save_open` is dead (Low)

`MSMenu.cpp:309`, `1623`, `1655`, `1663`

Set true on the button, set false on Save and Cancel, never read. The modal is opened and
closed by ImGui (`OpenPopup`/`CloseCurrentPopup`), so Escape leaves the flag true with no
consequence — today. It is a trap for the next person who adds `if (preset_save_open)` and
gets a modal that never reopens after an Escape.

Fix: delete the field and the three assignments.

---

## I5 — Tooltips on disabled rows cannot show (Low)

`MSMenu.cpp:595-597`, `:628`

```cpp
584: ImGui::BeginDisabled(!fully_visible);
...
595: bool toggle_hovered = ImGui::IsItemHovered();
596: float shown = toggle_progress(*enabled);
597: ImGui::SetItemTooltip(*enabled ? "Turn off" : "Turn on");
```

Inside `BeginDisabled`, `IsItemHovered()` is false and `SetItemTooltip` inherits the item's
disabled state. For the half-visible row at the clip boundary the tooltip is the one thing
that would explain the dimming, and it is the one thing that never draws.

Fix: `ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)` at `:595` and `:628`, and
gate `SetItemTooltip` on that. The pattern already exists in this file (`:719-720`,
`:1574`).

---

## L6 — Library rescan on the render thread (Low)

`MSMenu.cpp:2340-2344`, `4150-4177`

```cpp
2341: if (menu.library_scanned == 0 || now - menu.library_scanned > 5000) {
2342:    refresh_library(frame.techniques);
```

Two recursive walks (`user-effects\Shaders` and `<kit>\reshade-shaders\Shaders`) plus a
flat walk of `user-effects`, each `is_regular_file` a syscall, inside the draw call. On a
full Community install that is thousands of stats every five seconds, on the same thread
that presents the overlay, with no budget and no cancellation. `library_rows` then draws up
to 400 rows (`:2359`) with a `std::string` per row.

Fix: keep the 5-second cadence but cache the walk's result keyed on the two directory
`last_write_time`s, so the common case is two stats instead of thousands. A background
thread is the larger change and is not needed at this size.

---

## L7 — An effect that compiles to nothing stays in the library (Low)

`MSMenu.cpp:4136-4147`

```cpp
4136: std::set<std::string> loaded;
4137: for (const TechniqueView &technique : techniques) {
4138:    loaded.insert(ascii_lower(technique.effect_name));
```

An effect file whose technique list is empty — a helper `.fx` that only defines functions,
or a file that failed to compile — never contributes an `effect_name`, so it is never
"loaded" and the library lists it forever. Each "Load" click recopies it and reloads the
whole chain.

Fix: also insert the names of files that were *copied* into the live path (the
`loaded-effects.txt` lines, already maintained), or scan the live search path for file
names rather than going through techniques. The file-name set is what the library is
missing from.

---

## H1 — Module reference taken from string data (Low)

`MSMenu.cpp:1176`, `:3031`

```cpp
1176: bool referenced = GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS, kImportTitle, &module) != FALSE;
```

with

```cpp
99: constexpr wchar_t kImportTitle[] = L"Import custom presets";
```

`lpModuleName` under `FROM_ADDRESS` is documented as an address *inside* the module, and
every other call in this file passes a function address:

```cpp
// MSMenu.cpp:1395-1396
GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS,
   reinterpret_cast<LPCWSTR>(&effect_picker_thread), &module);
```

Passing array data happens to work because the literal lives in the add-on's `.rdata` —
until a compiler folds the literal somewhere else, or someone edits the constant to a
pointer. Then `GetModuleHandleExW` fails, `start_preset_import` reports "Windows could not
open the file picker" and the import button is dead.

Fix: `reinterpret_cast<LPCWSTR>(&preset_picker_thread)` at `:1176` and
`reinterpret_cast<LPCWSTR>(&addon_module)`-equivalent at `:3031` — the address of a
function that certainly lives in the module being asked about.

---

## D1 — Small layout/persistence edges (Low)

- `MSMenu.cpp:2389-2390`: `ImGui::SameLine()` twice with no item between, so the following
  button starts one extra `ItemInnerSpacing` to the right of where the row intends. Delete
  one.
- `MSMenu.cpp:4527-4533`: the drawn window size is written back into `prefs.width/height`
  every frame, so `Prefs::width == 0` ("default for the screen", `MSMenuPrefs.h:59-62`) is
  only ever honoured for one frame. On a monitor change the old size is carried over and
  `fit_menu_window` clamps it, which permanently shrinks the stored size. Only write the
  size back when the user resized (compare against the value handed to
  `SetNextWindowSize`), and let `0` keep meaning "choose for this screen".
- `MSMenu.cpp:1625`: the default Save-as name is `"<stem> copy"`, and after a Save-as the
  stem is already `"x copy"` — a second Save-as proposes `"x copy copy"`. Use the stem as
  typed with `(2)` numbering, the way `import_target` already does it
  (`MSMenuModel.cpp:489-491`).

---

## What is right

Worth recording so the fixes stay proportionate:

- `EffectList` is small and honest about its one piece of state (`MSMenuModel.cpp:13-56`);
  `remove`/`restore` are O(n) on a list that is at most a few hundred entries, and the
  ordering functions (`move_in_order`, `listed_neighbor`, `all_effects_order`) are pure and
  testable.
- `preset_files` sorts without regard to case (`MSMenuModel.cpp:330-343`), matching the
  macOS overlay's ordering rule.
- `import_target` (`:479-511`) is the right shape: name collision resolved by suffix,
  identical content recognised and not copied twice, a 99-copy ceiling. `import_presets`
  uses it and reports every refusal with the file name.
- `read_preset`/`looks_like_preset` (`:407-477`) validate content, cap the size at 4 MB,
  strip a BOM and read `Techniques`/`TechniqueSorting` in the global section only. This is
  the function P4 should be calling.
- `read_reshade_string` (`MSMenuModel.h:230-259`) gets the two-call contract right,
  including the "only re-ask when the copy filled the buffer" rule.
- The preset picker's threading model (`PresetImport`: atomic `finished` with
  release/acquire, module refcount held by the thread, `FreeLibraryAndExitThread`) is
  correct and is the model C1 should copy.
- `save_preset_when_settled` and `save_prefs_if_changed` both wait for
  `!IsAnyItemActive() && !IsMouseDown()`, so a drag does not rewrite a file per frame.
- `fit_menu_window` (`MSMenuPrefs.cpp:230-239`) clamps position and size against the
  display in one place, and `draw_simple_window` uses it for both the initial placement and
  the drag.
- `parse_prefs` clamps every numeric field and ignores unknown keys
  (`MSMenuPrefs.cpp:102-190`), so a hand-edited or older `PrismShade.ini` cannot produce an
  unusable window.
- `find_effect_files`/`duplicate_effects` (`MSEffectFiles.*`) bound their walks, dedupe
  overlapping search folders, and record every set-aside move so `put_back` can undo it.
- The keybind sync (`MSMenu.cpp:2523-2573`) has the right three-way model — in step,
  rewrite, adopt — and explains in one comment why ReShade's own save puts the loaded
  chord back.

---

## Not verified

- Nothing was compiled; there is no build check behind any line number here.
- No live ReShade session was driven, so the claims that depend on host behaviour are read
  from this code and its comments, not observed:
  - that `set_current_preset_path` loads the file it names (P1). The evidence is the
    add-on's own reliance on it at `:838-839` and `:4247-4254`; a live check is one
    Save-as onto an existing name.
  - that `reshade_overlay` stops firing while the overlay is closed (S2). The shutdown
    half of that finding does not depend on it.
  - that the overlay thread has no COM apartment (P3). Read from the absence of any
    `CoInitializeEx` outside the two picker threads; a host that initialises STA for
    add-on callbacks would make export work and the finding moot.
- `MSReShadeWidgets.cpp` and `MSMenuTheme.cpp` were consulted only where the menu calls
  them; their internals are not audited here.
- The DLSS page, performance page and launcher window were read only where they touch the
  effect list and preferences.


---

## 07-launcher

# Audit 07 — Launcher backend: payload, kit, depth, control, DLSS, shaders, settings

Read-only audit. No source file was edited. Nothing was built or run against a live
session. Every finding names the file and line it lives on.

Scope:

| Area | Files |
|---|---|
| payload extraction / discard | `launcher/src-tauri/src/payload.rs`, `launcher/src-tauri/src/bin/payload_crypt.rs` |
| kit detection | `launcher/src-tauri/src/kit.rs`, `launcher/src-tauri/src/processes.rs` |
| depth supervisor | `launcher/src-tauri/src/depth.rs` |
| control start / stop | `launcher/src-tauri/src/control.rs`, `launcher/src-tauri/src/lib.rs` |
| DLSS 5 install / journal | `launcher/src-tauri/src/dlss5.rs`, `launcher/src-tauri/src/lib.rs` |
| shaders and mirror | `launcher/src-tauri/src/shaders.rs`, `launcher/src-tauri/src/payload.rs`, `launcher/src/effects.ts` |
| settings | `launcher/src-tauri/src/settings.rs`, `launcher/src-tauri/src/lib.rs`, `launcher/src/api.ts`, `launcher/src/App.tsx` |
| supporting reads | `launcher/src-tauri/src/offsets.rs`, `launcher/src-tauri/src/elevation.rs`, `launcher/src-tauri/src/captures.rs` |

Method: full read of every Rust file under `launcher/src-tauri/src`, every page and
state file under `launcher/src`, and the `windows/` pieces each command drives. The
packaged `.pskit` payload in `out/spoofed/PrismShade.exe` was decrypted with the
build's own `out/payload.key` and listed, so the shipped kit contents below are not
an assumption. No `cargo test`, `npm test`, typecheck or live run was performed.
The existing UI and DLSS audits (`15-launcher-ui.md`, `16-dlss.md`) cover their
areas in more depth; this report records the backend-side facts and cross-references
them where a finding is shared.

---

## Ranked summary

| # | Sev | Area | Finding |
|---|---|---|---|
| L1 | **High** | depth | The supervisor passes `host` instead of `--inject`; the merged runtime reads that as “no role” and starts a **controller**, so no stub is ever mapped — and if one is already running it exits 0, which the supervisor reads as a successful map |
| L2 | **High** | kit | The shipped kit has no `injector.exe`, but the payload marker, `find_beside` and `set_kit_dir` all require one; a leftover kit is never accepted and a folder kit cannot be selected |
| L3 | **High** | kit / status | `session_status` ignores the embedded kit and looks only at stored settings; on a single-file build it watches the wrong process name and never sees a session |
| L4 | **High** | processes | `processes::snapshot` locks itself to the first overlay name it is given; callers pass different names, and `PrismShadeRuntime.exe` means controller, overlay and depth host all at once |
| L5 | **High** | control | `clear_stale_overlays` can close the controller, but `start_session` keeps the pre-cleanup snapshot and early-returns as if it were still running |
| L6 | **High** | payload / shutdown | Exit closes windows, then immediately deletes the kit without waiting; a held DLL makes `discard` fail silently, and a failed `kit()` is cached as “no kit” for the rest of the process |
| L7 | **Med-High** | payload | `discard` deletes `%LOCALAPPDATA%\PrismShade\kit` on every exit, including when that folder is the kit the person selected |
| L8 | **Med** | depth | Host commands have no timeout and `stop` cannot cancel a host that hangs; one stuck map freezes the supervisor permanently |
| L9 | **Med** | offsets | Update offsets requires `prismshade-injector.exe`, which the shipped payload does not contain; the button fails immediately |
| L10 | **Med** | kit | `reshade` is inferred from `dxgi.dll`, which in the shipped kit is the proxy, not ReShade; Start also checks only injector and overlay, not the runtime DLL, stub or addon |
| L11 | **Med** | DLSS journal | Backup failure is silent and the target is overwritten anyway; Remove ignores restore errors and then deletes the journal, state and all backups |
| L12 | **Med** | DLSS truth | The neural consumer is deliberately left inert, but the page and status call the result “DLSS 5 installed” |
| L13 | **Med** | DLSS startup | Every extraction calls `reapply_if_installed`; with the kit discarded on exit this copies the cached DLSS pieces into the kit again on every launch |
| L14 | **Med** | shaders | `shader_state` returns `Shaders/...` paths for the user root while the UI compares `Community/...` paths, so installed pills never match after a remount |
| L15 | **Med** | shaders / adoption | Adoption keys on file basenames only, ignores rename failures, then deletes the pending folder; mirror cleanup deletes same-named user edits by presence, not content |
| L16 | **Med** | settings | `setKitDir` writes the folder in Rust but not into the React settings object; the next settings save writes the old `kitDir` back and loses the choice |
| L17 | **Low** | captures | A take with a truncated depth payload is counted as one frame and reported complete |
| L18 | **Low** | depth | `logs/depth.txt` is written and cleared but nothing reads it; failures are invisible in Diagnostics |
| L19 | **Low** | payload | An unencrypted `.pskit` is trusted as a plain zip with no per-entry size cap or total cap |
| L20 | **Low** | elevation | ShellExecute quoting only handles spaces; empty or quoted arguments are lost or mangled |

---

## 1. Payload extraction and discard

### 1.1 The container and section reader are sound

`payload::payload_bytes` accepts a `.pskit` PE section first and a trailer second
(`payload.rs:74-82`). The section reader validates MZ, PE, the section table and the
raw range before copying (`payload.rs:86-119`). The container is AES-256-GCM with
the build version as AAD (`payload.rs:19-66`), and a blob that is not `PSA1` is
returned untouched (`payload.rs:45-48`), which is what the unencrypted build needs.
Entry names go through `ZipArchive::enclosed_name` and then `safe_relative`, which
rejects absolute, drive-relative and `..` components (`payload.rs:166-180`,
`:430-461`). This part holds.

### 1.2 High — the shipped kit has no `injector.exe`, so the marker never matches

The evidence is concrete. Decrypting the `.pskit` section of the current
`out/spoofed/PrismShade.exe` gives 64 entries, including:

```
PrismShadeRuntime.exe
PrismShadeRuntime.dll
PrismShadeDepthStub.dll
dxgi.dll
prismshade-reshade.dll
PrismShade.addon
PrismShadePreset.ini
reshade-shaders/Shaders/...
reshade-shaders/Textures/...
```

It does **not** contain `injector.exe`, `overlay.exe`, `prismshade-injector.exe`
or `eurotrucks2.exe`. The build script agrees: `tools/build-spoofed.ps1:212-229`
stages only those names, and `:271-276` says the merged image replaces every
executable of ours in the kit.

`payload::kit` accepts an existing extraction only when
`folder.join("injector.exe").is_file()` is true (`payload.rs:196-200`). That is
false for every shipped kit. The consequences:

* A leftover kit (failed discard, crash, killed launcher) is never accepted. The
  code removes the folder and unpacks again (`payload.rs:203-209`).
* `kit::find_beside` looks for `injector.exe` (`kit.rs:107-113`), and
  `set_kit_dir` refuses a folder without it (`lib.rs:161-165`). A merged kit
  extracted beside the launcher cannot be selected, and `app_info.kit_beside` is
  `null`.
* The kit tests all create `injector.exe` first (`kit.rs:138-150`), so the test
  suite confirms the old shape, not the shipped one.

The marker check itself is reasonable; the predicate is wrong. It should accept
`PrismShadeRuntime.exe` as the injector/marker evidence, or the marker should be
written/checked independently of the binary name.

### 1.3 High — a failed extraction is cached as “no kit” for the process lifetime

`kit()` stores its result in a `OnceLock` and uses `?` inside the initializer:

```rust
EXTRACTED.get_or_init(|| {
   let bytes = Wiped(payload_bytes()?);
   ...
   fs::create_dir_all(&folder).ok()?;
   extract(&bytes, &folder).ok()?;      // payload.rs:209
   ...
})
```

If `extract` fails once — a locked `PrismShadeRuntime.exe`, a full disk, an AV
quarantine — the `None` is cached. Every later `app_info`, `kit_status`,
`kit_dir`, `start_session` and `session_status` sees “no embedded kit” until the
launcher is restarted. The folder is left partially written because the earlier
`remove_dir_all` is ignored (`payload.rs:203`). The UI then offers “Choose kit
folder”, but `set_kit_dir` rejects the folder because `payload::kit()` is now
`None` while the folder has no `injector.exe` (`lib.rs:157-165`). That is a dead
end reachable from a single transient lock.

### 1.4 High — discard runs before the processes that hold the files have exited

The exit handler does:

```rust
depth::stop();
let _ = control::stop_session();
let _ = payload::discard();
```

(`lib.rs:681-690`). `control::stop_session` posts `WM_CLOSE` to the two window
classes and returns immediately (`control.rs:71-101`). It does not wait for the
controller or overlay to exit. `payload::discard` then calls `remove_dir_all` once
and reports by checking the folder (`payload.rs:155-164`). Windows keeps an `.exe`
or loaded DLL locked until the process exits, so this fails while the controller is
still shutting down; the return value is discarded. The next launch re-extracts
into a folder that may still be locked, which is exactly the failure in 1.3.

The comment on `discard` says it is “called on the way out, after the controller
and overlay have stopped” (`payload.rs:151-155`); the code does not enforce that
ordering.

### 1.5 Med-High — discard deletes a folder the person may have chosen

`payload::discard` always removes `payload::target_folder()`, i.e.
`%LOCALAPPDATA%\PrismShade\kit`, regardless of whether this build carries a payload
or the folder was selected through `set_kit_dir`. If a folder-install user points
the launcher at `%LOCALAPPDATA%\PrismShade\kit`, closing the launcher deletes their
kit. The same function is the only cleanup for a leftover packaged kit, so the fix
needs to distinguish “ours, extracted this session” from “a folder the person
chose”.

### 1.6 Low — the unencrypted path has no size ceiling

`open_container` returns a non-`PSA1` blob untouched (`payload.rs:45-48`), and
`extract` has no per-entry or total uncompressed limit (`payload.rs:430-461`). An
unencrypted build (`build-spoofed.ps1 -NoEncrypt`) trusts its own `.pskit`; a
tampered section could fill the profile with a zip bomb. The authenticated build is
protected by the tag; the plain build is not. A cap on entries and total expanded
bytes would close this.

### 1.7 Low — `adopt_pending` and `extract_to` do not use the wiping wrapper

`kit()` wraps the decrypted bytes in `Wiped` (`payload.rs:189`, `:248-266`), but
`adopt_pending` (`payload.rs:365-374`) and `extract_to` (`payload.rs:222-226`) hold
the plaintext in an ordinary `Vec`. These are not attacker-controlled paths, but the
“decrypted buffer is wiped” claim is only true for the main path.

---

## 2. Kit detection and the merged runtime

### 2.1 High — process identity still assumes `injector.exe`

`processes::snapshot_fresh` sets `Running.injector` only for a process named
`injector.exe` (`processes.rs:115-117`), and `watching()` does the same
(`processes.rs:167-169`). The shipped kit runs the controller as
`PrismShadeRuntime.exe` — `control::start_watcher` starts exactly that file
(`control.rs:13-38`), and the controller launches the overlay from the same image
(`windows/controller/MSWindowsController.cpp:640-700`). Therefore:

* `running.injector` is false while the controller is running.
* `session_status` filters the controller log through `running.injector`
  (`lib.rs:193-199`), so the reading is always `Idle`.
* `start_session` sees `running.injector == false` (`lib.rs:256-259`) and calls
  `start_watcher` again on every Start, spawning a controller process that the
  controller singleton immediately turns away (`MSWindowsController.cpp:1370-1382`).
* `open_overlay_soon`'s `seen_injector` stop check (`lib.rs:366-380`) never fires.

`Running.overlay` is equally coarse: it counts every process whose name equals the
selected overlay name (`processes.rs:117-124`). For the merged image that includes
the controller, the overlay, and a depth host invocation — three different roles
with one filename. `clear_stale_overlays` compares only the image path
(`lib.rs:277-283`), so it cannot tell them apart either.

The launcher needs a role signal that does not depend on the filename: command
line (`--overlay`), a named window, a pid file written by the controller, or a
distinct copy name for the overlay.

### 2.2 High — `session_status` never resolves the embedded kit

```rust
let dir = load_settings(&app)?.kit_dir.map(PathBuf::from);
```

(`lib.rs:188`). `start_session` uses `kit_dir(&app)`, which calls `payload::kit()`
(`lib.rs:60-69`), but `session_status` does not. On a single-file build the stored
settings have `kitDir = null`, so:

* `overlay` falls back to `"overlay.exe"` (`lib.rs:191`), not
  `PrismShadeRuntime.exe`;
* `logs` is `None`, so no `injector-*` log is read;
* the reading is `Idle`;
* the UI never shows the running state and Home keeps offering Start.

This is independent of 2.1 and makes the single-file build look dead even when the
controller and overlay are running. `session_status` should use the same
`kit_dir(&app)` resolution as `start_session`.

### 2.3 High — `processes::snapshot` locks onto the first overlay name forever

```rust
REFRESHER.get_or_init(|| {
   let name: &'static str = Box::leak(overlay_name.to_string().into_boxed_str());
   refresher(name);
});
```

(`processes.rs:50-56`). The background refresher keeps the name from the first
call. Callers disagree:

| Caller | Name |
|---|---|
| `session_status` | kit overlay name, or `"overlay.exe"` when settings are empty (`lib.rs:191`) |
| `start_session` | kit overlay name (`lib.rs:218-224`) |
| `offsets_status` | `"overlay.exe"` (`offsets.rs:104`) |
| `roblox_status` | `"overlay.exe"` (`lib.rs:180`) |
| `depth::supervise` | `"overlay.exe"` (`depth.rs:104`) |

On a single-file build, whichever poll wins the startup race fixes the name. If
`overlay.exe` wins, `PrismShadeRuntime.exe` is never seen as an overlay: `running.overlay`
is false, `clear_stale_overlays` skips cleanup, and `open_overlay_soon` thinks no
overlay is running and starts one — alongside the one the controller starts. If
the kit name wins, `offsets_status` and `roblox_status` still get the right Roblox
list (that part is name-independent), but the overlay decision is still based on a
single shared snapshot.

The cache also makes the answers up to 900 ms stale (`processes.rs:34`, `:58-65`),
which matters for the “start then immediately check” paths in `start_session` and
`clear_stale_overlays`.

### 2.4 High — clearing a stale overlay can leave the session with no controller

`start_session` takes one snapshot:

```rust
let running = spawn_blocking(... snapshot(&overlay_name)).await?;
clear_stale_overlays(&dir, &running);
...
if running.injector {
   open_overlay_soon(...);
   return Ok(());
}
```

(`lib.rs:220-259`). `clear_stale_overlays` calls `control::stop_session()`
(`lib.rs:302`), which posts `WM_CLOSE` to both `PrismShadeShaderOverlay` and
`PrismShadeController` (`control.rs:81-98`). It does not update `running`. If the
cleanup closed a controller, `running.injector` is still true, so the early return
opens an overlay without a controller. The UI then has a renderer process and no
watcher, which is the opposite of the intended repair.

The fix is to recompute both fields after cleanup (and before deciding whether the
watcher is already running), and to stop the two roles separately rather than
posting to both classes.

### 2.5 Med — `reshade` is detected from the proxy, not ReShade

`kit::inspect` sets `reshade = dxgi.dll || d3d11.dll` (`kit.rs:86`). In the shipped
kit `dxgi.dll` is the PrismShade proxy (`build-spoofed.ps1:239-247`), so the field
is true even if `prismshade-reshade.dll` is missing. `start_session` checks only
`status.injector && status.overlay` (`lib.rs:212-214`), so a kit missing the
explicit ReShade DLL, `PrismShadeRuntime.dll`, `PrismShade.addon` or the depth stub
still passes the gate and fails later inside the overlay/controller. The field
should reflect the explicit ReShade DLL (or be renamed), and Start should check the
depth stub and runtime DLL it is about to depend on.

### 2.6 Med — Update offsets asks for a file the shipped payload does not have

`offsets::update` requires `kit_dir/prismshade-injector.exe` (`offsets.rs:179-181`).
That file exists in the development kit (`out/launcher-kit/`) but not in the shipped
payload (section 1.2). Clicking “Update offsets” in the single-file build fails at
the first check with “prismshade-injector.exe is missing from the kit folder”. The
merged runtime already contains the same commands under `--inject`; the launcher
should use it when the standalone injector is absent.

---

## 3. Depth supervisor

### 3.1 High — the host is invoked with the wrong role

`run_host` builds:

```rust
let mut command = Command::new(&executable);
command.arg("host");
...
.args(arguments)
```

(`depth.rs:122-135`), so the child sees:

```
PrismShadeRuntime.exe host mapdisguised <pid> <stub> C:\Windows\System32\d3d9.dll
PrismShadeRuntime.exe host patchom <pid> <stub> 33
```

`windows/runtime/MSRuntimeMain.cpp:17-28` recognises exactly `--overlay`, `--host`,
`--inject` and `--view`. A bare `host` matches none of them and falls through to
`prismshade_controller_main`. The result is a controller process, not a mapper.
(The `--host` role is also wrong: it is the fixture self-test host, which rejects
`mapdisguised` and `patchom` as invalid arguments —
`windows/tests/MSDepthHost.cpp:327-338`, `:630`.)

The correct prefix for the injector commands is `--inject`; `patchom` and
`mapdisguised` are parsed there (`windows/loaders/MSWindowsInjector.cpp:600`,
`:825-862`). With the current call, no stub is mapped and no slot is written, and
the visible behaviour depends on whether a controller already exists:

* If one does — the normal Start case — the new child finds
  `Local\PrismShadeWindowsController` already held and exits **0** with
  “Controller already running” (`MSWindowsController.cpp:1370-1382`). `run_host`
  sees a successful status, so `spawn` treats `mapdisguised` as done, waits 2 s,
  runs `patchom`, gets another successful controller exit, and then sets
  `ARMED(Some(pid))` and deletes `logs/depth.txt` (`depth.rs:182-215`). The
  supervisor believes depth is armed; it never retries, and the session has no
  stub.
* If none exists, the child **is** the controller; `run_host` blocks in `.status()`
  until that controller is closed (`depth.rs:143-153`), and the supervisor thread
  is stuck with `ARMED` unset.

Either way depth is absent, and `offsets::collect` waits/fails
(`offsets.rs:130-146`). The false-success path is the worse of the two because it
also writes a clean state.

This is the single highest-impact launcher defect: the depth route is dead on the
shipped image, and the failure looks like “PrismShade started nothing” because the
spawned controller is the only visible result.

### 3.2 Med — no timeout, and Stop cannot cancel a hanging host

`run_host` uses `Command::status()` with no deadline. `depth::stop` only sets
`STOPPING` (`depth.rs:81-83`); it does not kill a child, and `SUPERVISOR` remains
true until the thread returns (`depth.rs:86-88`). A host that hangs in
`mapdisguised` (the mapper's table scan, a suspended client, a driver stall) leaves
the supervisor thread inside `.status()` forever. Stop does not free it, and a
subsequent Start sees `SUPERVISOR == true` and returns without starting a new one
(`depth.rs:69-71`). A timeout plus a kill on stop is needed; the host commands are
one-shot by design.

### 3.3 Low — the pid-only arm record

`ARMED` stores only a pid (`depth.rs:54`, `:90-96`). Windows can reuse a pid after
the old client exits. If the supervisor sees the same numeric pid for a new client,
`armed() == Some(pid)` skips the map (`depth.rs:107-112`), leaving the new client
without a stub. The bridge file's age check (`depth.rs:30-47`) protects the map
path but is not consulted when the arm record matches. Store the process creation
time with the pid.

### 3.4 Low — `logs/depth.txt` is write-only

`record` writes `logs/depth.txt` and a successful arm removes it
(`depth.rs:211-223`). No launcher code reads it; Diagnostics only reads
`injector-*` and `overlay-*` (`lib.rs:489-503`, `Diagnostics.tsx:240-263`). A depth
failure is therefore invisible in the UI, and the file's comment (“The UI reads
this file”) is stale.

### 3.5 Positive

The bridge age check (`depth.rs:30-47`), the map-once / patch-twice sequence
(`depth.rs:160-216`), the `PRISMSHADE_BRINGUP=1` setting (`depth.rs:129-132`), and
the 2 s/3 s settles all match the route documented in
`docs/re/2026-11-20-mv-shared-depth.md:1141-1215`. The only broken part is the
role/argument prefix.

---

## 4. Control start and stop

### 4.1 Start is structured correctly for the merged image

`control::start_watcher` starts `PrismShadeRuntime.exe` with `current_dir(kit_dir)`
and `PRISMSHADE_CLOSE_ROBLOX` (`control.rs:13-38`). With no role argument the
merged runtime defaults to the controller (`MSRuntimeMain.cpp:26-28`), which is the
intended behaviour. `open_overlay` adds `--overlay` only when the chosen name is
`PrismShadeRuntime.exe` (`control.rs:50-52`), and forwards `PRISMSHADE_OUTPUT`,
`PRISMSHADE_FRAMEGEN` and `PRISMSHADE_RECORD_FPS` (`control.rs:53-62`). The
controller reads those exact names and `Session.ini`
(`windows/controller/MSWindowsController.cpp:597-644`), so the two routes agree.

`stop_session` posts `WM_CLOSE` to `PrismShadeShaderOverlay` and
`PrismShadeController` (`control.rs:81-98`); both class names exist in
`windows/platform/MSWindowsHost.h.in:9-10`. It does not kill, which matches its
comment.

### 4.2 High — duplicate controller on every Start (compounded by 2.1)

Because `running.injector` is false for `PrismShadeRuntime.exe`, `start_session`
never takes the “already running” branch; it starts another controller process.
The controller's own `Local\PrismShadeWindowsController` mutex turns the second one
away with exit code 0 (`MSWindowsController.cpp:1370-1382`), so the launcher sees a
successful start and still reports Start as available. This is the user-visible
“Start does nothing / Start keeps spawning” failure.

### 4.3 Med — overlay-start race

`start_session` starts the controller, then `open_overlay_soon` sleeps 2.5 s and
checks `processes::snapshot(name).overlay` (`lib.rs:352-390`). The controller opens
its own overlay as part of bringing the session up
(`MSWindowsController.cpp:640-700`). With the shared-name problem (2.3), the
checker can see the controller as an overlay and skip, or see neither and start a
second renderer. The comment in `lib.rs:335-338` says the controller starts first;
the code does not enforce the order. A controller-owned “overlay ready” marker, or
a role check, would remove the race.

### 4.4 Med — `clear_stale_overlays` treats the controller as an overlay

`running.overlay_path` is the path of whichever process matched the overlay name
(`processes.rs:117-124`). For the merged image that is the controller path, which
equals the expected overlay path, so `foreign` is false. The “unhealthy” branch can
still close both windows (`lib.rs:285-302`), and the reset bug in 2.4 then leaves
no controller. Even without the reset bug, the cleanup is operating on two roles
with one identity.

---

## 5. DLSS 5 install and journal

The full DLSS audit is `16-dlss.md`; the launcher-side facts that matter to this
audit are below. The download pins for the feeder and both NVIDIA archives are
correct (`dlss5.rs:25-53`), and the feeder extraction is allow-listed by basename
(`:251-279`).

### 5.1 Med-High — the journal fails open

`Journal::remember` returns without adding an entry when the backup copy fails:

```rust
if fs::copy(target, &copy).is_err() {
   return;
}
...
self.entries.push(...)
```

(`dlss5.rs:456-471`). `copy_journaled` then copies over the target regardless
(`:482-483`). On Remove, a target with no journal entry is not restored and is
deleted by the caller (`:591-605`, `:685-695`). A full disk, a locked file or a
permission error during backup turns a reversible install into an unrecoverable
overwrite.

### 5.2 Med-High — Remove ignores restore errors and then destroys the backups

`remove` iterates the journal, ignores every `fs::copy`/`remove_file` result
(`dlss5.rs:685-695`), then removes `journal.json`, `state.json` and the whole
`backup` folder (`:697-699`). One locked target loses that file's original, and the
backup that could have repaired it is then deleted. Remove should abort (and keep
the journal) on the first failed restore.

### 5.3 Med — install can report success with pieces missing

`install` copies the feeder and optional neural/runtime files with
`copy_journaled`, which returns `Ok(())` when the source is absent
(`dlss5.rs:475-478`). It then writes state and returns `status`, whose `installed`
field checks only the addon and the effect (`:774-787`). Missing
`nvngx_dlss.dll`, `nvngx_dlssnr.dll` or `OptiScaler.dll` does not fail the install;
the page can show “Installed · DLSS 5” with the pipeline incomplete. The missing
list is computed (`:789-800`) but not enforced.

### 5.4 Med — the neural pass is inert by design, but the UI says otherwise

The mode 5 branch copies `OptiScaler.dll` beside the kit and writes
`OptiScaler.ini`, but explicitly does not load it: the comment at
`dlss5.rs:632-645` says it “ships beside the kit, inert, until a loader that works
is found.” The page still says “Installed · DLSS 5” and “Restart the overlay”
(`Dlss.tsx:92`, `:188-199`). This is a truthful-status problem as much as a
technical one; either wire a loader or label the state as feeder-only.

### 5.5 Med — reapply on every extraction copies the cached pieces back

`payload::kit` calls `dlss5::reapply_if_installed(&folder)` (`payload.rs:213`).
`reapply_if_installed` runs a full `install` when `state.json` exists and the kit
has `prismshade-reshade.dll` (`dlss5.rs:705-713`). Because the kit is deleted on
exit (section 1.4), every launch extracts the kit and then copies the cached DLSS
files back — potentially ~147 MB before the window is interactive
(`16-dlss.md` D15). It also rewrites `OptiScaler.ini` wholesale (`:642-645`,
`:653-657`), so any settings the feeder wrote are lost on the next extraction.

### 5.6 Low — neural download is an unpinned moving target

`fetch_neural` requests `releases/latest` (`dlss5.rs:296-306`), takes the first
`.zip` asset (`:308-312`), and verifies only if the API supplied a `digest`
(`:317-323`). If GitHub omits `digest`, the archive is written and unpacked
unverified. The page says “verified against the published digest”
(`Dlss.tsx:226-229`); that is not true for every asset. Pinning the tag and a local
SHA-256, as the feeder and runtimes do, would make the claim true.

### 5.7 Low — journal/backup naming and containment

Backup names are `{entries.len()}-{filename}` (`dlss5.rs:461`). Dropping an entry
via `drop_journaled` (`:591-605`) can make a later `remember` reuse an index and
overwrite an existing backup, so a later Remove can restore the wrong file. The
journal stores absolute target paths (`:451`) and Remove acts on them without a
containment check (`:686`); a hand-edited `journal.json` can direct a delete
outside the kit. This is local-user data, but the file is in a writable profile
folder and should still be treated as data, not permission.

---

## 6. Shaders and the mirror

### 6.1 The install root is consistent with the controller's mirror

The launcher writes installed effects under
`%LOCALAPPDATA%\PrismShade\user-effects\Shaders\Community\...`
(`shaders.rs:177-188`, `:354-368`). The controller mirrors the person's effects
into the kit at `reshade-shaders\Shaders\User` and textures at
`reshade-shaders\Textures\User`, and rewrites `ReShade.ini` to search only the
kit's library (`windows/controller/MSWindowsController.cpp:300-358`). The
launcher's adoption code deliberately excludes `shaders/user/`,
`shaders/imported/` and `textures/user/` when harvesting the kit
(`payload.rs:407-414`), which prevents the mirror from being adopted as the
person's own work. That is the right shape.

The path validation in `shaders::prepare_package` is also solid: symlinks are
rejected, every component is checked, archive/expanded/file caps are enforced, and
conflicting Windows paths are refused (`shaders.rs:313-352`). The archive fetch is
capped (`:304-311`), and the catalog allow-list is checked before any network call
(`:89-116`).

### 6.2 Med — `shader_state` and the UI speak different path dialects

`list_installed` walks both roots and returns paths relative to each root
(`shaders.rs:370-392`). For the user root that is
`Shaders/Community/<owner>/<repo>/<ref>/<file>`. The UI compares against
`effectPath(entry)` (`effects.ts:44-46`), which returns
`Community/<owner>/<repo>/<ref>/<file>` — no `Shaders/` prefix. After the page
remounts and reloads `shader_state`, no installed effect matches its pill. The
install result itself uses `Source::installed_path` (`shaders.rs:49-52`), which
also has no `Shaders/` prefix, so the pills only appear immediately after an
install and disappear on the next reload. This is the same finding as
`15-launcher-ui.md` 4.1, with the backend evidence here.

### 6.3 Med — adoption loses files in three ways

1. `shipped` is a set of **basenames** from the payload (`payload.rs:281-291`).
   `harvest` skips any file whose basename is shipped, regardless of its relative
   path (`:398-401`). A person's edited `PrismShadeColor.fx` or a same-named
   community effect is not adopted, and the old kit is then removed.
2. `fs::rename` failures are ignored (`:425`). The pending folder is removed
   unconditionally after the harvest (`:304`), so a file that could not be moved
   (cross-volume, locked, permission) is deleted with it.
3. `discard_mirror_copies` deletes a `Shaders/User` or `Textures/User` tree when
   every file under it exists beside it (`:313-358`). It checks presence, not
   content. A user's edited copy with the same relative name as the original is
   deleted as “a mirror”.

The mirror filter in `harvest` (`:407-414`) is a good guard, but the adoption
logic still needs a path-aware key and a failure-preserving move.

### 6.4 Low — basename dedupe hides 474 catalog entries

`install` drops a selected effect when a file with the same basename was already
seen (`shaders.rs:100-108`). The catalog has 2,049 entries; the UI reports
“selected” in entries and “installed” in resulting paths. `15-launcher-ui.md` 4.2
counts 474 dropped entries. Those effects stay selected because the result never
names them, so a retry has the same outcome. This is a UI/selection contract issue,
but the backend dedupe is where the drop happens.

### 6.5 Low — first technique only

`first_technique` (`shaders.rs:211-223`) enables only the first `technique` in a
downloaded `.fx`. Effects with multiple techniques are installed with one enabled;
the rest are visible in the ReShade UI but not in the preset. This may be
intentional, but it is not stated in the result or the page.

---

## 7. Settings

### 7.1 High — choosing a kit folder is lost on the next save

`set_kit_dir` writes the new folder to disk and returns only `KitStatus`
(`lib.rs:156-173`); it does not emit a settings-changed event or return the updated
`Settings`. `App` holds a whole `Settings` object and saves that object on every
change (`App.tsx:128-131`, `api.ts:124-130`). Onboarding and the Settings page call
`setKitDir` and leave the in-memory `settings.kitDir` at its old value
(`Onboarding.tsx:42-53`, `Settings.tsx:92-105`). The next toggle or accent change
writes the old `kitDir` back — `null` on a first run, which `Settings::sanitized`
turns into `None`, or a previously valid folder, which silently replaces the new
choice (`settings.rs:130-142`). The chosen kit is lost either way. This is
`15-launcher-ui.md` 1.1; the backend side is that `set_kit_dir` has no way to
return or publish the new object.

### 7.2 Med — a damaged settings file is silently replaced by defaults

`Settings::load` returns `Settings::default()` when JSON parsing fails
(`settings.rs:144-169`) and does not rename or preserve the damaged file. The next
save overwrites it. A truncation or a manual edit loses every setting with no
message. Keeping a `.bak` and surfacing a load error would be cheap.

### 7.3 Low — save ordering and revision echo

Every toggle triggers a whole-object save with no sequence guard
(`App.tsx:128-131`). Two rapid changes can resolve out of order and the later
response can overwrite the earlier UI state. `save_settings` returns `clean` before
`Settings::save` stamps the revision (`lib.rs:133-139`, `settings.rs:171-182`), so
the frontend can hold revision 0 while the file holds revision 2. Neither is
dangerous, but both make the displayed state disagree with the file.

### 7.4 Positive

`sanitized` drops relative or non-existent kit folders (`settings.rs:130-142`);
`save` writes a `.tmp` and renames (`:171-182`); the migration from revision 1
clears a stored watcher flag that was never a choice (`:74-77`, `:160-166`); and
the `PRISMSHADE_BUNDLED_KIT` branch checks four status flags before adopting the
folder (`lib.rs:44-55`; the `reshade` flag has the proxy caveat from 2.5). The output-scale/capture-fps mappings
(`settings.rs:53-72`) agree with the controller's `Session.ini`
(`MSWindowsController.cpp:597-644`).

---

## 8. Other findings

### 8.1 Low — a truncated depth payload is reported complete

`captures::depth_frames` reads the 16-byte fixed record, takes the payload size,
then `seek`s forward and increments `frames` (`captures.rs:64-75`). `Seek` past EOF
succeeds; the next `read_exact` then fails and returns `(frames, true)`. A take cut
in the middle of a frame's payload is therefore counted as a completed frame. The
test only cuts the fixed header (`captures.rs:269-285`), so it does not catch this.
Check the file length before seeking, or verify the position after the seek.

### 8.2 Low — elevation argument quoting is narrow

`quoted` adds quotes only when the argument contains a space and does not already
start with `"` (`elevation.rs:20-27`). An empty argument becomes nothing, and an
argument with an embedded quote is passed through unescaped. `--extract-kit` is
handled before elevation (`main.rs:4-14`), so the common path is fine; the generic
relaunch is still lossy for unusual arguments.

### 8.3 Low — `read_log` / `read_overlay_log` depend on the log existing

`read_log` returns “There is no injector log yet.” when no `injector-*` file is
present (`lib.rs:489-503`); Diagnostics treats the error as an empty list
(`Diagnostics.tsx:243-253`). That is acceptable, but for a single-file build the
logs are under the extracted kit and are deleted at exit, so Diagnostics shows
nothing after a restart even though the previous session failed. A copy of the
last session's logs into a persistent folder would make post-mortem diagnostics
possible.

---

## 9. Test coverage gaps that let these through

| Gap | Current test | What is missing |
|---|---|---|
| merged kit shape | `kit.rs` tests create `injector.exe` (`:138-150`, `:191-198`) | a kit with only `PrismShadeRuntime.exe`, and `find_beside`/`set_kit_dir` accepting it |
| payload marker | `payload.rs` tests only prove a test binary has no payload (`:537-541`) | a fixture `.pskit`/trailer, marker reuse, failed extraction retry |
| depth arguments | none | an assertion that the host is started with `--inject`, and a timeout/kill test |
| process identity | `processes.rs` tests only name predicates (`:207-228`) | controller run as `PrismShadeRuntime.exe`; overlay/controller distinction; sticky-name race |
| session status | none | a bundled kit with `settings.kitDir = null` still reports `PrismShadeRuntime.exe` and reads its logs |
| stale overlay reset | none | cleanup closes the controller; Start must restart it |
| DLSS journal | `edit_list_line` test (`dlss5.rs:863-874`); network round-trip ignored (`:880-923`) | backup failure, locked restore, non-atomic journal |
| shader state paths | `list_installed` is not tested across both roots | `Shaders/` prefix vs `effectPath` |
| settings round-trip | backend round-trip (`settings.rs:268-277`) | frontend `setKitDir` then a settings toggle |
| captures | header-only truncation (`captures.rs:269-285`) | payload truncation |

---

## 10. Smallest fixes, in order

1. **Depth argument**: change `depth.rs:125` from `.arg("host")` to
   `.arg("--inject")`. Add a `--self-test`-style assertion or a unit test on the
   constructed argv. This alone restores the documented depth route.
2. **Process identity**: resolve the controller name from the kit
   (`PrismShadeRuntime.exe` vs `injector.exe`), use it in `processes.rs` and
   `watching()`, and make `snapshot` accept a set of names or key its state by name.
   Stop treating “any process with the overlay name” as an overlay.
3. **Embedded kit in status**: make `session_status` use `kit_dir(&app)` and pass
   the resolved overlay name; this removes the wrong-name race and restores the
   bundled UI.
4. **Marker and folder checks**: accept `PrismShadeRuntime.exe` wherever
   `injector.exe` is currently required in `payload.rs:197`, `kit.rs:107-113` and
   `lib.rs:161-165`; or write a role-neutral marker file.
5. **Discard**: wait for the controller/overlay pids to exit (bounded), retry the
   remove, report failure, and never delete a folder that was selected through
   `set_kit_dir`.
6. **Stale cleanup**: recompute `Running` after `clear_stale_overlays`, and close
   the controller and overlay by pid/role rather than posting to both classes.
7. **Offsets**: use `PrismShadeRuntime.exe --inject dump ...` when
   `prismshade-injector.exe` is absent.
8. **DLSS**: make `remember` return a `Result` and fail the install on backup
   failure; make `remove` abort and keep the journal on a failed restore; pin the
   neural tag/digest; label the inert mode truthfully.
9. **Shaders**: return one path dialect from `list_installed` (or strip `Shaders/`
   in the UI); key adoption by relative path; do not delete a mirror directory
   based on presence alone; preserve a pending folder when a move fails.
10. **Settings**: have `set_kit_dir` return the updated `Settings` (or emit the
    saved object), and update the React state from it; keep a `.bak` on a damaged
    load.

---

## Appendix — call graph used

```
main
  extract_kit_argument  -> payload::extract_to / adopt_pending
  ensure_elevated       -> elevation::relaunch_elevated_if_needed
  start_guard (spoof)
  run
    app_info / kit_status / get_settings
      load_settings -> Settings::load
      payload::kit -> payload_bytes -> section/trailer -> open_container -> extract -> adopt_user_effects -> dlss5::reapply_if_installed
    start_session
      kit_dir -> payload::kit
      kit::inspect
      processes::snapshot(overlay_name)
      clear_stale_overlays -> control::stop_session
      write_session_file (Session.ini)
      roblox::launch (optional)
      depth::start -> supervisor -> run_host("host", ...)
      control::start_watcher -> PrismShadeRuntime.exe (controller)
      open_overlay_soon -> control::open_overlay -> PrismShadeRuntime.exe --overlay
    session_status
      load_settings (not kit_dir) -> processes::snapshot("overlay.exe") -> logs
    stop_session
      depth::stop; control::stop_session (WM_CLOSE)
    Exit
      depth::stop; control::stop_session; payload::discard
```

The two places the graph disagrees with the shipped image are the `host` argument
in `depth::start` and the `injector.exe`/stored-settings assumptions in the status
path.


---

## 08-logs

# Audit 08 — Log encryption, sealing, viewer and plaintext surface

Read-only audit. Nothing was edited, built, or run.

## Scope

| Item | Path |
|---|---|
| Crypto + sealing | `windows/platform/MSLogCrypto.h`, `windows/platform/MSLogCrypto.cpp` |
| Log sink | `windows/platform/MSProcessLog.h` |
| Live reader | `windows/platform/MSConsoleMirror.h` |
| Sealing call sites | `windows/controller/MSWindowsController.cpp:1123-1170`, `1134-1143` |
| Viewer | `windows/tools/MSLogView.cpp` |
| Test | `windows/tests/MSLogCryptoTests.cpp`, `windows/tests/MSProcessLogTests.cpp` |
| Build wiring | `windows/CMakeLists.txt:178-196`, `434-450` |
| Key generation | `tools/build-spoofed.ps1:96-118`, `410-420` |
| Raw diagnostics | `windows/bridge/MSDepthCapture.cpp:16-154`, `windows/runtime/MSWindowsRuntime.cpp:10-27` |

Method: full read of every file above, plus targeted greps for `encrypt_previous`, `decrypt_file`,
`PRISMSHADE_LOG_KEY_HEX`, `plog`, `LogView`, `ProcessLog`, `diag_step`, `attach_log`.
Not done: no binary was built or inspected, no `.plog` was generated on this pass. Claims about
shipped-image behaviour (key discoverability, console desync) are code-derived and marked for a
live check where it matters.

---

## 1. Record format

### 1.1 On disk

```
"PSL2"                          4 bytes   magic, written once per .plog
then 1..N records, append-only:

  uint32 length                 LE, host byte order
  uint8  iv[16]                 BCryptGenRandom, one per record
  uint8  ciphertext[length]     AES-256-CBC, PKCS#7 padded
```

Written by `encrypt_file` (`MSLogCrypto.cpp:148-160`). Read by `decrypt_file` (`163-194`).
The `.plog` is a concatenation of independently keyed-by-IV records, so a reader joins
them in order and gets the text of every segment since the file was created.

Cipher: `BCRYPT_AES_ALGORITHM` with `BCRYPT_CHAIN_MODE_CBC` (`51-63`), 32-byte key, `BCRYPT_BLOCK_PADDING`
on encrypt and manual PKCS#7 stripping on decrypt (`87`, `188-190`). There is no hash, MAC or AEAD
anywhere in the file — no `BCryptCreateHash`, no GCM.

### 1.2 What is not covered

- `PSL2` and the `length` field are outside the ciphertext and unauthenticated.
- The IV is stored in clear (correct for CBC) but the plaintext is not bound to the file name,
  the record index, or the build.
- Nothing distinguishes a complete record from a replayed one; two copies of the same record
  decrypt to duplicated text.

### 1.3 Reader behaviour on damage

`decrypt_file` refuses the **whole file** on the first bad record (`180`, `186`, `189`). One torn or
flipped record destroys read access to every record before it. There is no resync, no per-record
checksum, and no way for the viewer to say which record failed.

Trailing bytes of 1..3 are silently ignored (`176`: loop exits, function returns `true` at `193`).
So a torn tail is an error at 4+ bytes and invisible at 1..3. The caller cannot tell a complete
log from a torn one.

---

## 2. Sealing cadence

`prismshade_controller_main` only:

| When | Where | Note |
|---|---|---|
| Start-up, before `ProcessLog` is constructed | `MSWindowsController.cpp:1157-1158` | No writer holds the files yet, so `DeleteFileW` usually succeeds here |
| Every 500 ms, detached thread, forever | `1162-1167` | No stop flag, no join |
| `atexit`, after stdout/stderr are moved to `NUL` | `1134-1143`, registered `1159` | **No op**

Each pass: `encrypt_previous(folder)` → for every `*.log` byte > 0 → `encrypt_file` → then
`DeleteFileW`, and on failure `CreateFileW` + `SetEndOfFile(0)` (`196-227`).

`encrypt_previous` is called from exactly one process role. The overlay
(`MSWindowsOverlay.cpp:654`) and the capture publishers (`MSColorPublisher.cpp:77`,
`MSDepthPublisher.cpp:173`) write logs and never seal anything themselves.

The 500 ms claim in the source comment ("a kill costs at most half a second of text") is true
for a single controller and no other writer. It is not true for the files the sealer does not own
(§4.2) nor across the truncation window (§4.1).

---

## 3. Findings, ranked

Severity is practical impact on a tester's machine, not theoretical crypto strength.
Finding 3.1 and 3.2 are the two that will be hit on an ordinary bad day.

### 3.1 HIGH — Sealing destroys unsealed log lines (read/encrypt/truncate race)

`MSLogCrypto.cpp:140` reads the source. `:219` truncates it. Everything the writer appends in
between is encrypted by nobody and then set to zero length. The window is the whole
encryption of the file, run twice a second, while the log is being written line by line
(`_IONBF`, `MSProcessLog.h:51`).

Consequence: log lines vanish. Not rarely — a busy log with a 500 ms sweep and a multi-millisecond
encrypt has a real per-pass hit rate. Nothing reports it; the sealer returns a count of files, not
bytes, and `encrypt_previous` increments `sealed` for a pass that may have eaten the tail.

Fix shape: truncate exactly what was read, not to zero. Record the source size before reading,
then `SetFilePointerEx(size)` + `SetEndOfFile` on the writer's handle, and skip the pass if the
size changed underneath. That is the only correct form of this algorithm.

### 3.2 HIGH — Two processes sealing one folder corrupt and duplicate records

`static std::mutex guard` (`199`) is process-local. Nothing serialises `encrypt_previous` across
processes, and the target `.plog` is opened with a plain append `ofstream` (`153`) that takes no lock.

Two failures:

- **Duplicate**: process A and process B both read the same `overlay-*.log` before either
  truncates it. Both append identical plaintext under different IVs. The viewer prints the
  segment twice.
- **Interleave**: the record is written as three separate `file.write` calls (`157-159`). Two
  appenders can land a `length` field from one process against an IV and body from another. The
  record is then unreadable, and by §1.3 that kills the whole `.plog`.

Reachable in normal use: `runtime` links `MSWindowsController.cpp` and `platform/MSLogCrypto.cpp`
(`CMakeLists.txt:178-179`), so every role that enters `prismshade_controller_main` starts its own
sweeper. `injector` is a separate image with the same code (`196`). Controller plus injector, or
controller plus a second launch, is two sweepers on `%LOCALAPPDATA%\PrismShade\Logs`.

Fix shape: one `CreateFileW` on a lock file in the folder with `FILE_SHARE_READ` only, or
`LockFileEx` on the `.plog` for the duration of a record write, and buffer the record into a single
`WriteFile`.

### 3.3 HIGH — The controller truncates logs it does not own

`g_log_folder` is `fallback_logs()` (`MSWindowsController.cpp:1156`), and that is the same folder
`ProcessLog({}, L"overlay")` (`MSWindowsOverlay.cpp:654`), `ProcessLog({}, L"injector")`
(`1169`) and the depth host (`tests/MSDepthHost.cpp:641`) all write to. The controller's sweeper
truncates the overlay's live log and the depth host's live log every 500 ms.

The writers survive it because `_wfsopen(..., "a")` is `O_APPEND` and re-seeks each write, so no
sparse hole appears. They do not survive the loss of whatever they appended inside the window —
that is §3.1 applied to a process that is not the sealer.

Fix shape: the sealer must skip files it did not open, or the owner must seal its own log. A
per-process log handle in `ProcessLog` plus a `seal()` on that handle is the small version.

### 3.4 HIGH — One transient `file_size` error permanently bricks a log

`MSLogCrypto.cpp:151-152`:

```
const bool fresh = std::filesystem::file_size(target, sizeError) == 0 || sizeError;
```

Any error from `file_size` — sharing violation, ACL, a path longer than the API accepts — sets
`fresh`, and a second `PSL2` magic is written **after** the first record. `decrypt_file` only
checks the first four bytes (`169`) and then parses the second magic as a `length`:
`'P','S','L','2'` little-endian is `0x324C5350` = 844,090,192. That exceeds the file size, so
`180` fails and the entire history after that point is refused.

Fix shape: `fresh` only when the file really does not exist (`std::filesystem::exists` with an
error code), and treat a failed `file_size` as "do not write".

### 3.5 HIGH (design) — The key ships inside the viewer, so the `.plog` is not confidential

`kKeyHex` is a plain `constexpr char[]` (`MSLogCrypto.cpp:26-30`) compiled into both the controller
and `PrismShade-LogView.exe` (`CMakeLists.txt:447-450`). It is not marked for the
`PRISMSHADE_PROTECT` literal scrambler, and cannot usefully be: the viewer must recover it at run
time to do its job.

So the threat model is exactly:

| Adversary | Protected? |
|---|---|
| Someone else on the machine opening the file in Notepad | Yes |
| Any user with the installer (`--decrypt in.plog out.txt`, `MSLogView.cpp:136-145`) | No |
| Anyone who copies the `.plog` off the machine and later gets the same build | No |
| The tester running the product | No — by design, he is the intended reader |

That is a legitimate product decision (support can read logs). What is not legitimate is
`MSLogCrypto.h:8-12` and `MSWindowsController.cpp:1153-1155` claiming *"Nothing in a distribution
leaves the machine as readable text."* With the viewer on disk beside the installer, the sentence
is false on the same machine and false off it. Fix the claim, or bind the key to something the
viewer is not carrying.

Any future per-machine binding has one hard constraint: the key must not be derivable from data
in the shipped kit, or §3.5 returns unchanged.

### 3.6 HIGH — Plaintext the sealing design does not cover

| Surface | Where | Sealed? |
|---|---|---|
| `capture-depth-*.log`, `capture-color-*.log` under `<module dir>\logs` | `MSColorPublisher.cpp:77`, `MSDepthPublisher.cpp:173` via `module_directory` | **Never.** Only `fallback_logs()` is swept |
| `%TEMP%\dxc.log` crash log (faulting module + RIP) | `MSDepthCapture.cpp:134-154`, always compiled | **Never** |
| `C:\Users\Public\ps_rt.log` step log | `MSWindowsRuntime.cpp:19`, `MSDepthCapture.cpp:33` | Only with `PRISMSHADE_RUNTIME_DIAG=ON` (default OFF); `Users\Public` is world-readable |
| `--decrypt` output | `MSLogView.cpp:140-141` | Plaintext file, never removed |
| GUI "Save as text..." | `MSLogView.cpp:76-87` | Plaintext file, never removed |
| Console mirror | `MSConsoleMirror.h:46-58` | Prints plaintext into console scrollback |
| Live tail of any log | by definition | Plaintext for up to 500 ms, and permanently if every process is killed inside the window |

The publisher case is the one that matters: the kit directory is exactly where a distribution
puts its files, and those two logs are the ones with the most diagnostic detail (frame sizes,
formats, sample counts, errors). Under manual map `module_directory` fails and they fall back to
`%LOCALAPPDATA%` (`21-29`), which *is* swept — so the leak depends on load method, which makes it
easy to miss in testing.

Fix shape: one line at each publisher call site, `ProcessLog({}, L"capture-depth")`, so every
production log lands in the one swept folder.

### 3.7 MEDIUM — The "live status" console desyncs after the first seal

`ConsoleMirror` keeps one read handle and lets its file pointer advance (`MSConsoleMirror.h:50`).
The sealer truncates that same file to zero every 500 ms. The read offset does not reset, so
`ReadFile` at an offset past the new end returns 0 forever; the loop treats that as "no data",
waits 100 ms, and retries at the same offset (`56`). When the log finally regrows past the old
offset the console resumes **mid-file**, printing a suffix of the log and nothing before it.
A read that lands inside a multi-byte UTF-8 sequence is also converted per-block
(`53`), so split characters become replacement glyphs.

This is the channel the source comment calls "the live console mirror ... keep this console open"
(`MSWindowsController.cpp:1184-1190`). In a keyed build it degrades as soon as the first sweep
lands. Worth a five-minute live check before writing it up as observed rather than derived.

Fix shape: mirror the `.plog`-less way — have the console read from a pipe, or detect truncation
(`GetFileSizeEx` smaller than the current offset → seek 0) and resync on the last complete line.

### 3.8 MEDIUM — No durability barrier before the plaintext is destroyed

`encrypt_file` writes through `std::ofstream` (`153`) and returns `file.good()` (`160`). The stream
destructor flushes to the OS cache; nothing calls `FlushFileBuffers`. `encrypt_previous` then
truncates the source (`219`). A power loss, a bugcheck or a forced reboot between the two leaves
the `.plog` content in the page cache and the source at zero length.

Combined with §1.3, a *partial* `.plog` is worse than a missing one: the whole segment history is
refused, not just the tail.

Fix shape: one buffer, one `WriteFile`, one `FlushFileBuffers`, then truncate the source. Or write
each segment to `.plog.tmp` and `MoveFileEx` — but append semantics make the flush the cheaper fix.

### 3.9 MEDIUM — `available()` fails silently to plaintext

A key with the wrong length or a non-hex character makes `key_bytes` return false (`35`, `45`),
`available()` returns false (`126-130`), and every entry point no-ops: `encrypt_file` (`138`),
`decrypt_file` (`165`), `encrypt_previous` (`198`). The build then logs in plain text and shows no
warning, no `BUILD` line difference, nothing.

`CMakeLists.txt:447` only checks that the variable is non-empty. `build-spoofed.ps1:101-106`
generates 64 lowercase hex characters correctly, so the happy path is safe; a hand-typed
`-DPRISMSHADE_LOG_KEY_HEX` is not.

Fix shape: at configure time, `string(LENGTH ...)` + regex, `message(FATAL_ERROR)` on mismatch. At
run time, one `BUILD logkey=none` line in `ProcessLog` so the state is observable.

### 3.10 LOW — Key material handled unevenly

- `MSLogCrypto.cpp:34` — `static_assert(sizeof(kKeyHex) - 1 == 0 || true, ...)` is always true and
  asserts nothing. It reads like a guard and is not one.
- `encrypt_file:143-144` and `decrypt_file:171-172` decode the key into a stack buffer and never
  zero it. `aes_crypt` does zero its copy (`76`), which shows the intent exists in one place and
  not the others.
- The key is identical in controller and viewer by construction; no rotation, no per-install
  value, nothing to revoke if one build's key leaks.

### 3.11 LOW — Detached sealer outlives the exit pass

`std::thread(...).detach()` with `for(;;)` (`MSWindowsController.cpp:1162-1167`) has no stop
signal. The `atexit` handler (`1134-1143`) runs a final pass and returns; the detached thread may
still be inside `encrypt_previous`, holding the function-local `static std::mutex` (`199`) and
touching `std::filesystem` while the CRT tears down. Practical damage is small because the process
is exiting, but it is undefined behaviour at exactly the moment the last records are written, and
it contradicts the ordered-teardown standard the rest of the tree follows.

Fix shape: keep the thread joinable, one `std::atomic<bool>` stop flag, join before the final pass.

### 3.12 LOW — Viewer CLI edges

- `--decrypt in.plog in.plog` is accepted. Decryption happens first, then the output stream
  truncates the input (`MSLogView.cpp:140`) — the sealed file is replaced by its own plaintext.
  No guard against `command[2] == command[3]`.
- A failed output write is ignored: `ok` is from `decrypt_file` only, and the process returns 0
  (`141-144`). A support script sees success with no file.
- The output is created with default ACL and ordinary attributes; no cleanup, no delete-on-close.
- Extra arguments past the fourth are ignored; there is no `--help` and no usage line.
- `show_text` builds a `std::string` copy of the whole log before handing it to the edit control
  (`20-30`); fine at log sizes here, doubles peak memory for a large file.

### 3.13 LOW — Notes on the writer (`MSProcessLog.h`)

- Timestamp uses `GetSystemTime` (UTC) at `38`; a tester comparing to a wall clock sees an offset.
  Not wrong, just cost a support email.
- `_SH_DENYNO` (`50`) means any process on the machine can read the plaintext log — required for
  the mirror, so it is a design cost, not a defect, but it belongs in the leak inventory.
- Filename `role-stamp-pid.log` is unique enough; two processes started in the same millisecond
  differ by pid.
- `kit` is only ever `{}` or `module_directory(...)`; the `kit / "logs"` branch (`42`) is what
  produces the unsealed publisher logs in §3.6.
- `MSWindowsController.cpp:1123` and `:1125` are the same `#include` twice. Harmless under
  `#pragma once`; a merge artefact.

### 3.14 INFO — No retention policy

`.plog` files accumulate in `%LOCALAPPDATA%\PrismShade\Logs` forever. Every session appends to its
own `.plog` once the `.log` is gone, and nothing prunes. On a long-lived install this is a slow
disk leak and a growing pile of sealed diagnostics. One line: delete `.plog` older than N days in
`encrypt_previous`, or accept it and write it down.

---

## 4. What was checked and came out clean

- **IV generation** — `BCryptGenRandom` with `BCRYPT_USE_SYSTEM_PREFERRED_RNG`, fresh per record,
  never reused (`146`). No fixed-IV bug.
- **IV restore after the size query** — `102-103` correctly re-copies the original IV before the
  real call. The comment at `102` is accurate about why.
- **CBC primitive selection** — encrypt and decrypt call the right BCrypt function; the comment at
  `88-89` documents a real past bug, now fixed.
- **Length bound on read** — `180` checks `at + kIvBytes + length > bytes.size()` before allocating.
  `at` is `std::size_t`, so no 32-bit wrap on the `length` field. A hostile file cannot force a
  multi-gigabyte allocation beyond its own size.
- **Pad validation** — `pad == 0`, `pad > 16`, `pad > plain.size()` all rejected (`189`). The pad
  bytes are not verified equal (a valid PKCS#7 strip should), which is a missed tamper check, not a
  crash.
- **Handle hygiene in `aes_crypt`** — every early return destroys the key handle and closes the
  algorithm provider (`77-80`, `95-98`, `111-112`). No leak on the error paths.
- **Empty-file behaviour** — `encrypt_file` returns `true` on an empty source (`141`); the caller
  has already filtered size < 1 (`207`), so nothing is truncated for nothing.
- **Path traversal in the sweeper** — `directory_iterator` is non-recursive (`203`), extension is
  compared with `_wcsicmp` against `.log` (`205`), target is `replace_extension` on the same path
  (`209`). A `.plog` cannot escape the folder.
- **`ProcessLog` negative controls** — `MSProcessLogTests.cpp` covers writable kit, fallback, and
  total failure (`22-29`). Good.

---

## 5. Test coverage

`MSLogCryptoTests.cpp` covers one path: two records, round-trip, no readable plaintext, file grew.
That is the right happy path and it is the only path.

Untested, all of which the findings above depend on:

1. wrong key → `decrypt_file` false
2. truncated final record → behaviour (currently whole-file false)
3. torn tail of 1..3 bytes → currently silently accepted
4. a second `PSL2` magic mid-file (§3.4)
5. tampered ciphertext / tampered `length`
6. `encrypt_previous` actually deletes or truncates the source, and only on success
7. two concurrent `encrypt_previous` calls on one folder (§3.2)
8. writes appended between the read and the truncate (§3.1)
9. a build with no key leaving logs plaintext, and `available()` returning false on a malformed key
10. `--decrypt` refusing a foreign `.plog` and returning a non-zero code

`prismshade-logcrypt-test` is defined in CMake (`434`) but no script invokes it — grep finds no
reference outside the target itself. It is a manual executable, not a gate.

---

## 6. Priority

| # | Fix | Effort |
|---|---|---|
| 1 | Truncate to the read size, not to zero (§3.1) | small, one function |
| 2 | `fresh` only when the target does not exist (§3.4) | one line |
| 3 | Buffer a record into one write + `FlushFileBuffers` (§3.8) | small |
| 4 | Move publisher logs to the swept folder (§3.6) | two call sites |
| 5 | Cross-process lock, or seal only your own log (§3.2, §3.3) | medium |
| 6 | Correct the "readable text" claim in the two comments (§3.5) | one line each |
| 7 | Configure-time key validation + one `BUILD logkey=` line (§3.9) | small |
| 8 | Console truncation resync (§3.7) | small |
| 9 | Make the sealer thread joinable (§3.11) | small |
| 10 | `--decrypt` same-path guard and exit code on write failure (§3.12) | one line each |

Items 1, 2 and 4 together remove the silent data loss and the unsealed publisher logs. That is the
whole practical improvement; the rest is hardening a scheme whose confidentiality is bounded by the
viewer shipping its own key.

---

## 7. Bottom line

The encryption is correct AES-256-CBC with proper random IVs and no leaks in the file handling. It
is not authenticated, and the key travels with the reader, so it is an obfuscation layer with a
clean implementation — not confidentiality. The risk is not the cipher; it is the sealing loop:
it truncates data it did not read, it runs unsynchronised across processes, it destroys plaintext
before the ciphertext is on disk, and one malformed header or one unlucky `file_size` call makes
the whole history unreadable. Those are ordinary bugs with small fixes, and they are the ones that
will actually lose a tester's log.


---

## 09-build

# Audit 09 — Spoofed build and packaging

Read-only audit of `tools/build-spoofed.ps1` (543 lines) and `windows/CMakeLists.txt` (644 lines).
No code was edited and nothing was rebuilt. Where a claim could be checked against a file on disk it
was checked by reading bytes; those checks are named in the finding.

Scope reviewed:

| Item | Path | Role |
|---|---|---|
| Builder | `tools/build-spoofed.ps1` | configure, build, assemble kit, scrub, pack, embed, install |
| Build graph | `windows/CMakeLists.txt` | targets, outputs, protect/spoof/harden options |
| Guard | `tools/pe_guard.py`, `windows/hardening/MSIntegrity.cpp` | `.text` trailer and self-check |
| Packer | `tools/pe_pack.py` | `.text` XOR + decryptor entry |
| Metadata | `tools/pe_scrub.py`, `tools/pe_obfuscate.py` | debug dir, Rich, timestamp, section names |
| Embed | `tools/embed_payload.py`, `launcher/src-tauri/src/payload.rs` | `.pskit` section, PSA1 container |
| Installer | `tools/spoofed-installer.nsi`, `tools/sign-spoofed.ps1` | what is installed, signing order |
| Live outputs | `out/spoofed`, `out/windows-x64-spoof`, `out/windows-x64` | the 23 Nov 21:40 build |

Live-artifact checks performed (no rebuild): kit extracted from `out/spoofed/PrismShade.exe`,
decrypted with `out/payload.key` (12,782,284-byte PSA1 container, 12,782,230-byte zip, 64 entries), section tables,
relocation directories, rich-header offsets, string counts. `msprotect.py check` was run read-only
and reports "26 values up to date".

---

## Ranked summary

| # | Sev | Finding |
|---|---|---|
| K1 | High | Only 2 of 8 shipped images come from the spoof tree; the mapped payload `PrismShadeRuntime.dll`, the add-on, the proxy and the producer are copied from the plain build |
| K2 | High | `PrismShadeProducer.dll` is never built by the spoof tree and the kit ships the 17 Nov copy from the cargo output folder |
| P1 | High | The guard step runs no command at all (`build-spoofed.ps1:129-140`); no shipped image has a trailer |
| P2 | High | Guard placement is before kit assembly, so even a wired command could not touch the staged images |
| P3 | High | Kit images are signed before they are packed; `pe_pack.py` rewrites `.text` and appends a section, so any signature made there is invalid |
| G1 | High | `MSIntegrity::text_range` finds the code section by the name `.text`, which `pe_obfuscate.py` has already renamed — the guard could never arm even with a trailer present |
| S1 | High | `pe_pack.py` zeroes the relocation directory of the DLL it packs; the manual mapper allocates wherever `VirtualAllocEx` lands and then has 0 relocations to apply to 16 absolute slots |
| R1 | High | `pe_scrub.py` does not remove the Rich header on this toolchain: it searches for `DanS`, which the current linker does not emit; the encoded block and the `Rich` marker survive in every image |
| R2 | Med | The shipped launcher carries 276 `C:\Users\Kai\.cargo\registry\...` panic-location strings; `pe_scrub` only knows PE/CodeView fields |
| M1 | Med | `MSProtectData.h` is generated at configure and no target depends on it, so a literal edit plus an incremental build links stale ciphertext |
| C1 | Med | The build is non-reproducible by construction and records no inputs; `-SkipWindows` lets a stale tree ship |
| R3 | Med | Build date is written in plaintext in the PSA1 header (`build-20261123214023`) that ships inside `.pskit` |
| V1 | Med | Nothing verifies the finished kit: no manifest, no smoke run, `test-single-exe.ps1` and `verify_distribution.py` cannot pass against it |
| V2 | Low | Licences for ReShade/MinHook/ImGui that `package_windows.py` ships are absent from the spoofed kit |
| T1 | Low | `PrismShade-LogView.exe` is copied beside the installer but never installed nor named in the README |
| T2 | Low | `prismshade-injector.exe` is omitted from the kit while a launcher command requires it |

---

## 1. Kit composition and provenance

The builder declares 15 wanted names (`build-spoofed.ps1:213-230`) and resolves each one against a
candidate list whose first entry differs by file (`:250-263`):

* binaries → `out/windows-x64/artifacts` (the **plain** tree) first;
* ReShade and the ini files → `$Kit` (`out/launcher/target/release`) first.

Only two names are overwritten from the spoof tree afterwards: `PrismShadeRuntime.exe` (`:276`) and
`PrismShadeDepthStub.dll` (`:282`).

### K1 — the spoofed kit is mostly the plain build (High)

Kit contents, decrypted from the shipped `PrismShade.exe`:

| Image | Shipped size | Origin | Spoof | Protect | Hardened |
|---|---|---|---|---|---|
| `PrismShadeRuntime.exe` | 647,168 | spoof tree | yes | yes | no |
| `PrismShadeDepthStub.dll` | 51,200 | spoof tree | yes | yes (packed) | no |
| `PrismShadeRuntime.dll` | 64,512 | `out/windows-x64/artifacts` | **no** | **no** | **no** |
| `PrismShade.addon` | 534,016 | plain tree | **no** | **no** | **no** |
| `dxgi.dll` | 30,720 | plain tree | **no** | **no** | **no** |
| `PrismShadeProducer.dll` | 173,568 | cargo release dir | **no** | **no** | **no** |
| `PrismShadeLoaderControl.dll` | 19,456 | plain tree | **no** | **no** | **no** |
| `PrismShadeLoaderReject.dll` | 20,480 | plain tree | **no** | **no** | **no** |
| `prismshade-reshade.dll` | 5,596,160 | ReShade 6.x, upstream | n/a | n/a | n/a |

Sizes confirm the provenance: the runtime DLL is 60,416 bytes in `out/windows-x64/artifacts` and
64,512 in the kit, i.e. plus `pe_obfuscate.py`'s 4,096-byte junk section and nothing else. The spoof
tree contains no `PrismShadeRuntime.dll` at all.

`PrismShadeRuntime.dll` is the image the manual mapper drives into the client
(`MSWindowsController.cpp:443`, completeness check at `:1243`) and it exports the loader entry
(`MSManualMap.h:60`). It is the one image that runs inside someone else's process, and it is the one
image shipped without the spoof hooks, without literal protection and without the hardened flags.
The README claim "each image wipes its own PE headers from memory" is false for it.

`CMakeLists.txt:388-406` builds `PrismShadeRuntime` and never links `prismshade_spoof` or calls
`prismshade_windows_harden`, which is consistent with the source and inconsistent with the audit
claim in `docs/re/2026-11-22-spoofed-build.md:36-46`.

### K2 — the producer is stale by six days (High)

`build-spoofed.ps1:110` builds `overlay injector runtime PrismShadeDepthStub prismshade-logview`.
`PrismShadeProducer` is not in that list.

`CMakeLists.txt:531-533` also omits `PrismShadeProducer` (and `prismshade-logview`) from the
`RUNTIME_OUTPUT_DIRECTORY` loop, so the producer lands in the build root, not `artifacts/`. It exists
nowhere in `out/windows-x64-spoof`; the only copy on disk is

```
out/launcher/target/release/PrismShadeProducer.dll   168,960   17 Nov 2026 20:23
```

and the kit ships that one (plus 4,096 bytes of junk section). The 23 Nov distribution therefore
contains a producer image built from 17 Nov sources. This is the same failure class the script's own
comment at `:235-238` describes for the depth stub.

`PrismShadeRuntime.dll` has the same problem in smaller form: built 22 Nov 20:19, one day behind the
controller that maps it. No version or export check ties the two.

---

## 2. Packaging order

Current order, from the script:

```
copy kit → scrub → obfuscate → sign kit dir → pack stub → pack runtime
→ zip → copy viewer → copy launcher → scrub launcher → obfuscate launcher
→ embed .pskit → delete zip → sign launcher → makensis → sign setup → README
```

Working order for the stated design (guard, scrub, obfuscate, pack, sign, embed) is not what the
script does.

### P1 — the guard step is a no-op (High)

`build-spoofed.ps1:127-140`:

```powershell
if (-not $NoGuard) {
    Step "Sealing .text with a guard checksum"
    Push-Location $root
    try {
        # comment only
        if ($LASTEXITCODE -ne 0) { throw "pe_guard failed" }
    } finally {
        Pop-Location
    }
}
```

There is no invocation between `try {` and the `if`. `$LASTEXITCODE` here is whatever the previous
native command left (`cargo build`, or `cmake --build`), so the step can also fail spuriously on a
stale non-zero code. Evidence it never ran: every image in the extracted kit ends in zeros, not
`PSGUARD001`. Checked on `PrismShadeRuntime.exe`, `PrismShadeDepthStub.dll`, `PrismShade.addon`,
`PrismShadeRuntime.dll` and the pre-distribution artifacts. `docs/re/2026-11-22-spoofed-build.md:63-71`
states the opposite and cites `prismshade_spoof_selftest` as proof; the self-test guards its own
binary and proves the mechanism, not the pipeline.

### P2 — the guard block sits before the kit exists (High)

The block is at line 129; the staging folder is created at line 209 and the images are copied into it
at 234-282. Anything the block could have guarded would be `$spoofArtifacts` (2 images), not the
staged copies that ship. Guarding after the copy is also wrong with the current script order: scrub
and obfuscate rewrite the headers at 324-340, and rename every section.

### P3 — signing happens before packing (High)

`build-spoofed.ps1:344-347` signs `$staging` recursively; `:356-372` then XORs `.text` and appends a
section to two of those signed files. Authenticode covers the whole file, so both signatures are
invalid the moment `pe_pack.py` writes. A `-Pfx`/`-Thumbprint` build therefore produces a kit whose
two most interesting images carry a broken signature.

Two smaller points in the same area:

* `sign-spoofed.ps1:100` signs only `.exe` and `.dll`; `PrismShade.addon` is never signed.
* the kit directory is also the packer's input, so the script signs files that are deleted at
  `:450-452` and never seen by the recipient.

Correct order is: guard → scrub → obfuscate → pack → sign (kit) → zip → embed → sign (launcher).
Signing is the last thing that may touch a file, in both directions.

### What the order does get right

* launcher scrub/obfuscate (`:439-440`) precedes `.pskit` embedding (`:443`) and signing (`:457`);
* `embed_payload.py` is used instead of appending a blob, which is the right call for heuristics
  (`tools/embed_payload.py:6-9`);
* the stray-key scan (`:316-320`) runs over the staging folder before anything is zipped;
* the destination cleanup (`:203-207`) is restricted to names the script owns.

---

## 3. Guard construction

### G1 — the guard and the obfuscator disagree about section names (High)

`MSIntegrity.cpp:88-99` locates the code section by name:

```cpp
for (WORD at = 0; at < nt->FileHeader.NumberOfSections; ++at, ++section) {
   if (std::memcmp(section->Name, ".text", 5) != 0) continue;
```

`pe_obfuscate.py:78-83` renames every section to seven random lowercase characters. After that no
section is called `.text`, `text_range` returns false, and `arm()` returns true at `:128` — "no guard
in this build". The trailer would be ignored even if it existed.

The same applies to `pe_pack.py`: it correctly falls back to entry-point containment (`:105-108`)
because it knows names are gone, but `MSIntegrity` has no such fallback.

### G2 — a trailer cannot survive the pack (High, by design)

`pe_pack.py:122-125` XORs the file's code section. The guard's first test is a CRC over the file's
`.text`, so a guarded-then-packed image can never pass. The script's comment at `:133-135`
acknowledges this for the runtime and exempts it; but every image in the kit except the ini files is
either packed (2) or comes from a tree that was never guarded (6). The guard as designed can only
ever apply to the plain-tree images, and those are the ones with no trailer.

### G3 — the trailer is the shape `embed_payload.py` was written to avoid

`pe_guard.py:80-82` appends 28 bytes past the end of the image. `tools/embed_payload.py:6-9` says
plainly that appended data is what droppers look like and why `.pskit` became a section. The guard's
delivery method and the packer's delivery method are opposite bets. If the guard is restored it needs
to live in a section, or the `.pskit` rationale needs to win and the guard needs a different anchor.

### G4 — the self-test proves the wrong thing

`CMakeLists.txt:90-97` builds `prismshade_spoof_selftest` only in the spoof tree. `MSSpoofSelfTest.cpp`
guards its own binary with `pe_guard.py`, runs it, patches and expects the refusal. That validates
`pe_guard.py` + `MSIntegrity.cpp` as a pair. It does not run over the kit, it does not run after
obfuscate or pack, and the spoofed builder never invokes it (`ctest` is not in the script).

---

## 4. Stub packing versus the mapper

### S1 — packing the stub removes the relocations its mapping depends on (High)

`build-spoofed.ps1:356-362` packs `PrismShadeDepthStub.dll`. `pe_pack.py:119-121` clears
`DYNAMIC_BASE` and zeroes the base-relocation directory:

```python
struct.pack_into('<II', data, dirs + 5 * 8, 0, 0)                        # no relocations
```

Measured before and after: the built stub has a relocation directory at RVA `0xF000`, size 48,
**16 entries**; the shipped stub has RVA 0, size 0, and 6 sections where the built one had 4.

`MSManualMap.cpp:3141-3162` allocates with `VirtualAllocEx(process, nullptr, ...)`, i.e. wherever the
loader puts it, then computes `delta = remoteBase - ImageBase` and `apply_relocs` (`:591-600`) returns
immediately when the directory is empty:

```cpp
if (delta == 0) return;
if (relDir.VirtualAddress == 0 || relDir.Size == 0) return;
```

Nothing checks that the image actually landed at its preferred base, and nothing refuses the image
when `delta != 0` and the directory is empty. A DLL with 16 absolute pointers will work only when
`0x180000000` happens to be free in the client — likely, not guaranteed, and silent when it is not.
The right guard is a refusal in the mapper (empty reloc dir + non-zero delta = fail) or leaving the
stub unpacked.

The same treatment is applied to `PrismShadeRuntime.exe` (234 entries wiped, `DYNAMIC_BASE` off at
`build-spoofed.ps1:364-372`). For an EXE started by `CreateProcess` this relies on the loader honouring
the preferred base; mandatory-ASLR policy or a base collision then fails at load with no pack-side
check. Lower risk than the DLL, same root cause.

### S2 — the pack is a speed bump, and the docs say so

Single-byte XOR (`pe_pack.py:71-75`), key in the stub, `.text` left RWX (`:128`), entry moved to a new
section. `pe_pack.py:13-19` is honest about all of it. Two consequences worth recording for the next
audit: the RWX code section is the same invariant `reports/audit/03-manual-map.md` records as S1, and
the pack key is `Get-Random -Minimum 1 -Maximum 255` per image, so two builds a year apart can share a
key by accident with p ≈ 1/254 per image.

---

## 5. msprotect freshness

### M1 — the header has no build dependency (Med)

`CMakeLists.txt:37-50` runs `msprotect.py generate` inside `execute_process` at configure time and
adds the include directory. No target depends on
`${CMAKE_BINARY_DIR}/generated/MSProtectData.h`; there is no `add_custom_command`, no
`OBJECT_DEPENDS`, no `CMAKE_CONFIGURE_DEPENDS` on the sources it scans. An incremental build after a
literal edit recompiles what changed but does not re-run `generate`, so the binary can decode the old
ciphertext for a string that now reads differently.

The builder's check (`build-spoofed.ps1:113-118`) is a real control for the fresh-configure case and
is skipped entirely with `-SkipWindows`. It compares sources against the header, not the header
against the compiled objects, so it cannot see the incremental case either.

Current state: `msprotect.py --root . check` passes, 26 values. All 26 sit in
`MSWindowsOverlay.cpp` and `MSWindowsController.cpp`, which compile into `PrismShadeRuntime.exe` — the
one image that is genuinely protected. `PrismShadeRuntime.dll`, the add-on and the proxy are compiled
with `MS_PROTECT_ENABLED=0`.

### M2 — the check has no memory of the key it checked

`prismshade-logview` is compiled with `PRISMSHADE_LOG_KEY_HEX` (`CMakeLists.txt:447-450`) and
`build-spoofed.ps1:101-105` generates a fresh random key per configure. The key is not written
anywhere, not printed, and not stored next to the build. Re-running the builder overwrites the cache
with a new key, after which the previous build's logs are unreadable even with the previous
`PrismShade-LogView.exe`. The only durable artefact is the viewer itself, which ships outside the
kit and is not installed (see T1).

---

## 6. Scrubbing efficacy

### R1 — the Rich header survives (High)

`pe_scrub.py:71-83` needs two markers:

```python
marker = blob.find(b"Rich", 0x40, pe_offset)
start  = blob.rfind(b"DanS", 0x40, marker)
if start < 0: return False
```

On this toolchain `DanS` is not emitted. Checked on three independent images in the tree, including
CMake's own `CompilerIdCXX.exe`, which no project tool has touched:

```
out/windows-x64-spoof/CMakeFiles/.../CompilerIdCXX.exe   'Rich' at 216   'DanS' absent
out/windows-x64-spoof/Release/prismshade_spoof_selftest.exe  'Rich' at 224   'DanS' absent
out/windows-x64-spoof/artifacts/PrismShadeRuntime.exe    'Rich' at 248   'DanS' absent
```

Every shipped image still carries `Rich` plus the encoded entry block between offset `0x40` and the PE
header (`PrismShadeRuntime.dll`: marker at `0xF0`, PE at `0x100`). The scrub reports "already clean"
because the marker it looks for is missing, not because the data is gone. `docs/re/2026-11-22-spoofed-build.md:58-61`
claims the Rich header is cleared in every shipped image.

This is toolchain-dependent: with an older linker the same code works. The fix is to locate the
header by its position and the `Rich` marker from the end (or validate that the PE magic immediately
follows the block), not by `DanS`.

### R2 — build-machine paths in the outer image (Med)

`out/spoofed/PrismShade.exe` contains **276** occurrences of
`C:\Users\Kai\.cargo\registry\src\index.crates.io-1949cf8c6b5b557f\...`. They are Rust panic-location
strings: crate names, versions and the builder's home directory, in the image every recipient runs
first. `pe_scrub.py` handles PE fields and CodeView only; `tools/harden/build.ps1:68-69` runs
`pe_scrub.py --verify` precisely to catch this class, and the spoofed pipeline has no equivalent
gate.

The kit's text configs have the same smell, harmless but unnecessary: the shipped `ReShade.ini`
carries `IntermediateCachePath=C:\Users\Kai\AppData\Local\Temp\ReShade`.

### R3 — the encrypted payload carries its build time in the clear (Med)

The container header is authenticated, not encrypted (`payload.rs:19-25`, AAD is the version string).
A hexdump of the shipped `.pskit` payload starts:

```
PSA1 00 14 build-20261123214023 ...
```

So the date `pe_obfuscate.py` randomises in the PE header is printed anyway four bytes into the
payload, and the string is a stable anchor to grep for. Either drop the timestamp from the build id or
encrypt it.

### Order note on scrub/obfuscate

Scrub-then-obfuscate is the right way round: scrub zeroes the timestamp (`pe_scrub.py:40-44`),
obfuscate replaces it with a plausible one (`pe_obfuscate.py:124-126`). The two files do not conflict.
`pe_obfuscate.py` also renames before `pe_pack.py` runs, and the packer's entry-containment fallback
handles it — the one place where an order dependency was thought through.

---

## 7. Runtime target and launch contract

The merged image is coherent. `PrismShadeRuntime.exe` with no argument is the controller, `--overlay`
is the overlay, `--host` is the depth host (`MSRuntimeMain.cpp:11-23`), and the launcher uses exactly
those switches (`control.rs:20-51`). `kit::overlay_name` accepts `PrismShadeRuntime.exe` before the
two legacy names (`kit.rs:35-47`), and `inspect` accepts it as the injector (`:97`). A decrypted kit
passes the launcher's own completeness check (`lib.rs:49`): runtime, overlay name, `dxgi.dll`,
`PrismShade.addon` are all present.

### T1 — the log viewer is built, copied, and then dropped (Low)

`build-spoofed.ps1:413-420` copies `PrismShade-LogView.exe` beside the installer for a reason it
states ("the sealed logs will have no reader"). Then:

* the installer's only `File` line is `PrismShade.exe` (`spoofed-installer.nsi:249`);
* the README (`build-spoofed.ps1:512-532`) does not mention the viewer;
* `PrismShade-LogView.exe` is not signed (signing covers `$staging`, the launcher and the setup).

And `payload::discard()` deletes `%LOCALAPPDATA%\PrismShade\kit` on exit (`payload.rs:155-164`), so
the extracted images the viewer would be pointed at do not survive the session either.

### T2 — one launcher command needs a file the kit does not carry (Low)

`launcher/src-tauri/src/offsets.rs:179-181` hard-requires `prismshade-injector.exe` in the kit and
errors otherwise. The spoofed `$wanted` list does not include it. If that path is reachable from the
UI it fails with "missing from the kit folder" on every spoofed install.

---

## 8. Reproducibility

### C1 — non-reproducible by construction, and unrecorded (Med)

Every run differs, deliberately:

| Source | Change per run |
|---|---|
| `CMakeLists.txt:156-171` | `string(RANDOM)` stub export names |
| `build-spoofed.ps1:101-104` | 32-byte log key |
| `build-spoofed.ps1:359,367` | pack key per image |
| `pe_obfuscate.py:48-53,101,125` | section names, junk bytes, timestamp |
| `pe_pack.py:141` | decryptor section name |
| zip and obfuscate | entry timestamps |

That is a defensible policy. What is missing is the record: no manifest, no hash file, no log of the
configure line, the log key or the pack keys. `build-spoofed.ps1:535-543` prints two SHA-256 values to
the console and writes neither to disk; the previous console is the only build record. Two builds of
the same commit cannot be compared, and a support report cannot be tied to a binary.

`PRISMSHADE_BUILD_ID` is never passed, so every log line says `development` (`CMakeLists.txt:133-134`).

### C2 — `-SkipWindows` ships whatever is in the tree (Med)

With `-SkipWindows` the whole configure/build/check block (`:94-118`) is skipped, so the msprotect
check and the artifact-existence check for `eurotrucks2.exe`/`injector.exe` are skipped too. A
source change after the last build ships silently; only `PrismShadeRuntime.exe` and the stub are
absence-checked later (`:273-281`).

### C3 — provenance depends on other builds having happened

The kit's content is a function of `out/windows-x64`, `out/windows-x64/Release`,
`out/launcher/target/release` and `out/windows-x64-spoof` all being present and mutually consistent.
There is no check that they come from the same commit, and K1/K2 show the result: images from 17, 21,
22 and 23 Nov in one 23 Nov build.

---

## 9. Missing files and missing verification

### V1 — nothing checks the finished kit (Med)

The script ends with two `Write-Host` lines. It does not:

* run `PrismShade.exe --extract-kit <tmp>` and compare the listing to `$wanted`;
* run `prismshade_spoof_selftest`, `prismshade_stub_self`, `prismshade_proxy_self` or
  `prismshade_map_bench`, all built by the same tree;
* run `tools/test-single-exe.ps1` or `tools/verify_distribution.py`;
* re-run `pe_scrub.py` in verify mode over the final images.

`test-single-exe.ps1:13` requires `manifest.json` inside the kit; the spoofed kit has no
`manifest.json` and no mechanism to make one (`$wanted`, `:213-230`). `verify_distribution.py:12-20`
requires a different shape again (WebView2/vcruntime, `fonts/`, `reshade-shaders/Shaders/PrismShadeColor.fx`,
`manifest.json`), so neither verification path can be pointed at this output. A kit that shipped
without the add-on, or with a stale stub, would pass the builder and be discovered by a user.

### V2 — licence files absent (Low)

`package_windows.py:74-77` ships `LICENSE`, `MinHook-LICENSE.txt`, `ReShade-API-LICENSE.md` and
`ImGui-LICENSE.txt` beside the binaries. The spoofed kit ships a 5.6 MB ReShade build
(`prismshade-reshade.dll`) with no licence text of any kind and no product README. If the distribution
is meant to be shippable, this is the one item that is not a technical trade-off.

### V3 — README claims that the build does not deliver (Low, documentation)

`build-spoofed.ps1:521-527` lists five hardening claims. Against the shipped kit:

| Claim | Reality |
|---|---|
| overlay and controller refuse a debugger | true for `PrismShadeRuntime.exe` |
| threads hidden from debug events | true for `PrismShadeRuntime.exe` |
| kernel debug registers cleared | true for `PrismShadeRuntime.exe` |
| each image wipes its PE headers | false — the runtime DLL, add-on, proxy and producer never call `MSSpoof` |
| no debug dir, no PDB, no Rich header, no timestamp | PDB and debug dir true; Rich header false (R1); timestamp randomised, not absent |

---

## 10. Recommended order of work

1. Wire the guard or delete it. If kept: guard → scrub → obfuscate → sign only un-packed images, and
   teach `MSIntegrity` to find the code section by `IMAGE_SCN_MEM_EXECUTE`, not by name.
2. Move signing after packing, and cover `.addon`.
3. Add `PrismShadeProducer` and `prismshade-logview` to the artifacts output loop and to the spoof
   build's target list; fail the script when a wanted file is missing instead of warning.
4. Build `PrismShadeRuntime` in the spoof tree (link `prismshade_spoof`, `PRISMSHADE_PROTECT`), or
   stop describing the kit as spoofed.
5. Make the mapper refuse an image with an empty relocation directory and a non-zero delta; that is
   the real safety net for the packed stub.
6. Fix the Rich-header locator, and add a build-machine-path grep to the pipeline (the harden script
   already has one).
7. Add a post-build kit verification that extracts the payload, compares the listing to `$wanted`
   and runs the three self-tests.
8. Write a manifest (or at least a `.sha256` file) next to `PrismShade.exe`.

Nothing in this report was changed on disk.


---

## 11-renderer

# Audit 11 — Overlay renderer

Scope: `windows/overlay/MSOverlayRender.h`, `windows/overlay/MSOverlayRender.cpp`.
Read-only. Callers consulted: `windows/overlay/MSWindowsOverlay.cpp`,
`windows/overlay/MSOverlayFeed.cpp`, `windows/overlay/MSDepthProbe.cpp`,
`windows/bridge/MSSharedDepth.cpp`, `windows/bridge/MSColorPublisher.cpp`,
`windows/transport/MSDepthPacket.cpp`.

Producer conventions confirmed against the bridge, not guessed:
- colour: producer writes under key 0, releases to 1; consumer acquires 1, releases 0.
- depth: producer writes under key 0, releases to 0; consumer acquires 0, releases 0.
- depth handle travels in `DepthHeader::drawVertices`.

## Ranked findings

| # | Sev | Area | One line |
|---|---|---|---|
| H1 | High | frame lag | Depth attachment is one frame stale whenever the source size differs from the swap chain, while colour is current |
| H2 | High | keyed mutex | Shared depth is bound to the shader/probe even when `AcquireSync` failed |
| H3 | High | resource lifetime | `CopyResource` into a depth texture still bound as the DSV |
| H4 | High | resource lifetime | `R32_TYPELESS` → `D32_FLOAT` copy is not a legal `CopyResource` |
| H5 | High | recording | `read_frame` reuses stale staging textures: OOB read after a size change, cropped depth when supersampling |
| H6 | High | SV_Depth | Unbound depth SRV makes the shader write depth 0.0 over the whole attachment |
| H7 | High | resource lifetime | Capture path copies `source.Format` verbatim and passes a null SRV desc → typeless capture dies |
| M1 | Med | scaling | `upscale_` means "any mismatch"; sharpen and box filter both run on a downscale, sharpen runs on supersampling |
| M2 | Med | scaling | `sourceWidth_`/`sourceHeight_` and both flags never updated on the colour path or on resize |
| M3 | Med | scaling | Downscale taps fixed at ±0.5 texel: correct only at exactly 2× |
| M4 | Med | shader | Depth sampled with a linear filter; probe samples point → the validated value is not the written value |
| M5 | Med | frame lag | Frame generation adds a present that steals a refresh slot; the *second* present is the one that waits |
| M6 | Med | HRESULT | One `ResizeBuffers` failure ends the session, including the retryable ReShade-holds-backbuffer case |
| M7 | Med | resource lifetime | Failed depth re-adopt retries `OpenSharedResource` every frame forever |
| M8 | Med | scaling | Shared depth of a different size is silently stretched and written as if aligned |
| M9 | Med | keyed mutex | Three-sighting rule reports success for the pending handle while drawing the old surface |
| L1 | Low | HRESULT | `ReleaseSync`, `As(&keyed)`, three `CreateShaderResourceView` results ignored |
| L2 | Low | HRESULT | Extra frame-gen `Present` result ignored; `presented_` increments anyway |
| L3 | Low | HRESULT | `set_blend` `Map` failure draws with the previous frame's constants |
| L4 | Low | API | `read_color` assumes 4-byte pixels and allocates staging per call |
| L5 | Low | depth | `check_depth` can never pass once the attachment holds real depth |
| L6 | Low | lifetime | `depth_shader_view()` hands a raw pointer across the export without a lock |
| L7 | Low | scaling | Nearest resample in `upload_depth` is blocky for large ratios |
| L8 | Low | HRESULT | `D3DCompile` error blob is dropped; a shader failure is undiagnosable |

---

## H1 — Depth is one frame behind the colour (`.cpp:653-675`)

```cpp
653: const bool delayDepth = upscale_ && previousDepth_ != nullptr;
670: if (delayDepth) {
671:    context_->CopyResource(outputDepth_.Get(),
672:       previousDepthValid_ ? previousDepth_.Get() : sharedDepth_.Get());
673:    context_->CopyResource(previousDepth_.Get(), sharedDepth_.Get());
674:    previousDepthValid_ = true;
675:    depthInput = previousDepthSrv_.Get();
```

The comment in `.h:129-130` says "the upscaler holds the colour back a frame". There is no
upscaler and no colour delay: `import_capture` (`.cpp:347`) and `import_color` (`.cpp:298`)
both land in this frame's colour texture, and the shader draws it in the same pass. The only
frame-to-frame colour blend is frame generation (`.cpp:152-155`), which is off by default.
So the attachment gets the *previous* frame's depth and this frame's colour.

`upscale_` is true for any source/swapchain mismatch (`.h:37`), which includes the extremely
common "game renders at 67–90 % and the output is the window" case. Every depth-reading effect
then sees depth one capture older than the image it is shading.

Fix: delete `delayDepth` and the `previousDepth_` chain, or delay the colour by the same frame
in the same branch. Do not delay one and not the other. Note that `depthInput` at 675 is already
pointing at the just-refreshed `previousDepth_` (current frame) while the attachment holds the
old one, and `depth_shader_view()` (`.h:89`) returns that same current-frame view to ReShade —
so the add-on and the attachment disagree about which frame they are on. That inconsistency is
the clearest evidence the branch is wrong.

## H2 — Producer surface sampled without the key (`.cpp:649-654`)

```cpp
649: sharedHeld = SUCCEEDED(sharedDepthOwnership_->AcquireSync(0, 6));
...
654: ID3D11ShaderResourceView *depthInput = haveShared ? sharedDepthSrv_.Get() : depthView_.Get();
```

`depthInput` ignores `sharedHeld`. On a missed key the shader (`rawDepth.Sample`, `.cpp:148`),
the probe (`.cpp:687`) and the copy at 677 all touch a surface the producer may be writing —
which is exactly what the mutex exists to prevent. The rest of the comment at 641-648 says a
missed key must cost "one frame of the same surface", but it currently costs one frame of a
torn surface.

Fix:

```cpp
ID3D11ShaderResourceView *depthInput = haveShared
   ? ((sharedDepthOwnership_ && !sharedHeld) ? depthView_.Get() : sharedDepthSrv_.Get())
   : depthView_.Get();
depthInput = depthInput ? depthInput : blankDepthView_.Get();  // see H6
```

and gate the copy at 677 on `sharedHeld` (already gated) *and* on `depthInput` being the shared
view. The add-on export (`.h:92`) has the same hole: `depth_shader_view()` returns
`sharedDepthSrv_` with no key held. While `exposeDriverDepth` is false the acquire block is
skipped entirely (`.cpp:625`, `640`), so the add-on samples an unlocked surface every frame.
That is the path ReShade actually uses, so it is the more common of the two.

## H3 — Copy into the bound depth target (`.cpp:660-681`)

`draw()` binds `outputDepthView_` at `.cpp:694` and never unbinds it. The next call to `draw()`
reaches `CopyResource(outputDepth_, ...)` at 671/677 with that DSV still bound to the output
merger. `import_color` and `import_capture` both unbind slots 0-2 before their copies
(`.cpp:295`, `343`); `upload_depth` unbinds slot 1 before `UpdateSubresource` (`.cpp:489`).
The depth copy is the one place that does not follow the pattern.

D3D11 requires copy destinations to be unbound; the debug layer flags it and drivers are not
obliged to be kind.

Fix: one line before the copy:

```cpp
context_->OMSetRenderTargets(0, nullptr, nullptr);
```

(the draw re-binds at 694 anyway). Same for `read_frame`'s `CopyResource(recordDepth_, outputDepth_)`
at `.cpp:380` when called right after a draw that left the DSV bound.

## H4 — Typeless depth copies (`.cpp:665-677`, `.cpp:244-245`)

```cpp
665: const bool same = source.Width == target.Width && source.Height == target.Height
666:    && (source.Format == target.Format
667:       || (source.Format == DXGI_FORMAT_R32_TYPELESS && target.Format == DXGI_FORMAT_D32_FLOAT)
668:       || (source.Format == DXGI_FORMAT_D32_FLOAT && target.Format == DXGI_FORMAT_R32_TYPELESS));
```

The check deliberately accepts a typeless↔typed pair, then calls `CopyResource`, which requires
identical formats. The bridge shares whatever the client chose (`MSSharedDepth.cpp:30-40`), so a
typless client depth is a normal input, not a corner case. `previousDepth_` is created as
`D32_FLOAT` (`.cpp:229`, `244`) and `any` shared surface can be `R32_TYPELESS`.

Result: debug-layer error, and on some drivers the copy does not happen — the attachment keeps
the previous frame, which then reads as depth lag on top of H1.

Fix: make `outputDepth_` and `previousDepth_` `DXGI_FORMAT_R32_TYPELESS` and reach them only
through the views already created (`D32_FLOAT` DSV, `R32_FLOAT` SRV, `.cpp:232-241`). Then every
copy in the file is typeless→typeless and the `same` check reduces to width/height. The comment
at `.cpp:224-229` about the NVIDIA driver scanning the resource format needs re-testing; if the
driver really needs `D32_FLOAT` on the attachment, keep the attachment typed and copy through a
scratch typeless texture instead of relaxing the format check.

## H5 — `read_frame` staging lifetime and cropping (`.cpp:354-404`)

```cpp
360: if (!recordColor_) { ...CreateTexture2D(&staging...) }
368: if (!recordDepth_) { ...CreateTexture2D(&staging...) }
379: context_->CopyResource(recordColor_.Get(), color_.Get());
380: context_->CopyResource(recordDepth_.Get(), outputDepth_.Get());
384: width = colour.Width;
```

Three separate defects:

1. **Lifetime.** `recordColor_`/`recordDepth_` are created once from the *first* frame's
   descriptor and never invalidated. `import_capture` (`.cpp:315-333`) and `resize`
   (`.cpp:189-250`) both change the colour/depth size without touching them. `CopyResource`
   then fails (return ignored), `Map` succeeds on the old texture, and the `memcpy` loop at
   387-391 reads `height` rows from a buffer that has the old height — a heap over-read as
   soon as the frame grows. The same applies to `recordDepth_` at 397-401.
2. **Cropping.** `depth` is filled with `width`/`height` taken from the *colour* descriptor
   while the source is `outputDepth_`, which is swap-chain sized. With `outputHeight` set
   (supersampling), 1920×1080 colour is recorded with the top-left 1920×1080 corner of a
   2560×1440 depth — misaligned by 33 % in both axes, silently.
3. **Ignored failures.** Both `CopyResource` calls discard their HRESULT, so (1) and (2) are
   invisible in the log.

Fix: key the staging pair on `{width, height, format}` and recreate on mismatch; check both
`CopyResource` results; and resample the depth rows/columns into the colour size while copying,
or record `depth_` (which `upload_depth` already sizes to the colour). Suggested shape:

```cpp
if (!recordColor_ || stagingWidth_ != colour.Width || stagingHeight_ != colour.Height
   || stagingFormat_ != colour.Format) { /* recreate both, store the key */ }
```

## H6 — Depth 0.0 written when no depth is ready (`.cpp:694-704`, `.cpp:148`)

```cpp
694: context_->OMSetRenderTargets(1, &output, exposeDriverDepth ? outputDepthView_.Get() : nullptr);
697: context_->OMSetDepthStencilState(depthCopied ? depthKeepState_.Get() : depthState_.Get(), 0);
702: ID3D11ShaderResourceView *resources[] = {colour, haveShared ? depthInput : (depthReady ? depthInput : nullptr),
```

`depthState_` has `DepthWriteMask = ALL` and `DepthFunc = ALWAYS` (`.cpp:178-182`), so the
shader writes `SV_Depth` on every pixel. When `!haveShared && !depthReady` (the entire
window-capture path, and the interval before the first take) slot 1 is null and
`rawDepth.Sample` returns 0.0. The clear at `.cpp:626` to 1.0 is immediately overwritten with
0.0 across the frame, so the driver's post-processing (the reason the attachment is bound at
all, per the comment at 690-693) sees a scene where everything is at the near plane.

Fix: keep a 1×1 `R32_FLOAT` texture holding 1.0 and bind it for slot 1, or select
`depthKeepState_` whenever no depth source exists (nothing to write, clear stays 1.0).
The second is one line and matches the existing intent of `depthCopied`:

```cpp
const bool haveDepthInput = haveShared || (depthReady && depthView_);
context_->OMSetDepthStencilState(depthCopied || !haveDepthInput ? depthKeepState_.Get() : depthState_.Get(), 0);
```

## H7 — Capture format not sanitised (`.cpp:314-327`)

```cpp
314: const bool matches = color_ && descriptor.Width == width && descriptor.Height == height && descriptor.Format == source.Format;
...
324: descriptor.Format = source.Format;
326: if (!succeeded(device_->CreateTexture2D(&descriptor, nullptr, color_.GetAddressOf()))
327:    || !succeeded(device_->CreateShaderResourceView(color_.Get(), nullptr, colorView_.GetAddressOf()))) return false;
```

Desktop duplication frames are commonly `B8G8R8A8_UNORM` (fine) but the interface also hands out
`*_TYPELESS` and sRGB variants. `CreateShaderResourceView(texture, nullptr, ...)` fails on a
typeless texture, so the capture path returns false on every frame with no diagnostic, and the
caller (`MSWindowsOverlay.cpp:1046`) just `continue`s.

Fix: map to a typed format before creating and pass an explicit SRV desc:

```cpp
D3D11_SHADER_RESOURCE_VIEW_DESC view{};
view.Format = dxgi_typed(source.Format);      // *_TYPELESS -> UNORM/_SRGB
view.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
view.Texture2D.MipLevels = 1;
```

The colour path is already safe because `.cpp:269` requires the shared texture to be exactly one
of `color_format()` (`Rgba8/Bgra8/Rgb10a2/Rgba16Float`).

---

## M1 — `upscale_` is "anything that is not 1:1" (`.h:31-39`)

```cpp
37: upscale_ = width != 0 && height != 0 && (width != width_ || height != height_);
38: downscale_ = width != 0 && height != 0 && width > width_;
```

- A downscale sets `upscale_` too, so the shader runs the 4-tap sharpen *and* the 4-tap box
  filter (`.cpp:124-146`). Sharpening before the box filter puts back the aliasing the filter
  was supposed to remove.
- A vertical-only mismatch (`width == width_`, `height > height_`) sets `upscale_` but not
  `downscale_`, and the ratio at `.cpp:134` uses x only → strength 0.2 for a 2× vertical stretch.
- Supersampling (swap chain larger than the window, `resize(..., renderHeight)`) is treated as
  an upscale against `width_`, so the capture is sharpened at 1440 and then `Present` throws
  the detail away on the way down to 1080. The sharpen only pays for itself against the
  *window*, and the shader is never told the window size.

Fix, lazy version: delete both flags and let the shader decide from what it already has.

```hlsl
float2 ratio = screenSize * inverseTexel;            // output px per source px
if (any(ratio > 1.02))  { /* sharpen, strength from max(ratio.x, ratio.y) */ }
if (any(ratio < 0.98))  { /* box filter */ }
```

If supersampling should not sharpen, pass `windowHeight_`/window width in the spare
`blend.y` slot and use `displayRatio` for the sharpen test instead of `ratio`.

## M2 — Source size and flags go stale (`.cpp:189-250`, `.cpp:252-303`)

`set_source_size` is called from exactly one place: `import_capture` (`.cpp:348`). So:

- `import_color` (the hook path, the primary path) never updates `sourceWidth_`/`sourceHeight_`
  or the two flags. A session that starts on window capture and then gets colour keeps the
  capture's flags and inverse-texel for the rest of the run.
- `resize` changes `width_`/`height_` but leaves `sourceWidth_`, `upscale_`, `downscale_`
  untouched, so a window resize is interpreted against the old output size until the next
  capture import.

Fix: call `set_source_size(descriptor.Width, descriptor.Height)` at the end of the
`changed` block in `import_color` (`.cpp:277-281`), and clear `sourceWidth_ = sourceHeight_ = 0;
upscale_ = downscale_ = false;` in `resize`. The shader-side fix in M1 makes this
class of bug impossible.

## M3 — Downscale footprint (`.cpp:140-146`)

```cpp
141: float3 a = scene.Sample(linearSampler, uv + float2(-inverseTexel.x, -inverseTexel.y) * 0.5).rgb;
```

Four bilinear taps at ±0.5 source texel cover a 2×2 source footprint — exactly a 2× downscale,
which is the only ratio where this is a box filter. At 4× the 4×4 footprint is sampled in its
central 2×2 only, so the "supersample" claim in `.h:174-176` holds only up to 2×.

Fix: scale the offsets with the ratio, `d = 0.5 * (ratio - 1)` in source texels (0 at 1×,
0.5 at 2×, 1.5 at 4×), and clamp `ratio` to 4; above that, chain a mip or add a second ring
of taps.

## M4 — Depth is bilinearly filtered (`.cpp:148`)

```hlsl
148: output.depth = rawDepth.Sample(linearSampler, uv);
```

Averaging depth across a silhouette produces values that belong to neither surface, and those
values are then written into the depth attachment that effects sample. `DepthProbe` uses
`SceneDepth.Load` (`MSDepthProbe.cpp:22`), i.e. point, so "validated" is verified on a
different value than the shader writes.

Fix: `.Load(int3(uv * depthSize, 0))` (pass the depth dimensions, or call
`rawDepth.GetDimensions`), or a second `D3D11_FILTER_MIN_MAG_MIP_POINT` sampler. Point sampling
also removes the need for the depth texture to be in a filterable format.

## M5 — Frame generation steals refresh slots (`.cpp:727-733`, `.cpp:82`)

```cpp
82:  frameLatencyLimited_ = ... SetMaximumFrameLatency(1);
727: if (frameGeneration_ && previousColorView_) {
728:    set_blend(0.5f); ... swap_->Present(0, 0); ++presented_;
731: }
735: set_blend(0.0f);
763: lastResult_ = swap_->Present(waitForRefresh ? 1 : 0, 0);
```

The loop is paced to one draw per refresh (`pacers`, `MSWindowsOverlay.cpp:1346-1348`), and
frame latency is 1. With a 60 Hz client on a 60 Hz panel the extra `Present(0)` consumes the
only free queue slot, the following `Present(1)` blocks for the next vblank, and the loop then
sees a full refresh interval elapsed and draws again. Net effect: one real frame per two
refreshes plus one 50/50 blend of that frame and the one before — the capture rate halves and
the display shows a permanent half-frame smear. The cap at 2× is documented (`.h:40-42`) but the
precondition "display refresh ≥ 2× capture rate" is never checked.

Fix: enable frame generation only when the measured present rate can exceed the refresh, e.g.
compare `presented_` against the client frame index over a second before turning it on; or
present the ghost only when the previous `Present(1)` returned in under half a refresh.
`frame_generation()`/`set_frame_generation` are already there — this is a policy change at the
menu, not new renderer code.

## M6 — Resize failure is fatal (`.cpp:216`, `MSWindowsOverlay.cpp:1315-1318`)

`ResizeBuffers` returns `DXGI_ERROR_INVALID_CALL` when any reference to a backbuffer remains.
ReShade is loaded into this process and hooks this swap chain (`MSWindowsOverlay.cpp:891-911`),
so a transient hold during a resize is expected, and the caller treats the first failure as
fatal (`fatal = true; break;`) — the overlay exits on an F11.

Fix: on `DXGI_ERROR_INVALID_CALL` retry the resize a bounded number of times on the next pass
(keep the old swap chain, return `false`, and have the caller log-and-continue for a few
consecutive failures before giving up). `resize` already resets the RTV before calling, so the
only missing piece is backoff at the call site.

Related, smaller: `resize` releases `output_` and the depth resources but returns before
restoring `width_`/`height_`, so `present_size()` reports the old chain after a failed resize.
Harmless if the retry lands, confusing in the log at `.cpp:1425`.

## M7 — Dead producer costs an open per frame (`.cpp:511-535`)

```cpp
511: const bool first = sharedDepth_ == nullptr;
512: if (!first) {
...
519:    if (pendingDepthSightings_ < 3) return true;
520: }
```

On a failed open (`.cpp:530-534`) the function returns `false` after resetting
`sharedDepth_`/`sharedDepthSrv_`, but `pendingDepthHandle_`/`pendingDepthSightings_` keep their
values. Every subsequent frame sees `pendingDepthSightings_ >= 3` and calls
`OpenSharedResource` + `CreateShaderResourceView` again. A dead producer or a wrong-adapter
session therefore pays an open and a view creation per frame for the whole run.

Fix: on failure set `pendingDepthSightings_ = 0;` and `pendingDepthHandle_ = 0;`, or keep a
timestamp and back off to one attempt per second. `sharedError_` is already logged on change
(`MSWindowsOverlay.cpp:1169-1174`), so backing off loses no diagnostics.

## M8 — Size-mismatched shared depth is silent (`.cpp:665-681`)

If the client renders at a different resolution than the client area (render scale, dynamic
resolution), `same` is false, `depthCopied` stays false, and the shader samples
`sharedDepthSrv_` at screen uv and *writes it* through `SV_Depth` (`depthState_`, write mask
ALL). The depth attachment therefore holds a stretched depth over colour that is not stretched,
with no log line. This is the same mismatch `upload_depth` refuses at `.cpp:447`
(`scene_dimensions_match`); the shared path has no equivalent gate.

Fix: when `!same`, log once per handle (`DEPTH shared-size-mismatch src=%ux%u dst=%ux%u`) and
either fall back to the uploaded depth / keep-state, or resample the copy through a scratch
texture with `CopySubresourceRegion` into a matching-size target (the copy cannot resample by
itself).

## M9 — Pending handle reported as adopted (`.cpp:513-520`)

```cpp
513: if (pendingDepthHandle_ == header.drawVertices) { ++pendingDepthSightings_; }
...
519: if (pendingDepthSightings_ < 3) return true;
```

Returning `true` on sightings 1 and 2 tells the caller (`depthReady = adopt_shared_depth(...)`,
`MSWindowsOverlay.cpp:1167`) that the new surface is live while the old one is still bound.
Combined with the size check in M8 that is exactly the 3-frame stretched/stale depth window after
a client resize or view switch. The intent (avoid flicker) is right; the return value is not.

Fix: return `sharedDepth_ != nullptr` on those frames — the pending surface is not used, but
the existing one is still valid, so the caller does not need to flip `depthReady` to false and
the log stops claiming an adoption that has not happened.

---

## Low

- **L1 — unchecked results.** `sharedDepthOwnership_->ReleaseSync(0)` (`.cpp:683`) and
  `opened.As(&sharedDepthOwnership_)` (`.cpp:560`) ignore failure: a producer that publishes
  keyed but whose `As` fails is sampled unlocked (H2 with no way to tell). `CreateShaderResourceView`
  at `.cpp:292`, `340`, `614` can fail and leave a texture without a view; frame generation then
  silently skips (`.cpp:727`), which is acceptable behaviour but should be recorded. Fix: `succeeded()`
  on each, and on the `As` failure treat the surface as un-keyed *and* log it once.
- **L2 — ghost present result** (`.cpp:731`): `swap_->Present(0,0)` is not checked and `presented_`
  increments regardless, so `presented()` (the number the menu and the log report) can overcount
  after a device loss. Fix: `if (SUCCEEDED(swap_->Present(0,0))) ++presented_;`.
- **L3 — constant buffer** (`.cpp:710-720`): `Map` failure returns from the lambda and the draw
  still runs with the previous constants. After a resize that means one frame drawn with the old
  `screenSize`, which shows as a squashed image. Fix: `bool set_blend(float)` and `return false`
  from `draw` on failure.
- **L4 — `read_color`** (`.cpp:406-427`): allocates and destroys a staging texture per call
  (twice per frame in `run_capture_check`, with a 500 ms warm-up), and its 4-byte pixel math is
  only correct for `B8G8R8A8`/`R8G8B8A8`. HDR captures (`R10G10B10A2`) read the wrong byte and
  fail the check with no message. Fix: reuse one staging texture keyed on size/format, and
  return false for formats other than the two 8-bit ones (or decode properly).
- **L5 — `check_depth`** (`.cpp:790-811`): compares the *attachment* against the preview pattern.
  Once the attachment holds shared or copied depth (H3/H4 path, or `run_capture_check`) the values
  are game depth, so the test returns false forever. Also `controlDepthReadback_` is sized from
  `outputDepth_` at first use only and is not invalidated when `outputDepth_` is recreated
  (`.cpp:231`) — only `resize` resets it (`.cpp:215`). Fix: test `depth_` (the uploaded take) or
  document the precondition; invalidate on the same key as M/H5.
- **L6 — export lifetime** (`.h:83-93`): `depth_shader_view()` returns a raw pointer and
  `overlay_depth_shader_view()` dereferences `gLive` with no lock; `adopt_shared_depth` resets the
  view on the render thread (`.cpp:523-525`). Safe only while the add-on callback runs on the
  thread that calls `Present`, which is the current arrangement. Fix: add a comment naming that
  assumption, or hand the add-on its own `ComPtr` via the real interface instead of a raw view.
- **L7 — `upload_depth` resample** (`.cpp:459-472`): nearest-neighbour for all ratios. Correct for
  the 32×18 bridge grid, blocky for a 960×540 take into 1920×1080. Fix: nearest when
  `header.width <= 64` (the `bridgeTake` flag already exists), 2×2 average otherwise.
- **L8 — compile diagnostics** (`.cpp:161-164`): the `errors` blob is never printed. A shader
  failure at start-up yields one HRESULT with no reason. Fix: on failure, `fprintf(stderr, "%s", ...)`
  from `errors->GetBufferPointer()`.

---

## What is right, briefly

- Colour key ping-pong matches the publisher (`AcquireSync(1)` / `ReleaseSync(0)` against
  `MSColorPublisher.cpp:209-218`); depth key 0 matches `MSSharedDepth.cpp:78-81`.
- Ordering in `import_color`/`import_capture` is correct: previous colour is preserved before
  the current texture is overwritten (`.cpp:297-298`, `345-347`), and the SRV slots are unbound
  before the copy.
- Constant buffer layout matches the HLSL exactly: four `float2` = 32 bytes (`.cpp:173`,
  `104-108`, `713-717`).
- Fullscreen-triangle vertex shader and per-band viewport split are sound; `SV_Position` is
  absolute, so `uv = position / screenSize` stays correct across band viewports (`.cpp:119`,
  `752-761`).
- `upload_depth` validates payload size and bounds before touching `pixels` (`.cpp:435-447`,
  `MSDepthPacket.cpp:39-46`), and the resample indices are clamped (`.cpp:462-466`).
- Three-sighting adoption, bounded 6 ms key wait, and the "shared is the only source once live"
  policy are all reasonable; the problems above are in the details, not the design.


---

## 12-capture

# Audit 12 — Capture sources and the overlay feed

Read-only. Nothing was built, edited, or run.

Scope:

| Subject | Path | Lines |
|---|---|---|
| WGC window capture | `windows/overlay/MSWindowCapture.cpp` | 574 |
| Desktop Duplication | `windows/overlay/MSDesktopCapture.cpp` | 338 |
| Backend selection | `windows/overlay/MSOverlayCapture.cpp` | 109 |
| Pipe + bridge feed | `windows/overlay/MSOverlayFeed.cpp` | 418 |

Callers and contracts consulted: `MSCaptureSource.h`, `MSCapturePolicy.h`,
`MSWindowsOverlay.cpp:690-1460` (the loop that consumes all four files),
`transport/MSWindowsPipe.cpp`, `transport/MSWindowsFrame.cpp/.h`,
`transport/MSColorPacket.h`, `transport/MSDepthPacket.cpp/.h`,
`overlay/MSOverlayRender.cpp:252-568` (import/adopt/upload),
`bridge/MSBridgeLayout.h`, `transport/MSBridgeRing.h`,
`bridge/MSColorPublisher.cpp`, `stub/MSDepthStub.cpp:3100-3564`.
The `MSWindowsOverlay.cpp` loop is out of the four-file scope but is where
every capture/feed defect becomes visible, so it is cited where it matters.

Producer conventions confirmed against the writers, not guessed:

- WGC: free-threaded pool, 3 buffers, `B8G8R8A8_UNORM`, border and cursor
  requested off; the frame-arrived handler is an `IAgileObject` holding a
  duplicated auto-reset event.
- Desktop: duplication is restricted to the renderer's own adapter,
  `B8G8R8A8_UNORM` requested via `DuplicateOutput1`, rotation refused; the
  overlay window is set to `WDA_EXCLUDEFROMCAPTURE` for the duration.
- Bridge thumbnail: header at `0xB88` = `{width, height, format, tick,
  samples}`, grid at `0xC00` = 32×18 `float32`; GPU handoff at `0x16D0` =
  `{handle, width, height, frame}`. Both match `MSBridgeLayout.h` and
  `publish_gpu_handoff` (`MSDepthStub.cpp:3119-3126`).
- Pipe colour: `Frame` with session/generation/index, keyed-mutex key 1→0.
  Pipe depth: frame counter + `capturedMilliseconds`, payload exactly
  `width*height*4`, dimensions gated at 4096 by `depth_payload_bytes`.

## Ranked findings

| # | Sev | Area | One line |
|---|---|---|---|
| H1 | High | retry | A failed `capture.start` is retried on every loop pass, up to ~100 full WGC/duplication setups per second |
| H2 | High | reanchor | A dead desktop source reports `active()` forever; the backend policy is never re-run |
| H3 | High | feed | A published-but-unopenable GPU depth handle permanently starves the 32×18 thumbnail fallback |
| M1 | Med | affinity | `DesktopCapture::stop` clears the overlay's own `WDA_EXCLUDEFROMCAPTURE`, and nothing restores it |
| M2 | Med | reanchor | The reanchor path restarts the desktop source on a resize that source already handles, blanking it for ≥250 ms |
| M3 | Med | teardown | A failed `StartCapture` leaves `WindowCapture` with a live session and `active() == true` |
| M4 | Med | dedup | One `Error::Stale` colour frame tears down the colour pipe |
| M5 | Med | reconnect | A rejected depth header reconnects and resets the log cap, so a protocol mismatch floods the log and the pipe |
| M6 | Med | lifecycle | Feed state survives `stop()`; `start()` does not stop first |
| M7 | Med | pairing | Pipe colour and pipe depth have no cross-lane correlation; the bridge pairs them by design |
| M8 | Med | trust | The pipe server is unauthenticated and colour has no process check |
| L1 | Low | frames | A frame is `Reset()` without `Close()` on three paths |
| L2 | Low | feed | `bridgeFresh_` is dead; bridge exceptions never set `failure_` |
| L3 | Low | feed | Bridge polling costs a temp read + `OpenProcess` + RPM every 16 ms; pass-ring RPM every iteration |
| L4 | Low | feed | `drain_pass_ring` leaks its `FILE*` and keeps function-local statics |
| L5 | Low | reanchor | Debounce statics survive a stop; `haveActiveRegion` is not reset on a target change |
| L6 | Low | desktop | `EnumOutputs` loop is unbounded and ignores non-`NOT_FOUND` failures |
| L7 | Low | bridge | GPU/thumbnail fields are cast and trusted without the pipe path's bounds gate; header/grid pair is torn |
| L8 | Low | feed | `depth()` re-copies the whole byte take every overlay frame; the cap allows a 64 MB take |
| L9 | Low | WGC | Hard-declared IIDs, one unverified; a wrong delegate IID costs the event, not frames |

---

## H1 — Capture start retried with no backoff (`MSWindowsOverlay.cpp:1025-1036`, `1447-1448`)

```cpp
1025: const bool startable = !capture.active() && liveTarget != nullptr && !IsIconic(liveTarget);
1026: if (startable) {
1027:    if (capture.start(liveTarget, renderer->device())) { ... }
1032:    } else if (capture.last_result() != loggedCaptureResult) { ... }
...
1447: if (!currentColor) {
1448:    Sleep(10);
```

`OverlayCapture::start` (`MSOverlayCapture.cpp:14-39`) begins with `stop()`
and rebuilds from scratch on every call: activation factory, capture item,
`CreateFreeThreaded` pool, capture session, event handler, session properties.
When every attempt fails — the normal outcome when the window cannot be
captured (WGC refuses the window, the desktop has no output on the renderer's
adapter, or the output is rotated) — the loop calls it again 10 ms later. That
is up to 100 WGC/duplication setups a second for the whole session, with the
log deduplicated by `loggedCaptureResult` so the cost is invisible except as
CPU and COM churn.

Fix: one retry clock at the call site.

```cpp
ULONGLONG nextCaptureAttempt = 0;
const bool startable = !capture.active() && liveTarget != nullptr && !IsIconic(liveTarget)
   && GetTickCount64() >= nextCaptureAttempt;
if (startable && !capture.start(liveTarget, renderer->device()))
   nextCaptureAttempt = GetTickCount64() + 500;
```

While the game is minimised `!IsIconic` suppresses the start entirely; the
retry resumes the moment it is restored, which the same clock covers.

## H2 — A dead desktop source never yields (`MSDesktopCapture.cpp:236-239`, `246-267`; `MSOverlayCapture.cpp:48-51`)

```cpp
236: bool DesktopCapture::active() const
237: {
238:    return state_->window != nullptr;
239: }
...
251: const bool monitorChanged = state.duplication && MonitorFromWindow(...) != state.monitor;
257: if (!state.duplication) {
258:    const ULONGLONG now = GetTickCount64();
259:    const bool rebuildDue = state.lastRebuild == 0 || now - state.lastRebuild >= kRebuildMilliseconds;
262:    const HRESULT opened = open_duplication(state);
```

`active()` tracks `window`, which is only cleared by `stop()`. `OverlayCapture`
only calls start again when `!capture.active()` (`MSWindowsOverlay.cpp:1025`).
The stops that can happen without a frame are `targetChanged` (which requires
the window handle itself to change) and the colour-feed pause; neither fires on
a monitor or adapter move, and the reanchor path is inside
`if (capture.next_frame(...))`, so a source that returns no frames never reaches
it.

Consequences, all permanent until the user changes mode:

- moving the game to a monitor on the other adapter makes `open_duplication`
  return `kCaptureRefused` at line 92 every 250 ms;
- moving it to a rotated monitor makes the upright check at 112-116 refuse;
- a duplication that cannot be re-opened after a mode change keeps failing
  with `DXGI_ERROR_NOT_CURRENTLY_AVAILABLE`.

The overlay hides the window (`currentColor` false) and logs
`CAPTURE frame failed` once. The automatic policy's whole point is "else the
desktop path, else window capture"; that fallback is only evaluated at initial
start. A desktop-only session (`PRISMSHADE_CAPTURE=desktop`) and the Windows 10
automatic path (border refused, so desktop first) both live here.

Fix: track repeated open failures and expose them as death, not as activity.

```cpp
// add to DesktopCaptureState
ULONGLONG failingSince = 0;
// next_frame, after open_duplication fails:
if (state.failingSince == 0) state.failingSince = GetTickCount64();
// next_frame, after a successful open:
state.failingSince = 0;
...
bool DesktopCapture::active() const
{
   return state_->window != nullptr
      && !(state_->failingSince != 0 && GetTickCount64() - state_->failingSince > 2000);
}
```

Any `active() == false` then sends the loop through `OverlayCapture::start`,
which re-runs `capture_attempts` and can land on window capture.

## H3 — GPU handoff starves the thumbnail fallback (`MSOverlayFeed.cpp:318-353`, `365-368`)

```cpp
323: if (gpuReadable && gpu[0] != 0 && gpu[1] != 0 && gpu[2] != 0 && gpu[3] != lastGpuFrame) {
...
327:    frame.reason = DepthReason::SharedDepth;
...
332:    frame.frame = ++sequence;
...
351:    WaitForSingleObject(stopped_.get(), 16);
352:    continue;
353: }
354: std::uint64_t header[5]{};
...
365: if (!ok || header[0] == 0 || header[4] == 0 || header[4] == lastSamples) { ... }
```

The GPU branch `continue`s before the thumbnail read. The overlay's
`adopt_shared_depth` can fail for the whole session — wrong adapter, a
surface the vGPU driver will not share, a typeless depth it cannot view
(`MSOverlayRender.cpp:529-557`) — and while it keeps failing, the bridge keeps
publishing `SharedDepth` on every new `gpu[3]`. The thumbnail path, written
explicitly as the fallback for "a host that never got a surface", never runs
because the GPU record is present, not absent. The comment at 314-317 says the
grid is "only a fallback for a host that never got a surface" — the host that
got a surface it cannot open is the case it misses.

Fix: give the feed the one fact only the renderer has.

```cpp
// OverlayFeed.h
std::atomic<ULONGLONG> sharedRejectedMilliseconds_{0};

// overlay, when adopt_shared_depth returns false:
feed.shared_rejected();

// receive_bridge, before the GPU branch:
const ULONGLONG rejected = sharedRejectedMilliseconds_.load();
if (rejected != 0 && GetTickCount64() - rejected < 2000) { /* skip GPU, take grid */ }
```

The thumbnail publish uses `GetTickCount64()` for its timestamp and is a real
DepthBytes take, so the overlay resumes with usable depth and retries the
shared handle two seconds later. `adopt_shared_depth`'s own three-sighting rule
is unaffected.

---

## M1 — Desktop stop removes the overlay's capture exclusion (`MSDesktopCapture.cpp:228-230`; `MSWindowsOverlay.cpp:709-712`)

```cpp
228: const bool restorable = state.affinityApplied && state.excluded && IsWindow(state.excluded);
229: if (restorable) SetWindowDisplayAffinity(state.excluded, kNoDisplayAffinity);
```

The overlay sets the affinity for its own window before the capture object
exists:

```cpp
709: if (!preview) {
710:    const BOOL excluded = SetWindowDisplayAffinity(window, 0x00000011 /* WDA_EXCLUDEFROMCAPTURE */);
```

`DesktopCapture::stop` then unconditionally writes `WDA_NONE`. It assumes it
owns a setting it did not create. The consequence is not cosmetic: the comment
at `MSWindowsOverlay.cpp:706-708` says the exclusion exists so WGC does not
treat the overlay as an occluder of the game; after any desktop stop the
overlay is capturable and counts as an occluder again. This is hit by every
reanchor, by a failed desktop attempt (the fail lambda calls `stop()`), and by
the final teardown.

Fix: restore what was there, not a constant.

```cpp
// add `DWORD priorAffinity = 0;` to DesktopCaptureState
// start, before SetWindowDisplayAffinity
DWORD previous = 0;
if (!GetWindowDisplayAffinity(state.excluded, &previous)) previous = 0;
state.priorAffinity = previous;
// stop
SetWindowDisplayAffinity(state.excluded, state.priorAffinity);
```

## M2 — Reanchor restarts a source that reanchors itself (`MSWindowsOverlay.cpp:1044-1045`, `1061-1085`; `MSDesktopCapture.cpp:122-164`)

```cpp
1044: const bool regionKnown = capture.frame_is_client_area() ? client_area_region(frameWidth, frameHeight, region)
1045:    : capture_region(liveTarget, frameWidth, frameHeight, region);
...
1077: } else if (regionNow - pendingSince >= 300) {
1082:    capture.stop();
```

For the desktop source `frame_is_client_area()` is true, so `region` is always
`{0, 0, frameWidth, frameHeight}`. `frameWidth/Height` change on every client
resize; `copy_client` already recomputes `target_client_bounds` per frame and
recreates the crop texture on a size change, so a resize needs no restart at
all. The 300 ms debounce nevertheless stops the duplication, which costs:
the overlay keeps importing the *new* crop during the hold (correct image),
then `capture.stop()` releases the duplication and `start` re-opens it; a
re-open immediately after release can return
`DXGI_ERROR_NOT_CURRENTLY_AVAILABLE` and is then throttled by
`kRebuildMilliseconds` (250 ms). A pure desktop resize therefore blanks the
source for a quarter second to fix nothing.

Fix: skip the branch for a source that is already client-cut.

```cpp
const bool shapeMatters = !capture.frame_is_client_area();
...
} else if (shapeMatters && (region.left != activeRegion.left || ...)) {
```

## M3 — A failed `WindowCapture::start` leaves a live session (`MSWindowCapture.cpp:371-374`, `442-445`)

```cpp
371: auto fail = [&state](HRESULT result) {
372:    state.lastResult = result;
373:    return false;
374: };
...
442: result = state.session->StartCapture();
443: if (FAILED(result)) return fail(result);
...
468: bool WindowCapture::active() const
469: {
470:    return state_->session != nullptr;
471: }
```

`CreateCaptureSession` runs before the properties and `StartCapture`; any
failure after it returns through `fail`, which does not call `stop()`. The
session object, pool, item and device stay alive until the next `start()` or
`stop()`, and `active()` reports true for a session that was never started.
`DesktopCapture::fail` (`:182-186`) already does the right thing, so the two
backends disagree about the meaning of a failed start. `OverlayCapture` masks
this today because it only sets `current_` on success, but any health check or
direct user of `WindowCapture` inherits a lie. It is also the exact shape of
state H2 would need a health check for.

Fix: call `stop()` from `fail`, preserving the result first.

```cpp
auto fail = [&state](HRESULT result) { stop(); state.lastResult = result; return false; };
```

`stop()` does not touch `lastResult`, so the order is safe. The borderless
branch at 433-437 already does this by hand and can then use the same lambda.

## M4 — A stale colour frame is fatal to the pipe (`MSOverlayFeed.cpp:56-69`)

```cpp
58: if (!pipe_transfer(...)) { colorError_ = GetLastError(); break; }
59: ColorFrame frame{};
60: const ULONGLONG now = GetTickCount64();
61: if (!decode_color(packet, frame) || receiver.accept(frame.frame, now) != Error::None) {
62:    colorError_ = ERROR_INVALID_DATA; break; }
63: if (!color_fresh(frame, now, 1000)) continue;
```

`Receiver::accept` returns `Error::Stale` for a duplicate or out-of-order
index and `Error::Generation` for a resource change without a generation bump
(`MSWindowsFrame.cpp:166-186`). The depth lane treats an old frame as
skippable (`:120-121`); the colour lane treats it as corruption and drops the
connection. A single republished index costs a full pipe teardown and a log
line; the receiver is created per connection, so the event is rare, but the
cost when it happens is wrong for a dedup signal.

Fix: separate protocol errors from ordering errors.

```cpp
const Error error = decode_color(packet, frame) ? receiver.accept(frame.frame, now) : Error::Size;
if (error == Error::Stale) continue;
if (error != Error::None) { colorError_ = ERROR_INVALID_DATA; break; }
```

## M5 — Rejected depth header floods the log and reconnects (`MSOverlayFeed.cpp:92-110`)

```cpp
98: openFailures = 0;
...
105: const bool decoded = decode_depth(packet, header);
106: if (!decoded || header.process != process_) {
107:    depthError_ = ERROR_INVALID_DATA;
108:    if (openFailures++ < 3 && log_) { ... }
110:    break;
111: }
```

`openFailures` is reset on every successful open, so the three-message cap is
three per connection, not three per session. A producer whose header this build
rejects (version skew, a bad `colorReserved` word, a stale publisher on the same
pid) produces: open → read → reject → log ×3 → close → open. Each read is
served immediately by a live server, so the loop is limited only by the pipe
round trip; the log gets three lines per iteration, which is the opposite of
the intent stated at 82-85 ("walks past window after window").

Fix: drop the reset at line 98 (or reset it only when a frame is accepted), so
the cap is session-wide, and add a wait before the retry.

```cpp
if (!decoded || header.process != process_) {
   depthError_ = ERROR_INVALID_DATA;
   if (openFailures++ < 3 && log_) { ... }
   WaitForSingleObject(stopped_.get(), 200);
   break;
}
```

## M6 — Feed lifecycle (`MSOverlayFeed.cpp:10-46`, `394-416`)

```cpp
10: bool OverlayFeed::start(FILE *log)
11: {
12:    log_ = log;
13:    stopped_.reset(CreateEventW(nullptr, TRUE, FALSE, nullptr));
...
39: void OverlayFeed::stop()
...
45:    stopped_.reset();
```

Two defects in the class contract:

1. `start()` does not call `stop()` first. Calling it twice replaces
   `stopped_` while a worker may be blocked in `WaitForSingleObject` on the old
   handle; closing that handle under the wait is a race on a recycled handle.
   The overlay constructs the feed once, so this is latent, not live.
2. `stop()` does not clear `color_`, `colorConnected_`, `depth_`, `pixels_`,
   or `depthAvailable_`. After a stop/start, `depth()` returns the previous
   session's take (`depthAvailable_` true, reason `SharedDepth` has no age
   field to check) before the first worker frame. `color()` is protected by
   its own freshness check, depth is not.

Fix: `start()` begins with `stop()`, and `stop()` clears both payloads under
their locks after the joins.

## M7 — Pipe lanes are not paired (`MSOverlayFeed.cpp:48-70`, `72-157`)

The colour pipe publishes colour, the depth pipe publishes depth. The overlay
consumes both in one pass (`MSWindowsOverlay.cpp:1114-1128`) with no index
comparison, so a colour frame from Present N and a depth frame from Present
N−1 or N+1 composite together. The bridge lane solved this by putting the
colour handle on the depth header (`MSOverlayFeed.cpp:130-149`), which is
exactly the pairing the pipe path lacks. This matters only in a build with
`PRISMSHADE_ALLOW_PIPE_PUBLISHER`; the bridge is the product path and has no
such split. Note it as the reason the bridge shape is the better one.

## M8 — Pipe server identity is unauthenticated (`MSOverlayFeed.cpp:51-53`, `58-61`; depth check `106`)

```cpp
51: Handle pipe(CreateFileW(color_pipe(process_).c_str(), GENERIC_READ, 0, nullptr,
52:    OPEN_EXISTING, FILE_FLAG_OVERLAPPED, nullptr));
```

`\\.\pipe\PrismShadeColor-<pid>` and `PrismShadeDepth-<pid>` are predictable.
Any local process can create the name first; the client's publisher then fails
its own `FILE_FLAG_FIRST_PIPE_INSTANCE` create and the overlay is fed by the
squatter. The depth lane at least checks `header.process == process_`, which a
squatter can forge; the colour lane has no process field to check at all. The
bridge handoff (`%TEMP%\prismshade-bridge-<pid>.txt`) has the same property,
already recorded as audit 03 H5. The exposure is drawing attacker-chosen
colour/depth in the overlay (and forcing a large upload), not code execution —
but the server side should still be checked.

Fix, after the open:

```cpp
ULONG server = 0;
if (!GetNamedPipeServerProcessId(pipe.get(), &server) || server != process_) { /* close, retry */ }
```

That does not stop a same-pid impostor before the real client exists, but it
does stop the common case of a stale server from a previous session on a
reused pid.

---

## Low

- **L1 — frames released without `Close()`.** `MSWindowCapture.cpp:482`
  (`next_frame` start), `:451` (`stop`), `:343-347` (destructor) all call
  `state.frame.Reset()`. The drop path at `:493` correctly calls
  `close(state.frame.Get())`. WGC's documented contract is that a taken frame
  must be closed to return its buffer; COM release usually does it, but the
  file's own pattern is `IClosable`, and a stretch of zero-content frames
  (`contentValid` false, `:513-514`) can hold one buffer indefinitely. One
  helper, used everywhere.

- **L2 — dead/ignored failure surface.** `bridgeFresh_`
  (`MSOverlayFeed.h:48`) is written at two places and read nowhere. The bridge
  worker's catch blocks (`MSOverlayFeed.cpp:28-29`) log but never set
  `failure_`, unlike colour/depth; if the bridge thread dies the overlay runs
  with no depth and no failure code. Delete the field or use it; set
  `failure_` in the bridge catch too.

- **L3 — bridge polling cost.** The GPU path (`:318-353`) re-reads the temp
  file, calls `OpenProcess`, drains the pass ring, reads the handoff and closes
  the process every 16 ms. That is ~60 process opens a second on a worker (the
  ring read itself is correctly skipped when the flag file is absent,
  `:202-203`). Cache the base and a process handle, reopen on failure.

- **L4 — `drain_pass_ring` state.** `static FILE *file`, `last`,
  `lastCheck`, `notedEmpty`, `entries` (`:169-174`) are function-local statics
  in a namespace; two feeds would share them, and the `FILE*` is never closed
  on worker exit (`:198-200` closes it only when the flag disappears). Move the
  state into the worker and close in a scope guard.

- **L5 — reanchor state survives stops.** `pendingRegion`/`pendingSince`
  (`MSWindowsOverlay.cpp:1054-1055`) are statics that are not cleared when
  `capture.stop()` runs for a target change (`:1023-1024`) or a colour pause
  (`:962-967`). `haveActiveRegion` is reset on the pause and on the two
  reanchor paths but **not** on `targetChanged`, so the first frame from a new
  window is compared against the old window's `activeRegion` and can trigger an
  unneeded second restart after 300 ms. Reset `haveActiveRegion = false;
  pendingSince = 0;` in every branch that calls `capture.stop()`.

- **L6 — `EnumOutputs` loop.** `MSDesktopCapture.cpp:82-91` breaks only on
  `DXGI_ERROR_NOT_FOUND`; any other persistent failure keeps incrementing the
  index. Real adapters return `NOT_FOUND` past the end, but a faulty driver
  should cost 16 probes, not a hang. Bound the loop and break on any failed
  call.

- **L7 — bridge fields trusted past the pipe gate.** `depth_payload_bytes`
  refuses dimensions above 4096 (`MSDepthPacket.cpp:39-46`); the bridge's GPU
  path casts `gpu[1]/gpu[2]` from `uint64_t` to `uint32_t` with no bound
  (`MSOverlayFeed.cpp:329-330`) and `adopt_shared_depth` only checks non-zero
  before opening. The real texture descriptor governs the open, so this is a
  logging/validation asymmetry, not an overflow. The thumbnail pair is also
  read as header-then-grid with no seqlock (`:354-363` vs the stub's
  grid-then-header at `MSDepthStub.cpp:3545-3563`), so one frame can pair a new
  sample counter with an old grid; the 2 Hz overwrite bounds it. Add the 4096
  gate to the bridge path for symmetry, and accept the torn pair as a known
  limit or add the seqlock the bridge frame record already uses.

- **L8 — byte take copied every frame.** `depth()` returns a copy of
  `pixels_` for every `DepthBytes` frame (`MSOverlayFeed.cpp:409-411`), and
  the overlay re-uploads it every pass (`MSWindowsOverlay.cpp:1175-1176`).
  A 640×360 take is ~0.9 MB per frame at display rate (~55 MB/s each way) for
  a surface that changes slowly; the pipe header's `frame` is available to
  gate it. The 4096² cap allows a 64 MB take, so a malicious/hostile producer
  can force ~3.8 GB/s of copying. Both are bounded, both are waste; return a
  generation/frame number from `depth()` and upload only when it changes.

- **L9 — hard-declared WGC IIDs.** `kFrameArrivedHandlerIid`
  (`MSWindowCapture.cpp:184`) and the `CaptureSessionUpdateInterval` IID
  (`:177`) are literal constants rather than `__uuidof`, on both compilers, and
  neither has a compile-time check. The frame event is an optimisation only —
  `next_frame` drains the pool on the pacing timer regardless, so a wrong
  delegate IID degrades pacing, not capture. Worth a one-line runtime log when
  `add_FrameArrived` fails (`:415` currently stores the bool but logs nothing),
  so a wrong IID is visible instead of silent.

---

## What is right, briefly

- **Pool shape.** Three buffers, free-threaded creation, `B8G8R8A8_UNORM`,
  one frame held and the rest drained oldest-first so a frame that waited never
  reaches the screen late (`MSWindowCapture.cpp:478-496`). That is the correct
  WGC pattern for an overlay.
- **Teardown order.** Session close → handler removal → pool close
  (`:448-457`). Stopping the producer before removing the callback is the
  order that cannot race a pending `Invoke`.
- **Event ownership.** The handler gets its own duplicated handle
  (`:410-411`) and implements `IAgileObject` (`:279-290`), so it is safe on the
  pool's threads and after the owner's handle closes. The event is also the
  loop's wake handle (`MSWindowsOverlay.cpp:1452`), with the pace timer as the
  fallback when registration failed.
- **Resize handling.** `Recreate` is driven by the frame's content size, not
  the item size (`:518-525`), which is the only way a window resize converges.
- **Border contract.** `IsBorderRequired` is refused before `StartCapture`,
  and `set_borderless_required` turns that into `kCaptureRefused` so the policy
  can move to the desktop path before a border is ever drawn (`:428-437`).
- **Desktop restriction.** The duplication is only opened on the renderer's
  own adapter, with `DuplicateOutput1` requesting one 8-bit format and an
  upright-rotation refusal (`MSDesktopCapture.cpp:82-116`). That removes the
  cross-adapter and rotated-output failure classes at the only place they can
  be detected cheaply.
- **Affinity verification.** After setting the exclusion the code reads it
  back (`:199-201`); a driver that ignores the request fails the start instead
  of shading its own output.
- **Frame release.** Every path that acquires a desktop frame releases it,
  including the `imageUpdated == false` path (`:282-285`); the pointer-only
  update is correctly not treated as an image (`:280-283`).
- **Dedup.** Depth frames are gated on both `frame` monotonicity and
  `capturedMilliseconds` age, with a 30 s window for a byte take and 1 s for a
  live candidate (`MSOverlayFeed.cpp:115-122`). Colour reuses the same
  `Receiver` the rest of the tree uses, so the validation rules are shared.
- **Bridge handoff.** The stand-down is keyed on the pipe's own last accepted
  frame (`:274-277`), which is the fix for the "available forever" latch
  described at 269-273; the stale-`depth_` trap that motivated it is genuinely
  gone.
- **Locks.** Every mutable field in `OverlayFeed` is either under its mutex or
  an atomic, and both readers copy out under the lock (`:394-416`). The only
  cross-thread writes not under a lock are the atomics and the write-once
  `log_`. No data race found in the feed.
- **Pipe primitive.** `pipe_transfer` handles overlapped completions, stop
  events, partial reads and cancellation with the correct
  `GetOverlappedResult(..., TRUE)` wait after `CancelIoEx`
  (`transport/MSWindowsPipe.cpp:7-58`). Feeding `packet.size()` and the exact
  payload length means a short write cannot publish a half frame.
- **Policy.** `MSCapturePolicy` is pure, unit-tested, and its attempt order
  (borderless window → desktop → bordered window, with one sticky border
  refusal) is the right shape for the three Windows generations it serves.

## Not checked

- No build, no run, no live capture session, no GPU. Every claim is
  code-derived.
- The WGC IIDs in the MinGW branch (L9) were not resolved against the Windows
  metadata; the degradation path is what makes them low risk.
- The claim that `WDA_EXCLUDEFROMCAPTURE` on the overlay is what prevents WGC
  occlusion throttling is the code's own comment
  (`MSWindowsOverlay.cpp:706-708`), not a measured result. M1 stands either
  way: `stop()` removes a process-level setting it did not create.
- Reanchor timings (300 ms, 1500 ms) are taken from the loop, not from a
  recorded log. H2's monitor/adapter transition was reasoned from
  `open_duplication`, not reproduced.
- No test covers `MSOverlayFeed`, `MSWindowCapture`, `MSDesktopCapture`, or
  `MSOverlayCapture`; `MSCapturePolicyTests` covers only the pure policy. The
  three findings that most want a test are H1 (retry clock), M3 (failed start
  state), and M6 (restart state).


---

## 14-recorder

# Audit 14 — Media Foundation recorder, take format, offline renderer

Read-only audit. Nothing was edited, built, or run against Media Foundation.

## Scope

| Item | Path | Lines |
|---|---|---|
| Recorder | `windows/overlay/MSRecorder.cpp` / `.h` | 307 / 66 |
| Sidecar format | `windows/transport/MSRecording.cpp` / `.h` | 71 / 37 |
| Depth codec | `windows/transport/MSDepthCodec.cpp` / `.h` | 262 / 44 |
| Offline renderer | `windows/render/MSRendererMain.cpp` | 473 |
| Resampler | `windows/render/MSColorScale.cpp` / `.h` | 164 / — |
| Frame readback | `windows/overlay/MSOverlayRender.cpp:354-404` | — |
| Live call site | `windows/overlay/MSWindowsOverlay.cpp:51-56`, `578-630`, `1373-1387` | — |
| Render call site | `windows/render/MSRendererMain.cpp:383-470` | — |
| Build wiring | `windows/CMakeLists.txt:178-194`, `226-241` | — |

Method: full read of every file above, plus greps for `Recorder`, `submit_at`, `captureFps`,
`recording::`, `depthcodec::`, `recordColor_`, and for any test that touches them.
Not done: no image was built, no take was recorded, no `.mp4` was inspected with a container
probe. Every claim about encoder behaviour is read from the API contract in the code, not observed.

**Test coverage: none.** `grep` for `Recorder`, `recording::`, `depthcodec::` across
`windows/tests/*` returns zero hits. The recorder, the sidecar writer/reader and the depth codec
have no unit test, no round-trip test, and no fixture take. Every finding below sits in code that
nothing checks.

---

## Ranked summary

| # | Sev | Finding |
|---|---|---|
| R1 | High | A frame-size mismatch silently produces a take with an empty `color.mp4` still labelled `h264` |
| R2 | High | `ptsMicroseconds` is written in 100 ns units — the sidecar timestamps are 10× the format |
| R3 | High | The live path captures at 30 fps but can build a 60/120 fps timeline; the take plays at half or quarter speed |
| R4 | High | `read_frame` caches staging textures by first size; a resize or `preview()` mid-take reads out of bounds |
| R5 | High | Colour is copied raw, so an RGBA source is encoded as RGB32 — red and blue swapped |
| R6 | Med | A failed video open leaves a truncated `color.mp4` on disk, which makes the take unrenderable |
| R7 | Med | The renderer pairs depth by position, not by `record.index`, so one dropped sidecar frame shifts every later frame |
| R8 | Med | Every `WriteSample` and `Finalize` HRESULT is discarded; a full disk reports success |
| R9 | Med | `videoState_` is decided once at start and never demoted, so it cannot report a dead take |
| R10 | Med | `expand_depth` then `median4` is not the identity the comment claims when the render changes size |
| R11 | Med | 12 Mbit/s and no profile/pixel-format limits: 1080p120 is starved and >4096-wide is accepted then refused |
| R12 | Med | `MFStartup` is called per `Video` and never balanced by `MFShutdown` |
| R13 | Low | `fps` rounding goes **up** (90 → 120), which changes playback length rather than frame size |
| R14 | Low | `start()` returns false while already active with no `problem` set |
| R15 | Low | `median4` is not a median and carries two dead variables |
| R16 | Low | The sidecar is only flushed at `stop`; a crash loses the buffered tail |
| R17 | Low | `frames_` counts frames that were neither encoded nor written |
| R18 | Low | Depth dims are `colour/2` with no evenness or minimum contract |
| R19 | Low | `bytes_` is depth bytes only but is logged as the take's byte count |

---

## 1. Media Foundation setup

### 1.1 What is correct

- `MFSTARTUP_NOSOCKET` (`MSRecorder.cpp:80`) — the right flag for a writer that opens no network
  source. The default startup drags in the socket stack for no reason.
- `MF_SINK_WRITER_DISABLE_THROTTLING` (`:92`) is set before `MFCreateSinkWriterFromURL`, which is
  the only order that works; attributes are read at creation.
- Attributes object is released on both branches (`:94`) and the early-return paths release
  nothing that was not created. The `Video` destructor calls `close()` (`:71`), and `close()`
  releases the writer (`:172`), so the COM surface has no leak on the normal path.
- `MFCreateSinkWriterFromURL` with a `.mp4` path picks the MPEG-4 file sink by extension; no
  container type attribute needed.

### R12 — `MFStartup` is unbalanced (Medium)

`MSRecorder.cpp:80`, `MSRendererMain.cpp:177`, `MSRendererMain.cpp:469`

`Video::open` calls `MFStartup` every time a recorder starts. There is no `MFShutdown` anywhere in
`MSRecorder.cpp`. Three consequences:

- The overlay starts a take, stops it, starts another: the MF refcount climbs by one per take and
  never comes down. Long sessions leak the platform for the life of the process.
- The renderer calls `MFStartup` in `Decoder::open` (`:177`) and again inside `Recorder::start`
  (`:384` → `MSRecorder.cpp:80`), then calls `MFShutdown` **once** (`:469`). Refcount ends at 1.
- The early-return paths in `MSRendererMain.cpp` (`:463`, and the `status < 0` branch) return
  without calling `MFShutdown` at all.

`MFStartup` is idempotent and cheap per call, so this is a leak, not a failure. But the process
that owns the platform should be the one that opens and closes it once, not each object.

Fix shape: `MFStartup`/`MFShutdown` around the lifetime of the role (overlay main, renderer main),
not inside `Video`. If it stays inside `Video`, add the matching `MFShutdown` in `close()` after
`Finalize`, and stop calling `MFStartup` in `Decoder`.

### 1.2 Startup ordering in the renderer

`Decoder::open` runs before `Recorder::start` (`MSRendererMain.cpp:355`, `:384`). That is the right
order — the decoder tells you the source size before a sink writer is pinned to a target size —
and the comment at `:175-176` says so. `CoInitializeEx(COINIT_APARTMENTTHREADED)` at `:350`
precedes both. No MTA/STA conflict: `IMFSinkWriter` is agile, and the renderer touches no window.

One wrinkle: `comOwned` is `SUCCEEDED(com)`, so `RPC_E_CHANGED_MODE` (already initialised as MTA)
is treated as "not owned" and correctly not uninitialised. Good.

---

## 2. Format negotiation

### 2.1 Output type

`MSRecorder.cpp:100-117`

| Attribute | Value | Note |
|---|---|---|
| `MF_MT_MAJOR_TYPE` | `Video` | correct |
| `MF_MT_SUBTYPE` | `MFVideoFormat_H264` | correct |
| `MF_MT_AVG_BITRATE` | 12,000,000 | see R11 |
| `MF_MT_INTERLACE_MODE` | `Progressive` | correct |
| `MF_MT_FRAME_SIZE` | width × height | correct |
| `MF_MT_FRAME_RATE` | fps / 1 | correct |
| `MF_MT_PIXEL_ASPECT_RATIO` | 1 / 1 | correct |

Missing: `MF_MT_MPEG2_PROFILE`, `MF_MT_VIDEO_PRIMARIES`, `MF_MT_TRANSFER_FUNCTION`,
`MF_MT_YUV_MATRIX`, `MF_MT_VIDEO_NOMINAL_RANGE`. The MPEG-4 sink defaults to Baseline/Main with
BT.709 limited range, which is right for an SDR capture and wrong the moment a source is
wide-gamut or HDR. Not a bug today; it is the reason a take can look washed out without anything
in the log saying why.

### R11 — bitrate and size caps are not tied to the format's limits (Medium)

`MSRecorder.cpp:31`, `:107`

`kVideoBitrate` is a flat 12 Mbit/s for every size and rate. At 640×360@30 it is roughly 20×
more than needed; at 1920×1080@120 it is about 2 bits per pixel-pair and will band on any motion;
at 4K it is unusable. The bitrate should be derived from `width * height * fps` with a floor and
a ceiling (0.06–0.12 bits/pixel is the usual H.264 range).

More serious: `MSRendererMain.cpp:369` accepts a target up to **7680×4320**, and
`MSOverlayRender.cpp:191` accepts a swapchain up to 16384. The Windows H.264 MFT (and the
MPEG-4 sink's H.264 encoder) tops out at 4096×2304 for the common hardware and 4096×4096 for the
software encoder. A render at 8K wide therefore fails in `AddStream` or `SetInputMediaType`, lands
in the `video unavailable` branch (R9), and produces a depth-only take the user asked to have
video. The renderer should cap its target at what the encoder will take, and say so, rather than
accept the size and fail downstream with "the encoder refused this frame size".

### 2.2 Input type

`MSRecorder.cpp:119-136`

`MFVideoFormat_RGB32` with `MF_MT_DEFAULT_STRIDE = width * 4` and progressive, matching frame size
and rate. That is the correct way to hand CPU BGRA rows to the sink writer: RGB32 in MF is BGRX
byte order in memory with a positive stride meaning top-down, which is exactly what
`OverlayRender::read_frame` produces.

**R5 — the bytes are not necessarily BGRA (High).**

`MSOverlayRender.cpp:354-391` copies `color_` to a staging texture and then memcpy's rows
unchanged. `color_` is created with `source.Format` (`MSOverlayRender.cpp:314-328`) or
`color_format(frame.colorFormat)` (`:269`), and `color_format` maps `TextureFormat::Rgba8` to
`DXGI_FORMAT_R8G8B8A8_UNORM` (`:14`). An RGBA8 source therefore reaches the encoder as
R,G,B,A bytes labelled RGB32, which interprets byte 0 as blue. Red and blue come out swapped.

The code already knows this distinction: `read_color` checks `descriptor.Format ==
DXGI_FORMAT_R8G8B8A8_UNORM` and swaps (`MSOverlayRender.cpp:422-426`). `read_frame` does not, and
neither does `Recorder`. The two paths disagree about the same texture.

Which format arrives depends on the producer: the swap-chain / shared-texture path uses the game's
own format, and an RGBA8 game (or the `preview()` path at `MSOverlayRender.cpp:576`, which is
explicitly `R8G8B8A8_UNORM`) takes this branch. Fix at the boundary: have `read_frame` normalise to
BGRA (one branch on the desc format, same as `read_color`), or have `Recorder` accept a
`bool rgbaOrder` and swap during the copy into the media buffer.

### 2.3 Stride

`MF_MT_DEFAULT_STRIDE = width * 4` is a positive stride. `Recorder::write` memcpy's exactly
`width * height * 4` bytes from a tightly packed source (`:148-153`), so stride and layout agree
as long as the caller is tight. `read_frame` writes tight rows (`MSOverlayRender.cpp:387-391`),
and the renderer writes tight rows (`MSRendererMain.cpp:270-274`). Consistent today.

A negative-stride source would be silently wrong — MF would read the rows bottom-up from a
top-down buffer. The renderer's decoder *does* handle negative stride explicitly (`:271`), so the
knowledge exists in the tree; `Recorder::write` has no equivalent guard and no assertion that the
caller is tight. One line in `Recorder::submit` refusing a source it cannot prove is tight would
be cheaper than a take that plays upside down.

---

## 3. fps and capture rate

### R3 — the timeline rate and the capture rate are set independently (High)

`MSWindowsOverlay.cpp:598-608`, `MSWindowsOverlay.cpp:1377`, `MSRecorder.cpp:190`

Two rates exist and nothing reconciles them.

The timeline rate comes from `PRISMSHADE_RECORD_FPS` (the controller's `captureFps` setting,
`MSWindowsController.cpp:644`): 30 by default, 60 for `>= 45`, 120 for `>= 90`
(`MSWindowsOverlay.cpp:602-606`). That value is passed to `Recorder::start` and becomes
`MF_MT_FRAME_RATE` (`MSRecorder.cpp:110`), `frameDuration` (`:79`), and the sample duration on
every sample (`:161`).

The capture rate is a hard 30: `GetTickCount64() - lastRecordedAt >= 33` (`MSWindowsOverlay.cpp:1377`),
with the comment at `:1374-1376` stating plainly "the video is 30 fps".

So with `captureFps = 60`, the encoder is told 60 fps and receives 30 frames per second of wall
time. Every sample is stamped 16.67 ms apart while arriving 33.3 ms apart. Playback runs at half
speed; the audio-free take is twice as long as the session. At `captureFps = 120` it is quarter
speed. This is not a subtle drift — it is a factor, and it is silent: `videoState_` says `h264`,
`take.json` says 120, the file plays in slow motion.

Second problem: `>= 33` with a 60 Hz or 144 Hz draw loop is a *quantised* cadence. At 144 Hz the
intervals land at 33, 34, 33, 34 ms, giving 29.4 fps average, so even a 30 fps take is ~2% long
and its frame times beat against the sample duration. At 60 Hz the 33 ms gate lets through every
second draw exactly, which is the good case.

Fix shape: one rate. Either drive the recorder from a frame counter (`frameIndex * 10'000'000 /
fps` as the pts, as the renderer already does at `MSRendererMain.cpp:434`) and drop the wall-clock
gate, or keep the 30 fps capture and force the timeline to 30 regardless of the setting. The
first is the honest one: the overlay already knows how many frames it presented
(`counters.presented_frames`), and frame generation makes the presented count 2× the captured
count, so the counter to use is the capture counter, not the present counter.

### R13 — rate rounding goes up (Low)

`MSRecorder.cpp:190`

```cpp
fps_ = fps >= 90 ? 120u : fps >= 45 ? 60u : kDefaultFps;
```

`90` rounds to `120`, but the capture path can only produce what it produces. Rounding a request
*up* is the one direction that manufactures a speed error; rounding down to 60 would at worst
duplicate a frame, which a player hides. Both call sites (`MSWindowsOverlay.cpp:604`,
`MSRendererMain.cpp:381`) independently apply the same 90/45 threshold before calling, so the
mapping is duplicated in three places — the controller setting, the overlay, the recorder. Collapse
it to one function and round down.

### 3.1 What is right

- The renderer's frame clock (`MSRendererMain.cpp:432-434`) is the correct pattern: `frames *
  10'000'000 / fps`, monotonic, one frame duration apart, independent of how fast the loop runs.
  The comment explains exactly why ("the encoder needs one frame's time to follow the last"). This
  is what the live path should do.
- `submit_at` exists at all (`MSRecorder.h:36-40`) is the right split: the live path can read the
  wall clock, the offline path can own its clock.
- `fps` is clamped to 10–240 in the renderer (`MSRendererMain.cpp:381`), so a hand-edited
  `take.json` cannot produce a zero or absurd timeline.

### 3.2 Sample timing edge cases the recorder does not check

`Recorder::write` (`MSRecorder.cpp:145-166`) passes the caller's timestamp straight to
`SetSampleTime` with no monotonicity check. The MF sink writer's contract is that sample times are
non-decreasing; a duplicate or backwards timestamp is dropped or the writer fails. Sources of a
backwards stamp:

- `now_microseconds()` reads QPC, which is monotonic, so the live path cannot go backwards
  (`:33-43`). Safe.
- `submit_at` with a caller-supplied pts has no guard at all. The renderer is monotonic by
  construction (`:434`). Safe today, unsafe the moment a second caller appears.
- Two `submit` calls inside one microsecond give the same time. `now_microseconds` is QPC-derived
  so that is possible only on a coarse counter.

One `if (time <= lastTime) time = lastTime + 1;` in `write` would make the recorder correct for
any caller. It is not there.

---

## 4. Depth sidecar

### 4.1 Format

`MSRecording.cpp:24-56` — `"PSCAPT01"`, version 1, four u32 dimensions, then per frame `u32 index`,
`i64 pts`, `u32 size`, `size` bytes of codec output. Little-endian host order. `kSizeLimit` is
64 MB and `write_frame` refuses anything larger rather than writing a length the reader cannot
trust (`:53`). `read_frame` returns `0` at clean EOF, `-1` for a short record (`:61-68`) — the
right distinction, and the comment at `MSRecording.h:33-35` names the case it is for (a recording
the machine was closed on).

This is a good format. Bounded, versioned, trivially parseable, no pointer arithmetic on untrusted
input beyond the fixed-size reads.

**R2 — `ptsMicroseconds` is not microseconds (High).**

`MSRecording.h:22` declares `std::int64_t ptsMicroseconds`. `MSRecorder.cpp:243-246` computes:

```cpp
const std::int64_t elapsed = (now_microseconds() - startedMicroseconds_) * 10;
```

and `submit_at` stores `elapsed` straight into the field (`:282`). The `* 10` converts
microseconds to Media Foundation's 100-nanosecond units and the comment at `:243-245` is explicit
that it does so — then the value is written to a field named `_Microseconds`.

Consequences:

- A reader that trusts the name (any future tool, any macOS-side consumer) sees a take running 10×
  long. The macOS format this is supposed to mirror writes real microseconds
  (`MSRecording.h:8-10` states the intent), so the two platforms' sidecars do not agree, which is
  exactly the compatibility the comment claims.
- The renderer inherits the same unit when it re-writes (`MSRendererMain.cpp:434` → `submit_at`),
  so a re-render of a re-render stays self-consistent and the error never shows up in the
  renderer's own round trip. It only shows up at the boundary, which is where nobody is looking.

Fix shape: divide by 10 before `write_frame` and keep the sidecar in microseconds as declared. The
format is versioned, so a `version 2` reader can accept both. Doing nothing leaves a field that
lies, which is the worse option.

### R7 — depth is paired by position, not by index (Medium)

`MSRendererMain.cpp:416-430`

```cpp
const int depthRead = recording::read_frame(depthFile, record, encoded);
if (depthRead == 1 && !encoded.empty()) { ... }
```

`record.index` is read and then never compared to `frames`. The comment at `:413-415` says
"matching by index is what keeps them lined up" — the code matches by nothing.

The recorder guarantees dense indices (it increments `frames_` on every submit, `MSRecorder.cpp:289`,
and writes `record.index = frames_` before the increment, `:281`), so a well-formed take is
aligned. But the format explicitly tolerates a short tail (`MSRecording.h:33-35`) and the recorder
can skip a `write_frame` when `encode` returns 0 (`:279`). If a frame is ever missing in the
middle, every subsequent frame's depth is attached to the wrong colour frame and the render is
silently wrong — depth lagging by one looks like a plausible render, not like a corrupt file.

Fix shape: `if (record.index != frames) skip depth for this frame` (or log and stop). One line,
turns a silent misalignment into a visible gap.

### R10 — the depth round trip is not the identity it claims (Medium)

`MSRendererMain.cpp:294-309`

The comment claims: "The writer takes the median of each 2×2 block, so a nearest double is an
exact round trip: the render's depth matches the take's."

That holds only when `targetWidth/Height == sourceWidth/Height`. `expand_depth` nearest-samples
the half-res sidecar up to the target size, then `Recorder::submit_at` reduces it by `median4` over
2×2 blocks (`MSRecorder.cpp:262-274`). When the target is not 2× the sidecar, the nearest-sample
indices (`y * sourceHeight / height`) and the reduce indices (`y * 2`) do not correspond, so the
output depth is a nearest-neighbour resample of a nearest-neighbour resample — blocky, shifted by
up to a pixel, and quantised again by the codec's 5-bit mantissa drop.

A render that changes height (the renderer's whole purpose, `--height`) therefore degrades depth
in a way no stage reports. The right shape is to decode the sidecar at its own size and let the
writer take it at full depth resolution directly — `Recorder` already reduces from whatever it is
handed, so passing the half-res depth with matching `depthWidth`/`depthHeight` is enough. The
expand step exists only to satisfy the writer's assumption that depth is frame-sized, and that
assumption is not enforced.

### R18 — depth dimensions have no contract (Low)

`MSRecorder.cpp:198-199`

```cpp
depthWidth_  = std::max(1u, colourWidth  / 2);
depthHeight_ = std::max(1u, colourHeight / 2);
```

- No evenness requirement, so an odd `colourWidth` gives a sidecar whose width is not the source's
  half. Harmless to the codec, awkward for anyone re-deriving it.
- The header says depth is `colourWidth/2` but `submit_at` only writes a frame when the caller's
  depth is at least 2×2 (`:260`). A 1-pixel-sidecar take has a header claiming a depth size and a
  body with zero frames — a valid file describing a take that does not exist. The renderer then
  reads header depth dims and decodes nothing (`MSRendererMain.cpp:424`), writing a video with no
  depth and no warning.
- `depthWidth_`/`depthHeight_` come from `start`, while `submit_at` indexes the *caller's* buffer
  with the caller's `depthWidth`/`depthHeight` and clamps with `min` (`:263-267`). A caller whose
  depth is larger than the sidecar gets the top-left quadrant silently; a caller whose depth is
  smaller gets edge-replicated rows. Neither is reported.

Fix shape: require `colourWidth`/`colourHeight` even and `>= 2` at `start`, and require the
caller's depth dims to equal the colour dims exactly (the overlay and renderer both pass exactly
that). Refuse the mismatch at the boundary instead of clamping it.

### R16 — the sidecar is only flushed at stop (Low)

`MSRecorder.cpp:283`, `:301`

`write_frame` uses buffered `fwrite` and nothing flushes until `stop` calls `fflush` + `fclose`.
A take is typically minutes; `_IOFBF` on a 4 KB buffer means roughly the last 4 KB of depth —
one to a few frames — is lost on a hard kill. That is acceptable for the last instant of a crash,
but the header comment on the reader advertises "a recording the machine was closed on ends
exactly there" as a supported case, and the format handles it. A periodic flush (every N frames,
or on a timer) would make the promise cover seconds instead of one frame.

There is also no `_commit`, so even after `fclose` the file is in the OS cache. That is fine for a
crash of the recording process and wrong for a power loss. One `fflush` in `stop` is already there;
`FlushFileBuffers` is the stronger one if the file ever matters enough.

### 4.2 Codec

`MSDepthCodec.cpp` — 5-bit mantissa drop, median-edge predictor, zigzag to four byte planes, each
LZNT1-packed or stored, LZNT1 out of `ntdll` so nothing ships.

Correct as read: the predictor is symmetric between encode (`:169-179`) and decode (`:249-256`),
the plane split is symmetric, the header carries width/height/plane count and decode refuses a
mismatch (`:218`), and every read is bounds-checked against `size` before use (`:222`, `:226`,
`:238-239`). `bound()` (`:143-150`) is a real upper bound (5 bytes/pixel plus headers) and `encode`
refuses a buffer below it (`:156`).

Two notes:

- `encode` allocates `levels`, `planes[4]` (four push_back vectors), four packed vectors and an LZNT1
  workspace **per frame** (`:159-201`). At 960×540 that is ~2 MB of levels plus four 518 KB planes
  plus workspace, every frame, at 30 fps. Functional, but it is the largest cost in the record
  path after the GPU readback, and all of it is re-allocatable once. `Recorder` already keeps
  `reduced_` and `encoded_` as members for exactly this reason (`MSRecorder.h:61-62`) and the codec
  does not follow the pattern.
- `pack()` re-queries `RtlGetCompressionWorkSpaceSize` and allocates the workspace on every plane of
  every frame (`:115-118`) — 4 calls/frame at 30 fps for a value that never changes.

### R15 — `median4` is not a median (Low)

`MSRecorder.cpp:47-56`

For four values `a,b,c,d` sorted, a true median (the usual lower-middle or the mean of the two
middle values) is what the comment describes. The implementation computes:

```cpp
low  = min(all); high = max(all);
mid1 = max(min(a,b), min(c,d));   // lower middle
mid2 = min(max(a,b), max(c,d));   // upper middle
return max(mid1, mid2);           // upper middle
```

That is the 3rd-smallest value, not the 2nd or the mean. For a smooth 2×2 block all four are nearly
equal so it does not matter; at an edge it biases the result toward the brighter/deeper side. It is
defensible as "upper median", but the name and comment claim something else, and `low` and `high`
are computed then explicitly discarded (`:53-54`).

Pick one: rename to `upper_median4` and delete the two dead locals, or return `(mid1 + mid2) / 2`,
which is the version that actually suppresses an edge without favouring a side.

---

## 5. Error paths

### R1 — a frame-size mismatch silently empties the video (High)

`MSRecorder.cpp:256`

```cpp
if (video_ != nullptr && bgra != nullptr && width == video_->width && height == video_->height) {
   video_->write(bgra, elapsed);
}
```

No `else`. The frame is silently dropped.

The sizes are set independently at `start` and at capture:

- `Recorder::start` is given `recordWidth/recordHeight` from `GetClientRect` at the moment the take
  starts (`MSWindowsOverlay.cpp:593-597`).
- `read_frame` returns `colour.Width/Height` from the live `color_` texture
  (`MSOverlayRender.cpp:384-386`), which is the *source* size — the game's shared texture, or the
  swap-chain size after `import_capture`.

Those are equal in the good case and differ in several ordinary ones: a window resized after the
take starts (the client rect changes, the recorder keeps the old size); a game running at a render
resolution different from the window (`upscaling`, `MSOverlayRender.h:19-22` explicitly supports
`renderHeight > window`); a DPI change; a `ColorFrame` whose dimensions are not the client rect.

The result on every one of those: `WriteSample` is never called, the sink writer is created,
`BeginWriting` is called, `Finalize` produces a well-formed MP4 with **zero samples**, and
`videoState_` stays `"h264"` (`MSRecorder.cpp:229`). The take folder holds a valid-looking
`color.mp4` that plays for 0 seconds, a `take.json` claiming `"video": "h264"`-adjacent facts, and
a `depth.bin` with real content.

Worse, at `MSRendererMain.cpp:332` the renderer only checks `is_regular_file(color.mp4)`. An
empty-but-valid MP4 passes that gate and fails in `MFCreateSourceReaderFromURL` with a raw HRESULT
string, which is a confusing place to learn the video is empty.

Fix shape: two lines. In `submit_at`, count mismatched frames in a member (`droppedFrames_`) and
expose it; in `start`, refuse when the first submitted frame does not match instead of assuming.
And in `stop`, if `framesWritten == 0` while `frames_ > 0`, set `videoState_` to
`"empty: no frame matched WxH"` so the log and the renderer both see it.

### R6 — a failed open leaves a truncated MP4 behind (Medium)

`MSRecorder.cpp:95-140`, `MSWindowsOverlay.cpp:608-616`

`MFCreateSinkWriterFromURL` creates the file. Every failure after that — `AddStream` (`:112`),
`SetInputMediaType` (`:131`), `BeginWriting` (`:137`) — returns false, and `start` responds with
`video_.reset()` (`MSRecorder.cpp:227`). The `Video` destructor calls `close()`, which calls
`writer->Release()` without `Finalize` (correct — `started` is false) and leaves whatever the sink
created on disk.

The take folder then contains a `color.mp4` that is a few hundred bytes of MPEG-4 ftyp/moov
fragment with no media. It is *worse* than absent, because:

- `MSRendererMain.cpp:332` treats "regular file" as "has video" and proceeds to fail inside MF.
- A user sees a file, opens it, gets a player error, and reports the recorder as broken rather
  than the encoder as unavailable.

Fix shape: on the `video_->open` failure branch, `std::error_code`-checked
`std::filesystem::remove(folder_ / "color.mp4")`. The take is then honestly depth-only, the
renderer's `no colour video` message is accurate, and `videoState_` matches the folder.

### R8 — every writer HRESULT is discarded (Medium)

`MSRecorder.cpp:145-176`

- `MFCreateMemoryBuffer` failure → silent return (`:150`).
- `buffer->Lock` failure → the sample is still created with the un-set buffer (`:152-165`); the
  sample has a buffer whose current length is 0. The encoder gets an empty sample or fails it.
- `MFCreateSample` failure → buffer released, frame dropped, no record.
- `buffer->SetCurrentLength` is called inside the `Lock` success branch only (`:155`) — correct
  order, but a failure is not checked.
- `writer->WriteSample(stream, sample)` — the HRESULT is **not assigned to anything** (`:162`).
- `close()` calls `writer->Finalize()` with the HRESULT discarded (`:171`).

So a full disk, a drag-and-drop into a deleted folder, a codec that has stopped accepting samples,
or a `Finalize` that fails to write the moov atom all look exactly like success. The take is
finalised on a lie.

This is the highest-value fix in the file after R1: keep a `HRESULT lastError` and a
`std::uint64_t failedWrites` in `Video`, and have `Recorder::stop` set `videoState_` from them
(`"h264 (N writes failed)"`, `"h264 (finalise failed 0x…)"`). The overlay already logs
`videoState_` at start (`:615-616`); it should log the final state at stop, which it currently
does not — `MSWindowsOverlay.cpp:625-627` logs only frames and bytes.

### R9 — `videoState_` is written once and never revised (Medium)

`MSRecorder.cpp:226`, `:229`

`videoState_` is `"unavailable: <reason>"` or `"h264"` at `start` and is never touched again. It is
the only signal the overlay, the renderer and the page have about whether a take has video.

Every post-start failure (R1, R8) leaves it at `"h264"`. `MSRendererMain.cpp:454-456` writes it
into `render.json` as `"video"`, so the *contract* is a field that describes the outcome, and the
implementation describes only the intent. Neither the recorder nor the renderer has a way to say
"the take had video at the start and lost it" or "the take encoded 4000 frames out of 5000".

Fix shape: derive the final state in `stop()`, after `Finalize`, from counters: encoded frames
written vs frames submitted, plus the finalise HRESULT. One string, built once, in the one place
that knows all three numbers.

### R14 — `start` on an active recorder returns false with no reason (Low)

`MSRecorder.cpp:186`

```cpp
if (active_) return false;
```

`problem` is left as the caller passed it. `MSWindowsOverlay.cpp:618` then logs
`RECORD start failed reason=` and an uninitialised/empty string. The overlay guards with
`!recorder.active()` (`:580`) so it cannot reach this today, but the guard is at the call site and
the contract is at the object. Set `problem = "already recording"`.

### 5.1 Error paths that are right

- `start` is fail-closed on the folder (`:191-196`): `create_directories` with an `error_code`,
  refusal on failure, and the `problem` string names the folder rather than the errno.
- The depth file is opened **before** the video is attempted (`:202-219`), and a depth failure
  refuses the whole take. That is the correct priority: the sidecar is the re-processable half.
- A header write failure closes and nulls the file before returning (`:214-219`). No dangling
  `FILE*`.
- A video failure is not fatal to the take (`:223-230`) and the reason is preserved in
  `videoState_`. Right decision, badly executed downstream (R9).
- `stop` is idempotent (`:294`) and the destructor calls it (`:181`), so an early return anywhere
  in the caller's loop still closes the writer.
- The renderer's `Decoder::next` distinguishes `MF_SOURCE_READERF_ENDOFSTREAM` from a failed read
  (`:246-250`) and returns `-1` for a null sample with no end flag, which is the case that would
  otherwise loop forever. `status` is then checked after `stop` (`:460`), so a partial take is
  still finalised and *then* reported as failed. That ordering is right.

### 5.2 File finalisation

Normal path: `Recorder::stop` → `video_->close()` → `Finalize` → `Release`, then
`fflush`/`fclose` on the sidecar (`MSRecorder.cpp:296-304`). Correct order — the video is finalised
before the process can exit, and the sidecar is flushed last, which means a take whose MP4 is
complete always has a complete header.

Interrupted path: the overlay only calls `recorder.stop()` from the record-toggle message
(`MSWindowsOverlay.cpp:622-623`). If the loop exits for any other reason — `fatal = true` on a
failed draw (`:1371`) or a failed `showWindow` (`:1395`), `WM_CLOSE`, `WM_DESTROY` → quit — the
recorder is never stopped explicitly. It relies on the `static Recorder recorder` (`:51`)
destructor running at CRT exit. That does happen for a normal `return` from `WinMain`, so the MP4
is usually finalised. It does not happen if the process is killed, crashed (the crash handler runs
and the process goes down), or terminated by the host.

Two consequences:

1. The log has no `RECORD stop` line for those takes (`:624-629` is the only writer of it), so a
   support log shows a take that started and never ended even though the file may be fine on disk.
2. The recorder's `stop()` runs during static destruction, after the log `FILE*` and after
   ReShade/CRT teardown (`MSWindowsOverlay.cpp:654-665`), so anything it wanted to report has
   nowhere to go.

One explicit `if (recorder.active()) recorder.stop();` at loop exit, before the teardown block,
fixes both. It is one line and it is the difference between a finalised take with a log line and a
finalised take with no record.

---

## 6. Renderer (`MSRendererMain.cpp`)

### 6.1 Pipeline

`parse` → `is_directory` → `color.mp4` exists → `depth.bin` opens → `read_header` →
`CoInitializeEx` → `Decoder::open` → target size from `--height` (aspect preserved, width forced
even, `:364-367`) → `fps` from `--fps` or `take.json` (clamped `:381`) → `Recorder::start` →
loop: `decoder.next()` → resample → read depth → `submit_at` → `stop` → `render.json`.

Sound shape. Size clamping at `:369` (`>7680 || >4320` refused) is a real bound. `--height 0` is
rejected. Aspect is computed in `double` before the integer cast.

### 6.2 Findings carried from above

- R2 (pts units), R10 (depth identity claim), R11 (size cap vs encoder cap), R12 (MFShutdown),
  R3 (rate), R7 (depth pairing).

### 6.3 Renderer-specific

**The `status < 0` path leaks the platform.** `MSRendererMain.cpp:460-464` returns 3 after calling
`CoUninitialize` but **not** `MFShutdown`. The success path at `:469` calls it. So the one path
that runs when the video stops early is the one that leaves the platform started in a process that
is about to exit — harmless for a CLI, and a second inconsistency in the same four lines as R12.

**`render.json` is written before the failure is reported** (`:451-458` then `:460`). So a failed
render still leaves a report claiming its frame count, at a path the page will read. That is
arguably right (partial output documented), but the report has no field saying it failed. One
`"status": "incomplete"` would make it honest.

**`fopen_s` on `render.json` is not checked for `options.out` existing.** It does exist — `Recorder::start`
created it (`:192`) — so this is safe by ordering rather than by check. If `Recorder::start` ever
stopped creating the folder, the report silently disappears.

**`read_take_number`/`read_take_text` are string searches, not JSON.** `:128-162` finds the key
substring, then the next `:`, then the next `"..."` or digit run. A take file with the key inside a
value (`"preset": "fps"` before the real field) returns the wrong number, and a missing key
silently falls back. For a file this codebase writes itself, fine. For a hand-edited take — which
the comment at `:145-146` explicitly anticipates — it is a parser that can be fooled by its own
input. The fallbacks are all safe values (30 fps, empty preset), so the blast radius is a
wrong-rate render, not a crash.

**`--height abc` parses to 0** (`:77`) and then means "the take's own height" (`:364`). A typo
silently renders at source size instead of failing. `strtoul`'s `end` pointer is available and
unused on every option.

**`Decoder::next` on a mid-stream media type change** returns `1` with the *previous* frame still
in `decoder.frame` (`:251-254`). The loop then resamples and submits that stale frame with a fresh
pts. A take whose format changes mid-file (rare for H.264 in MP4, common for a concatenated file)
gets one duplicated frame instead of a gap. Comment acknowledges the copy "stays safe" — it is
safe, not correct.

### 6.4 Resampler (`MSColorScale.cpp`)

Two-pass separable, area-weighted when shrinking and bilinear when growing (`:21-64`), done in
float per plane so there is one rounding at the end (`:107-121`, `:152-161`). Growing adds an
unsharp pass at 0.6 (`:123-150`) with a `std::clamp` to 0–255 after. Weights are normalised per tap
list (`:42`) so a table cannot gain or lose energy.

Correct as read. Three notes:

- The tap tables are rebuilt for every frame (`axis` is called inside `resize`, `:114-115`), which
  is target×source work per frame for a table that never changes. At 1080p → 4K that is 8 M taps
  rebuilt 30 times a second.
- The per-plane `std::vector<float>` allocations (`:107`, `:118`) are also per frame.
- `sharpen` allocates a full plane copy per channel (`:127`), three more.

None of it is wrong; all of it is the kind of thing that turns a 40 s render into a 3 minute one.

---

## 7. Take layout and the two consumers

| File | Writer | Reader | Contract |
|---|---|---|---|
| `color.mp4` | `MSRecorder.cpp:93` | `MSRendererMain.cpp:191` | may be absent; may be empty (R1, R6) |
| `depth.bin` | `MSRecorder.cpp:203` | `MSRendererMain.cpp:338` | header + N records, dense indices |
| `take.json` | `MSWindowsOverlay.cpp:610-613` | `MSRendererMain.cpp:378` | `fps`, `width`, `height` |
| `render.json` | `MSRendererMain.cpp:451` | page | `source`, `preset`, `width`, `height`, `frames`, `video`, `seconds` |

Two observations about the contract as a whole:

1. **`take.json` is written after `recorder.start` succeeds** (`MSWindowsOverlay.cpp:608-614`) and
   is not written at all if `start` fails. So a take folder always has a `take.json` iff the take
   started. Good invariant, and the renderer relies on it implicitly (`fps` fallback to 30).
   But `take.json` records the *requested* `fps`, not the recorder's rounded value — with
   `PRISMSHADE_RECORD_FPS=90` the file says 90 while the encoder was given 120
   (`MSRecorder.cpp:190`). The renderer then reads 90, clamps nothing (10–240), and writes its
   output at a rate the source never had. `recorder.fps()` exists and returns the rounded value
   (`MSRecorder.h:46`) and is not used. One word.
2. **Nothing records how many frames the video has or how many depth records there are.** The
   only count is `recorder.frames()` in the stop log. A take with 3000 video frames and 2990 depth
   frames is indistinguishable from a well-formed one until something reads it. Two u32s in the
   sidecar trailer, or a `"frames"` field in `take.json`, would make truncation visible at the
   file level instead of at the render.

---

## 8. What is right

Recorded so the fixes above stay proportionate:

- The split design — video for people, sidecar for tools — is the correct one, and the reasoning is
  written down (`MSRecorder.h:9-13`).
- The depth sidecar is a real format: versioned magic, fixed header, bounded record size,
  truncation distinguishable from a bad record.
- The depth codec is a genuine compression scheme with a measured rationale (5 bits of mantissa,
  ~0.05% needed for reconstructed normals, `MSDepthCodec.h:10-21`), symmetric encode/decode, and
  every read bounds-checked.
- A video failure does not kill the take (`MSRecorder.cpp:223-230`). The right priority.
- `MF_SINK_WRITER_DISABLE_THROTTLING` with the correct reason in the comment.
- `submit` vs `submit_at`: wall clock for live, caller's clock for offline. The right seam.
- The renderer's frame clock is textbook.
- `--height`/`--fps`/`--out` with sensible defaults, one take at a time, unknown options refused
  with a message.
- The renderer refuses a take with no video, no sidecar, or an unreadable sidecar, with a distinct
  message and exit code 2 for each (`:325-348`).
- Resampling is area-weighted on shrink and adds unsharp only on grow (`MSColorScale.cpp:116`), with
  the reason in the comment. No ringing, no aliasing.
- `Recorder` is non-copyable (`MSRecorder.h:20-21`) and owns its `FILE*` and writer through one
  destructor.

---

## 9. Priority

| # | Fix | Effort | Removes |
|---|---|---|---|
| 1 | Fail or report when the submitted frame size ≠ the encoded size (R1) | small | silent empty takes |
| 2 | Divide by 10 before writing `ptsMicroseconds` (R2) | one line | a format that lies |
| 3 | One rate: frame-clock pts on the live path, or force 30 (R3) | small | half-speed takes |
| 4 | Normalise colour to BGRA in `read_frame` (R5) | small | swapped channels |
| 5 | Invalidate `recordColor_`/`recordDepth_` on resize and in `preview()` (R4) | small | out-of-bounds read |
| 6 | Remove `color.mp4` on a failed open (R6) | one line | unrenderable takes |
| 7 | Keep the writer/finalise HRESULTs and derive `videoState_` in `stop` (R8, R9) | small | takes that claim success |
| 8 | Compare `record.index` to the frame counter (R7) | one line | shifted depth |
| 9 | Clamp the render target to the encoder's real ceiling (R11) | one line | 8K depth-only renders |
| 10 | Explicit `recorder.stop()` at overlay loop exit (5.2) | one line | unfinalised takes, silent stops |
| 11 | `MFShutdown` counted with `MFStartup` (R12) | small | platform leak per take |
| 12 | `take.json` writes `recorder.fps()`, not the request (7.1) | one word | rate drift on render |
| 13 | Round fps down, not up (R13); delete `low`/`high` in `median4` (R15) | trivial | off-by-rate, dead code |
| 14 | Periodic sidecar flush (R16) | small | last-second depth loss |
| 15 | One test: record 3 frames of a synthetic BGRA + depth, read them back, assert index/pts/size | small | everything above regressing |

Items 1, 2, 3 and 7 are the set that decides whether a take is what it says it is. The rest is
correctness at the edges.

---

## 10. Not verified

- Nothing was compiled. `MSRecorder.cpp` is compiled into three targets (`runtime`, `overlay`,
  `prismshade-render`); only `prismshade-render` lists `mfplat mfreadwrite mfuuid ole32` in
  `target_link_libraries` (`CMakeLists.txt:230-231`). The other two depend on the
  `#pragma comment(lib, ...)` lines (`MSRecorder.cpp:23-25`), which MSVC honours and MinGW/clang-cl
  do not. Whether the `runtime` and `overlay` targets link is therefore a function of the
  toolchain, and the inconsistent explicitness across the three targets is a build hazard I did
  not confirm by building.
- No take was recorded and no MP4 was inspected. R1's "zero samples" outcome is read from the sink
  writer's contract (no `WriteSample` → no samples) and from the absence of any other write path,
  not from a file.
- The RGBA/BGRA question (R5) depends on which `TextureFormat` the producer publishes for a given
  game. The code path exists and `read_color` proves the authors know the difference; I did not
  observe an RGBA take.
- The 4096-wide H.264 encoder ceiling (R11) is a documented MFT limit, not something I measured on
  this machine.
- `MSOverlayRender.cpp` was read at `:189-238`, `:330-449`, `:560-599` and grepped elsewhere, not
  read end to end. Findings attributed to it are confined to the recorder path.


---

## 15-launcher-ui

# Audit 15 — Launcher UI: output scale, DLSS page, Effects page, Rust state sync

Read-only audit. Nothing was edited, built, or run.

## Scope

| Item | Path |
|---|---|
| Settings page (output scale, enhancer, kit folder, capture rows) | `launcher/src/pages/Settings.tsx` |
| DLSS page | `launcher/src/pages/Dlss.tsx` |
| Effects page + helpers | `launcher/src/pages/Shaders.tsx`, `launcher/src/effects.ts`, `launcher/src/effects.css` |
| Shell, settings state, polling | `launcher/src/App.tsx`, `launcher/src/api.ts`, `launcher/src/appearance.tsx` |
| Onboarding (kit selection path) | `launcher/src/pages/Onboarding.tsx` |
| Home/status copy | `launcher/src/status.ts`, `launcher/src/components/Sidebar.tsx` |
| Rust counterpart, settings | `launcher/src-tauri/src/settings.rs`, `lib.rs`, `control.rs` |
| Rust counterpart, DLSS | `launcher/src-tauri/src/dlss5.rs` |
| Rust counterpart, effects | `launcher/src-tauri/src/shaders.rs` |
| Behaviour behind output scale | `windows/overlay/MSOverlayRender.cpp:189-206`, `windows/overlay/MSWindowsOverlay.cpp:350-361`, `686`, `897`, `1299-1315` |
| Tests present | `launcher/src/pages/Shaders.test.ts`, `status.test.ts`, `Diagnostics.test.ts`, `colour.test.ts` |

Method: full read of every file above; targeted greps for `outputScale`, `outputHeight`,
`PRISMSHADE_OUTPUT`, `kitDir`, `setKitDir`, `saveSettings`, `shader_state`, `effectPath`,
`installed_path`, `list_installed`, `mode`, `feederVersion`, `series50`, `vendor_of`.
Not done: no `npm run typecheck`, no `npm test`, no browser preview, no packaged build, no live
DLSS download or install. Everything below is code-derived; the two claims that would benefit from
a live run are marked.

---

## Severity summary

| # | Finding | Severity |
|---|---|---|
| 1.1 | Choosing a kit folder is wiped by the next settings save (onboarding and Settings page) | **High** |
| 2.1 | "1080p/1440p/4K" are target heights, not multipliers; both helper texts give the exact opposite advice | **Medium** |
| 4.1 | Installed-effect pills never match after a remount: two path dialects for the same file | **Medium** |
| 4.2 | Same-basename dedupe silently drops 474 of 2,049 selectable entries; they stay selected forever with no failure | **Medium** |
| 3.1 | Green "DLSS 4.5 is supported" on a GTX card (vendor check only, no RTX check) | **Medium** |
| 4.3 | Unvalidated catalog JSON + no error boundary: one bad URL blanks the window | **Medium** |
| 2.2 | "Costs one extra draw" understates 4x pixel cost at 2160; no VRAM/perf note | **Medium** |
| 2.3 | Output scale / frame generation / capture FPS changes apply only on the next overlay start; UI never says so | **Medium** |
| 4.4 | Settings "Effects" folder opens `kit/reshade-shaders`; community effects live in `%LOCALAPPDATA%\PrismShade\user-effects` | **Medium** |
| 1.2 | `saveSettings` rejection is unhandled; UI keeps an unsaved setting with no error | **Medium** |
| 3.2 | "RTX 50 only — DLSS 5 warning" shown even in DLSS 4.5 mode, under a green supported banner | **Medium** |
| 2.4 | Picking any output scale force-enables frame generation; turning the enhancer off destroys the chosen scale | **Low-Med** |
| 3.3 | Download sizes 130 MB / 139 MB hardcoded | **Low** |
| 3.4 | "Feeder 2.0.0 downloaded" is a constant; presence-only check, no upgrade path | **Low** |
| 3.5 | DLSS mode radio is ephemeral and not persisted | **Low** |
| 3.6 | "Turn DLSS 5 off/on" and "DLSS 5 off." shown in DLSS 4.5 mode; duplicate Remove controls | **Low** |
| 3.7 | Picking runtime DLLs while another action runs silently discards them | **Low** |
| 3.8 | "Still missing" / neural-download controls are computed for the stored mode, not the radio selection | **Low** |
| 3.9 | Status failure leaves the page with an error and no retry | **Low** |
| 4.5 | "1,575 effects" selector selects 2,049 entries; the counter reads entries | **Low** |
| 4.6 | Catalog is parsed twice (fetched JS copy vs `include_str!` copy) with different validation | **Low** |
| 5.1 | `invoke<T>` is unchecked everywhere; `DlssStatus.mode` is a union over a Rust `String` | **Low** |
| 5.2 | Catalog JSON is cast, not validated; `parts[3]` in `effectPath` is unsound under the current tsconfig | **Low** |
| 5.3 | `CustomEvent` cast and `next as T` casts in controls | **Low** |
| 6.1 | ReShade instructions name `overlay.exe` while the merged kit's overlay is `PrismShadeRuntime.exe` | **Medium** |
| 6.2 | `feederVersion`, download sizes, 4K advice are volatile copy held in code | **Low** |
| 1.3 | No save ordering guard; whole-record saves every toggle | **Low** |
| 1.4 | `save_settings` returns the pre-stamp revision while the file holds the stamped one | **Low** |
| 6.3 | "Start with the launcher" starts the whole session (boots Roblox, opens the overlay), not just the watcher | **Low** |

---

## 1. State sync with Rust

### 1.1 High — choosing a kit folder is wiped by the next settings save

Three facts compose into a data-loss bug:

1. `setKitDir` writes the folder in Rust and returns only `KitStatus`
   (`launcher/src-tauri/src/lib.rs:154-173`). It does not emit `SETTINGS_CHANGED` and the
   front-end never re-reads `getSettings` (`api.ts:136-138`).
2. `App` holds the whole `Settings` object in React state and every change saves that entire
   object (`App.tsx:85`, `128-131`).
3. Onboarding and the Settings page both change the kit via `setKitDir` while leaving
   `settings.kitDir` at its mount-time value (`Onboarding.tsx:42-53`, `Settings.tsx:92-105`).

So this sequence is reachable on a first run:

1. Fresh non-bundled install; `Settings.json` has no `kitDir`; `App` loads `kitDir: null`.
2. Onboarding calls `setKitDir(folder)`. Rust writes the path. `App` still has `null`.
3. "Let's go" calls `change({ ...settings, onboarded: true })` (`App.tsx:203-206`).
4. `save_settings` receives `kitDir: null`, `sanitized()` keeps it null, and the file is
   overwritten (`lib.rs:132-139`, `settings.rs:128-142`).
5. The next `kit_status` poll reads `settings.kit_dir` and returns `dir: null`
   (`lib.rs:141-152`), so Home drops back to "Setup needed".

The same happens from Settings: change the kit folder, then flip any switch, and the stored folder
reverts to whatever was loaded at mount (normally the previous folder, or null). Restarting
onboarding from Settings has the same effect (`App.tsx:189`).

The reason it is not caught by type checking is that both values are `string | null`; only the
Rust file on disk knows which one is current.

Fix shape, smallest first: have `set_kit_dir` return the stored `Settings` (or emit
`SETTINGS_CHANGED` with it) and adopt it in `App`. Better: stop sending `kitDir` from the UI at all
— make settings saves a patch of the fields the page actually edited. The whole-record save is the
general hazard; this is its first casualty.

Note for a self-contained build: `load_settings` overrides `kit_dir` from `PRISMSHADE_BUNDLED_KIT`
(`lib.rs:44-55`), and the folder step is skipped, so the shipped EXE does not hit this. Any build
where "Choose the kit folder" exists does.

### 1.2 Medium — failed saves are invisible

`change` optimistically sets state before the write and attaches only `.then` (`App.tsx:128-131`):

```ts
setSettings(next);
void saveSettings(next).then(setSettings);
```

A rejected `save_settings` (read-only profile, disk full, settings folder removed) becomes an
unhandled rejection. The switch stays flipped in the UI while the file still holds the old value;
the next poll or restart silently reverts it. No banner is ever shown. `Settings.tsx` has a
`problem` state for kit/place failures but nothing for the save path.

### 1.3 Low — no ordering guard; a full record is written per toggle

Two toggles in quick succession start two `invoke` calls. The command itself is synchronous, so in
practice the replies are usually ordered, but nothing in the UI enforces it: whichever promise
resolves last wins the state, and every payload is the full 14-field record including
`settingsRevision`. If the transport ever interleaves, a stale response reverts the newer setting
on screen while the newer write is already on disk. A sequence number compared before
`setSettings`, or serialising saves through one in-flight promise, removes the class. No debounce
also means one atomic temp-file rename per switch click (`settings.rs:171-182`); harmless, just
worth knowing.

### 1.4 Low — `save_settings` reports a different revision from the one it wrote

`settings.save()` stamps `settings_revision.max(SETTINGS_REVISION)` into the file
(`settings.rs:176`), but `save_settings` returns `clean`, the pre-stamp value
(`lib.rs:133-138`). The UI never reads the revision, so nothing breaks today; the returned object
is simply not the object on disk, which is exactly the shape that bites the next migration.

### 1.5 What is correct

- Every `Settings` field maps one-to-one, and the enum strings match exactly:
  `OutputScale::P2160` → `"p2160"`, `CaptureFps::OneTwenty` → `"oneTwenty"`, `Animations`,
  `Quality`, `Accent` all camelCase on both sides (`settings.rs:6-51`, `api.ts:5-25`).
- Load tolerates partial files, defaults the rest, drops a missing or relative kit folder, and
  migrates the revision-2 watcher default correctly (`settings.rs:144-169`, with tests).
- Save is atomic temp + rename (`settings.rs:171-182`).

---

## 2. Settings — output scale, including 4K

### 2.1 Medium — the labels are target heights; both helper texts are inverted

`OutputScale::height()` returns 0 / 1080 / 1440 / 2160 (`settings.rs:63-72`), and the overlay grows
its swap chain only when the requested height is **greater than the game window's height**
(`MSOverlayRender.cpp:198-203`; the same comparison gates the UI-scale env at
`MSWindowsOverlay.cpp:897` and `1299`). The window itself never grows, so a larger swap chain is
presented down into the game-sized window — the core mechanism in the Settings copy is accurate.

But that means the useful mapping is "one step above your window", not "your display":

| Game window height | 1080p | 1440p | 4K |
|---|---|---|---|
| 720 | 1.5x supersample | 2x | 3x |
| 1080 | no-op | 1.33x | 2x |
| 1440 | no-op | no-op | 1.5x |
| 2160 (fullscreen 4K) | no-op | no-op | **no-op** |

The two helper paragraphs say the reverse:

- `Settings.tsx:274-279`: "4K supersampling is only worth it on a 1440p or 4K display… On a 1080p
  screen the frame is rendered at 4K and then thrown away by the downscale, so it costs GPU time
  and buys nothing." A 1080p screen is exactly where 4K does supersample (2x2 pixels), and a
  fullscreen 4K window is exactly where it does nothing. The downscale is not "throwing it away";
  it is the downsample that produces the antialiasing.
- `Settings.tsx:280-285`: "Best on a 1440p display." A 1440p display with a 1440-tall window takes
  the no-op branch (`2160 > 1440` is true for 4K, but the 1440p option itself is equal). The 1440p
  option is only meaningful on a 1080p or smaller window.

There is no 4K-specific code path: `p2160` is the height 2160, and width is derived from the game
aspect (`MSOverlayRender.cpp:200-202`). On a 21:9 window that is 5040x2160, which is fine but not
"4K" in the 3840 sense. Worth one sentence of copy rather than a code change.

### 2.2 Medium — "costs one extra draw" understates the cost, and nothing warns at 2160

`Settings.tsx:259`: "Costs one extra draw, nothing in the client." The overlay's own full-screen
pass is one draw at either size, but every effect, the sharpen pass, the depth-composite and the
present stretch run over 4x the pixels at 2160 from a 1080 window. The swap chain alone is two
BGRA buffers at 3840x2160 (33 MB each) plus the D32 depth target and two previous-frame resources
held by the renderer (`MSOverlayRender.cpp:189-231`). There is no VRAM or frame-time note anywhere
in the row or in the 4K paragraph.

Two related pieces of copy are correct but easy to misread together:

- Capture resolution is the game window's, not the supersampled present surface; output scale does
  not raise capture detail.
- The capture-FPS row's "120 fps at 1080p can run past 1 GB a minute"
  (`Settings.tsx:295`) scales with the *captured* size, so a 4K game window is 4x that. The row
  does not say so, and the 4K helper does not mention disk at all.

### 2.3 Medium — changes apply at the next overlay start, silently

Output height, frame generation and capture FPS are read by Rust once, when it writes `Session.ini`
and starts the overlay (`lib.rs:253-265`, `339-350`; env at `control.rs:40-68`). The overlay reads
`PRISMSHADE_OUTPUT` and `PRISMSHADE_FRAMEGEN` once at startup
(`MSWindowsOverlay.cpp:353-361`, `686-689`). `start_session` with a watcher already running calls
`open_overlay_soon`, which returns immediately if an overlay exists
(`lib.rs:352-391`). So changing output scale mid-session changes nothing until Stop then Start, and
pressing Start again while running does not apply it either. No row in the Settings page says
"applies on the next session".

### 2.4 Low-Medium — the enhancer switch overwrites independent choices

The comment above the switch says the pair is "asked for together" and each keeps its own control
(`Settings.tsx:237-239`). The handlers do not:

- Turning the enhancer on sets `outputScale: "p1080"` when it was off, and forces
  `frameGeneration: true` (`249-252`). A user who had 4K before turning it off gets 1080p back.
- Turning it off sets both to off (`253-255`), so the previous scale choice is not remembered.
- Selecting *any* non-off scale forces `frameGeneration: true` (`269-271`). There is no way to
  enable supersampling alone from that row without then going to the frame-generation row and
  turning it back off, and the Output scale row does not disclose the coupling.

`qualityEnhancer` itself is a faithful OR of the two (`90`), so the switch's displayed state stays
consistent; it is the write-back that is lossy.

### 2.5 Low — a native-4K window cannot be supersampled at all

Because growth requires `outputHeight > window_height` and the maximum offered is 2160, a game at
2160 has no supersample option. If "4K" is the ceiling by design, fine; the copy should not imply
that a 4K display benefits.

---

## 3. DLSS page

### 3.1 Medium — green "DLSS 4.5 Super Resolution is supported" on a non-RTX NVIDIA card

Rust sets a warning when the adapter name is empty, when the vendor is not NVIDIA, or when DLSS 5
mode is selected on a non-50-series card (`dlss5.rs:734-749`). `vendor_of` returns `"NVIDIA"` for
any name containing `nvidia`, `geforce`, `rtx` or `quadro` (`172-183`). A GTX 1650 or an MX450
therefore has `warning: null` in DLSS 4.5 mode, and the page renders the green banner
"Dell GeForce GTX 1650 — DLSS 4.5 Super Resolution is supported." (`Dlss.tsx:112-121`). DLSS
requires RT cores. The page should either check for `RTX`/`GeForce RTX` explicitly or render the
4.5 banner as "NVIDIA card detected; DLSS needs an RTX card" when the name is not RTX.

Same root cause in the pipeline paragraph: "runs the 310.9.1 runtime for DLAA on any RTX card"
(`Dlss.tsx:138`) is true, but the page never establishes that the card *is* an RTX.

### 3.2 Medium — "RTX 50 only — DLSS 5 warning" in DLSS 4.5 mode

The Graphics card table always renders `status.series50 ? "RTX 50 — supported" : "RTX 50 only —
DLSS 5 warning"` (`Dlss.tsx:130-131`). On a 40-series card in DLSS 4.5 mode — a supported
configuration, green banner directly above — the table still says "warning". The text is about the
DLSS 5 pipeline, but it sits in a table about the adapter and reads as a warning about the current
mode. Make it `status.mode === "dlss45" ? "Not required for DLSS 4.5" : ...`.

Related default: `read_mode` returns `"dlss5"` when no state file exists (`dlss5.rs:558-580`), so a
first visit on a 30/40-series card opens with the red neural-model warning and a radio preselected
on the mode that card cannot run. Defaulting to 4.5 when `series50` is false would match the
warning's own advice ("choose it above").

### 3.3 Low — hardcoded download sizes

"Downloading 130 MB…" and "Downloading 139 MB…" (`Dlss.tsx:235`, `252`) are literals. Rust never
reports a content length and the archives are pinned releases; a version bump changes the real size
and leaves both labels lying. Either drop the number or return a `Content-Length`/known size in
`DlssStatus`.

### 3.4 Low — the feeder version is a constant, and presence is not version

`feederVersion` is `FEEDER_VERSION` (currently `2.0.0`, `dlss5.rs:25`, `809`), while
`feederDownloaded` only checks that two files exist (`752`). After a release bump, a user with the
old feeder still sees "Feeder 2.0.0 downloaded", and because the download button is hidden once
`feederDownloaded` is true (`Dlss.tsx:171-181`) there is no in-page way to fetch the new one. The
page is stale in the direction that matters. Check the version from the add-on/zip name, or always
offer "Re-download feeder".

### 3.5 Low — the mode radio is ephemeral

`mode` is local state seeded from `status.mode` (`Dlss.tsx:34`, `46-48`) and never saved. Selecting
DLSS 4.5 and navigating away resets to the stored mode; the primary button's label ("Switch to
DLSS 4.5") is the only hint that a choice is pending. If the radio is meant as a setting, persist
it; if it is meant as a one-shot install choice, label it as part of the install action.

### 3.6 Low — DLSS 5 copy in DLSS 4.5 mode, and two Remove controls

`run("Changing", ...)` announces "DLSS 5 off." / "DLSS 5 on." and the buttons read "Turn DLSS 5
off/on" regardless of `status.mode` (`Dlss.tsx:202-206`). In 4.5 mode the thing being toggled is
DLSS 4.5. Also, the page offers three destructive-looking controls for two operations: the top
"Turn off DLSS and remove it from the kit" (`95-105`), "Turn DLSS 5 off" (technique only, `202`),
and "Remove" (`207`). The top button duplicates Remove; drop one.

### 3.7 Low — picked runtime files are discarded while busy

`addFiles` opens the file dialog before `run` checks `busy` (`Dlss.tsx:50-53`, `65-70`). If another
action is in flight, the dialog succeeds, the selection is thrown away by the early return, and
nothing is said. Guard the click, or queue the paths.

### 3.8 Low — mode-dependent status rows do not follow the radio

`status.missing` and the runtime table are computed by Rust for the *stored* mode
(`dlss5.rs:789-800`), not the radio selection. Picking DLSS 5 while 4.5 is stored shows "Still
missing" for the wrong mode until an install runs. The neural-runtime download block is shown in
4.5 mode too (`Dlss.tsx:224-280`), which is unnecessary 130 MB.

### 3.9 Low — no retry after a failed status read

If `dlss5Status` rejects, `status` stays null and the page shows the error string with no control
to try again (`Dlss.tsx:36-44`, `72-79`). Navigating away and back is the only recovery.

### 3.10 Verified correct on this page

- `DlssStatus` camelCase fields match the Rust struct exactly, including `series50`, `feederVersion`,
  `neuralDownloaded` (`dlss5.rs:63-81`, `api.ts:255-269`).
- The install button is correctly gated on the feeder for **both** modes, because `install()`
  returns "download DLSS 5 first" without it (`dlss5.rs:613-619`); the page's gate is not stricter
  than the backend.
- DLSS 4.5 correctly drops a neural consumer a previous 5 install left behind and writes
  `Enabled=false`; DLSS 5 writes the two keys the neural pass needs (`dlss5.rs:630-663`).
- Download verification is pinned by SHA-256 in Rust, and the copy saying nothing is bundled is
  accurate (`dlss5.rs:42-53`, `Dlss.tsx:164-168`).
- The in-game page visibility claim matches the add-on (`windows/addon/MSMenu.cpp:3955-3963`).

---

## 4. Effects page

### 4.1 Medium — the "installed" pill can never match after a remount

Two functions build the same logical path and disagree by one prefix:

| Producer | Value |
|---|---|
| Rust `Source::installed_path` (returned by `install_shaders`) | `Community/owner/repo/branch/Shaders/File.fx` |
| TS `effectPath` (used to test `installed.has(...)`) | `Community/owner/repo/branch/Shaders/File.fx` |
| Rust `list_installed` (returned by `shader_state`) | `Shaders/Community/owner/repo/branch/Shaders/File.fx` |

`write_package` writes under `effects_root/Shaders/Community/...`
(`shaders.rs:354-362`), and `list_installed` strips `effects_root` itself, leaving the leading
`Shaders/` in the key (`shaders.rs:370-392`). `effectPath` omits it (`effects.ts:44-47`). So:

- Immediately after an install, the pill appears, because `setInstalled` is fed
  `response.installed`, which uses the other dialect (`Shaders.tsx:87-88`).
- After leaving the page or restarting, `shader_state` returns the `Shaders/...` form and no
  catalog entry matches; every installed effect loses its pill and the page offers to install it
  again.
- `devPreview.ts:126-134` returns `effectPath` values from `shader_state`, so the browser preview
  looks correct and hides the mismatch.

Fix: one path builder on both sides. Either strip the root-relative prefix for the user-effects
root in `list_installed`, or have `install_shaders`/`shader_state` return a stable id (the catalog
`(name, url)` pair is already the identity) and let the UI key on that.

### 4.2 Medium — same-basename dedupe silently drops 474 entries and leaves them selected forever

The catalog has 2,049 entries but only **1,575 distinct `.fx` basenames**. Rust dedupes by lowercase
basename before doing anything and `continue`s without recording a failure
(`shaders.rs:100-108`):

```rust
let file = shader.name.rsplit('/').next()...to_ascii_lowercase();
if !names.insert(file) { continue; }
```

The comment says two repositories' copies "land on the same path in the kit", but the path includes
`namespace = owner/repo/branch` (`shaders.rs:49-52`, `74-78`), so they do not collide. The drop is
therefore unnecessary as written, and the UI consequence is worse than the duplication it avoids:

- Select all → `selected.size` is 2,049, the install sends 2,049, Rust installs 1,575 and reports
  no failures for the other 474.
- `Shaders.tsx:88-89` clears only entries whose `effectPath` appears in `installed`, so 474 remain
  selected.
- Pressing Install again re-sends them, Rust skips them again, the same 474 remain. The page shows
  "474 selected · 1,575 installed · 0 failed" forever.

Either dedupe by full source path (then all 2,049 install) or emit a `FailedShader`/`skipped` entry
for the dropped names so the UI can clear them and say why.

### 4.3 Medium — one bad catalog URL blanks the window

`groupEffects` calls `new URL(entry.github_url)` in a `useMemo` during render (`effects.ts:18-27`,
`Shaders.tsx:46`). The catalog is fetched and cast, not validated:

```ts
return response.json() as Promise<{ effects: FxEntry[] }>;
```

(`Shaders.tsx:39`). A single relative or malformed `github_url` throws during render. There is no
error boundary anywhere under `App` (grep for `ErrorBoundary`/`componentDidCatch` finds nothing),
so React unmounts the tree: sidebar, title bar, everything. The Rust side validates every URL at
test time (`shaders.rs:432-439`) and its embedded copy is the one it installs from, but the page
does not read that copy.

Minimum fix: validate in the fetch handler (`Array.isArray`, `typeof name === "string"`, URL parse
inside try) and skip bad entries with a line in `catalogError`. A small boundary around the routed
page is worth having regardless.

### 4.4 Medium — Settings "Effects" opens a folder the installer no longer uses

`openPlace("shaders")` resolves to `kit/reshade-shaders` (`lib.rs:525-545`). Community effects are
written to `%LOCALAPPDATA%\PrismShade\user-effects\Shaders\Community\...`
(`shaders.rs:174-188`). The row text "Presets and effects live beside the overlay, where ReShade
put them" (`Settings.tsx:164`) is from before that move. Pressing Effects now shows the kit's own
`reshade-shaders` folder, which will not contain anything the Effects page installed. Either add a
`user-effects` place or change the copy and the target.

### 4.5 Low — the selector count and the selectable count are different numbers

`effectCount` counts distinct basenames (1,575) and labels "Select all 1,575 effects"
(`Shaders.tsx:50-58`, `133`), while the checkbox selects `catalog` (2,049 entries) and the status
line reports `selected.size` (entries). Clicking it makes the adjacent counter jump from "1,575
effects" to "2,049 selected", which is honest about different things but reads as a bug. Label the
selector as files/entries, or select at the same granularity as the count.

### 4.6 Low — the catalog is parsed twice with different rules

The page fetches `public/fx-catalog.json` at runtime (`Shaders.tsx:34-44`); Rust compiles the same
file with `include_str!` and only installs `(name, url)` pairs present in *its* copy
(`shaders.rs:10`, `89-111`). In a normal build both are the same bytes, so this is a stale-asset
hazard rather than a live bug: an edited or overridden web asset makes the page offer entries the
backend rejects with "This effect is not in the supplied catalog". One source (an IPC command that
returns the embedded catalog) removes it.

### 4.7 Verified correct on this page

- Selection helpers dedupe exact duplicates, keep same-name effects from different repositories,
  and the tests cover select-all beyond the old 80-row limit (`Shaders.test.ts:9-38`).
- Install is guarded against double-start (`installActive`), progress is per collection, failures
  are listed with reasons and kept for retry (`Shaders.tsx:70-98`, `168-173`).
- The Rust installer's allowlist, path-component validation, traversal/zip-bomb/symlink guards and
  resume-by-existing-file behaviour are solid (`shaders.rs:55-79`, `304-352`).
- The starter-effects claim and depth-availability claim in the page copy match the shipped menu
  and the always-on depth host; not re-verified against the kit contents on this pass.

---

## 5. Type safety

The project is `strict` (`launcher/tsconfig.json:8`). None of the following is caught by the
compiler; that is the point.

### 5.1 `invoke<T>` is an unchecked assertion at every boundary

`api.ts` declares 30+ commands with `invoke<T>`, and Tauri performs no runtime validation. Two
places where the declared type is wider than the data:

- `DlssStatus.mode` is `"dlss45" | "dlss5"` (`api.ts:267`) but Rust serialises `String`
  (`dlss5.rs:79`) produced by `read_mode`, which normalises to the two values today
  (`558-580`). The union is a promise Rust does not make. A narrow helper at the boundary
  (`const mode = raw === "dlss45" ? "dlss45" : "dlss5"`) would make it true.
- `AppInfo.bundledKit` is optional (`api.ts:91`) while Rust always serialises it
  (`lib.rs:71-78`, `105`). Optionality forces `?? false` (`Settings.tsx:88`) and hides a field
  that is actually guaranteed; worse, an older backend that omitted it would silently present a
  bundled build as non-bundled and show "Change kit folder", which then errors.

### 5.2 Cast JSON, unguarded indexing, and a duplicated path rule

- `response.json() as Promise<{ effects: FxEntry[] }>` (`Shaders.tsx:39`) is a cast, not a check;
  see 4.3.
- `noUncheckedIndexedAccess` is not enabled, so `parts[3]` in `effectPath` (`effects.ts:46`) is
  typed `string` although a short URL makes it `undefined`; the join silently produces
  `"undefined"`. With the current 2,049-entry catalog every URL is `/blob/`, so it cannot fire
  today. The catalog is a data file that changes independently of this code.
- `effectPath` and Rust `source_for` (`shaders.rs:64-79`) are two implementations of one rule
  (owner/repo/branch/path, percent-decoding, `blob` segment). They have already diverged in the
  value `list_installed` returns (4.1). One canonical function or one canonical returned id.

### 5.3 Smaller casts

- `(event as CustomEvent<SettingsValues>).detail` (`App.tsx:96`) — only this app dispatches the
  event, so safe today.
- `onChange(next as T)` in `Segmented` and `next as Accent` in `AccentPicker`
  (`controls.tsx:41`, `81`) — ToggleGroup returns `string`; the casts are the only thing tying the
  controls to their enums.
- `Document` dataset writes (`App.tsx:108-112`) are untyped strings but only consumed by CSS.

---

## 6. Stale copy

### 6.1 Medium — ReShade instructions name the wrong executable for the merged kit

`status.ts:181` and `209` tell the person to browse to `overlay.exe` when re-running the ReShade
installer. `kit::overlay_name` prefers `PrismShadeRuntime.exe`, then `overlay.exe`, then the NVIDIA
`eurotrucks2.exe` (`kit.rs:31-47`), and `control::open_overlay` passes `--overlay` when the merged
image is used (`control.rs:50-52`). The Home hero two functions above already interpolates
`kit.overlayName` (`status.ts:68`); these two strings did not get the same treatment. On the
current merged kit the instruction sends the user to a file that is not in the folder.

### 6.2 Low — volatile facts held as literals

| Fact | Where | What changes it |
|---|---|---|
| Feeder version 2.0.0 | `Dlss.tsx:179` via `DlssStatus.feederVersion` | `FEEDER_VERSION` bump, or a pre-bump file already on disk (3.4) |
| 130 MB / 139 MB | `Dlss.tsx:235`, `252` | any release rebuild |
| 310.9.1 / 310.8.Lecram / RenoDX advice | `Dlss.tsx:138`, `274-275` | runtime bump |
| "Any RTX card" | `Dlss.tsx:138` | contradicted by 3.1 |
| 4K / 1440p advice | `Settings.tsx:274-285` | contradicted by 2.1 |
| `overlay.exe` | `status.ts:181`, `209` | merged kit (6.1) |
| "Costs one extra draw" | `Settings.tsx:259` | 2.2 |
| Effects live "beside the overlay" | `Settings.tsx:164` | `user-effects` (4.4) |

`status.ts` is otherwise the best-behaved copy in the launcher: the ReShade-needed branch and the
kit step both use observed state rather than assumptions. The two exception strings above stand
out because of it.

### 6.3 Low — "Start with the launcher" describes only the watcher

The row says "Start the PrismShade watcher when this app opens… pressing Start is what puts the
controller in the tray" (`Settings.tsx:185`). The effect starts `startSession()` (`App.tsx:116-126`),
which also boots Roblox when `autoLaunchRoblox` is on and opens the overlay when a client appears
(`lib.rs:240-265`). Composed with "Boot Roblox with Start", enabling this row means launching the
launcher can launch the game. The text should say so.

---

## 7. Checked and clean

- **OutputScale mapping** — four values, exact string agreement, save/load round-trip covered by
  `settings.rs` tests.
- **Supersampling mechanism** — blt-model swap chain (`DXGI_SWAP_EFFECT_DISCARD`,
  `MSOverlayRender.cpp:85-96`) with a larger buffer than the window does present downscaled; the
  Settings claim that the effect chain runs at the higher resolution is true.
- **Overlay request parsing** — `PRISMSHADE_OUTPUT` is bounded to 480..4320 and zero on anything
  malformed (`MSWindowsOverlay.cpp:353-361`), so a stale or hostile env cannot request a 100k-high
  chain.
- **Size guard** — `resize` refuses zero and >16384 in either dimension, and falls back to the
  window size if the derived width is bad (`MSOverlayRender.cpp:191-203`).
- **Settings sanitisation** — null/relative/missing kit folders are dropped before saving;
  `set_kit_dir` refuses a folder without `injector.exe` and refuses entirely in a self-contained
  build (`lib.rs:154-173`).
- **DLSS status shape** — camelCase and field set match; the warning logic for AMD/Intel and for
  DLSS 5 on non-50 cards is right.
- **DLSS install journal** — every copy is journaled, remove restores backups, and files the
  person supplied are not deleted (`dlss5.rs:589-713`).
- **Effects installer security** — allowlist before any network access, per-component validation,
  traversal and symlink refusal, download and expanded-size ceilings, and a single write per file
  (`shaders.rs:55-79`, `304-352`).
- **Effects UI state** — selection is stable across search/filter, indeterminate state is set via
  the DOM property, and the install button is disabled with no kit or no selection.

---

## 8. Tests

Present and useful: catalog dedupe/grouping/select-all (`Shaders.test.ts`), hero/step copy
(`status.test.ts`), diagnostics and colour helpers.

Missing, in order of what the findings depend on:

1. **No `effectPath` test at all.** It is the one TS function that must agree with Rust, and it is
   where 4.1 lives. A table test over a few real catalog rows (nested path, encoded space, `master`
   vs `main`) is cheap.
2. **No cross-language parity test for installed keys.** A Rust unit that prints
   `list_installed` for a synthetic effects root, mirrored against `effectPath`, would have caught
   the `Shaders/` prefix.
3. **No test for same-basename selection.** 4.2 only appears when the input has duplicate
   basenames across repositories; the helper tests use one name per repo.
4. **No test for the Settings handlers.** The enhancer round-trip and the scale→frame-generation
   coupling are pure functions in the component today; extracting and testing them would pin the
   intended semantics before changing the copy.
5. **No runtime validation tests for the API boundary.** No test parses a malformed catalog or a
   `DlssStatus` with an unexpected `mode`.
6. **No test for the kit-folder save path.** It is a component/integration flow, but it is the only
   data-loss bug in this report and deserves one.

---

## 9. Priority

| # | Fix | Effort |
|---|---|---|
| 1 | Adopt the stored Settings after `set_kit_dir` (or stop sending `kitDir` from the UI) — 1.1 | small |
| 2 | Handle `saveSettings` rejection (1.2) | one `.catch` + banner |
| 3 | One installed-path dialect for effects, or key by catalog id — 4.1 | small, both sides |
| 4 | Correct the 1440p/4K helper text and add the "applies next session" line — 2.1, 2.3 | copy only |
| 5 | Fix same-basename dedupe or report the skips — 4.2 | small |
| 6 | Validate the catalog at the fetch and add a page-level error boundary — 4.3 | small |
| 7 | RTX check for the DLSS 4.5 banner and mode-aware table/warning copy — 3.1, 3.2 | small |
| 8 | Point "Effects" at `user-effects` and fix the row text — 4.4 | small |
| 9 | Choose the overlay name from `kit.overlayName` in both ReShade strings — 6.1 | two lines |
| 10 | Remove volatile literals (sizes, version) or source them from status — 3.3, 3.4 | small |
| 11 | Decouple the enhancer from the output-scale write-back, or state the coupling — 2.4 | small |
| 12 | Tighten the boundary types (`mode` guard, non-optional `bundledKit`, catalog validation) — 5 | small |

Items 1 and 3 are the two that change behaviour for a normal user on a normal day. Item 2 is the
one that turns a disk error into a wrong-looking switch instead of a message.

---

## 10. Bottom line

The launcher's settings model is correct at rest and wrong in motion. Every enum and field agrees
with Rust, save/load is atomic and sanitised, and the four output-scale values are exactly the
heights the overlay expects. The failures are in the transitions: a kit folder written by one
command and forgotten by the next save; an output-scale label that describes the opposite of what
the overlay's `>` check does; an effects page that writes one path dialect and reads another; and a
DLSS page that treats "NVIDIA" as "RTX" while hardcoding the numbers a release will change.

None of these need new architecture. The kit-folder bug is the only one that loses a user's
configuration; the rest cost support time and trust in the copy. The strongest structural fix is
the one that prevents the first three: make settings saves a patch of the fields the page edited,
and make installed effects carry the same id from Rust to the pill.


---

## 16-dlss

# Audit 16 — DLSS 5 installer, modes, journal and reapply

Read-only audit. No source file was edited. Nothing was built or run against a game.
Findings are read from the code, the upstream release metadata and one downloaded
release archive (614 KB). Every claim names the file and line it lives on.

Scope:

| File | Lines | Role |
|---|---|---|
| `launcher/src-tauri/src/dlss5.rs` | 933 | the whole feature: downloads, journal, install, remove, reapply, status |
| `launcher/src-tauri/src/lib.rs` | 60-69, 94-107, 142-152, 567-630, 681-690 | Tauri commands, kit resolution, exit discard |
| `launcher/src-tauri/src/payload.rs` | 146-217 | kit path, extraction, reapply call site |
| `launcher/src/pages/Dlss.tsx` | 29-320 | the page and its claims |
| `launcher/src/api.ts` | 259-305 | command surface |
| `windows/addon/MSMenu.cpp` | 3773-3880, 3934-3976, 4333-4341 | in-game DLSS page and mode read |
| `windows/controller/MSWindowsController.cpp` | 490-523 | early-overlay-exit recovery |
| `docs/open-issues.md` | 178-186 | the written claim |

Upstream state was checked on 2026-11-23:

- Feeder `v2.0.0` asset digest is `fa41fe2c…d62584`, identical to `FEEDER_SHA`;
  the downloaded zip is 614,299 bytes and contains `dlss5-feed.addon64` and
  `reshade-shaders/Shaders/DLSS5_Feed.fx`. The fx declares `technique DLSS5_Feed`
  and the built-in motion estimator under `DLSS5_MV_PROVIDER=5`.
- Both RankFTW runtime release assets carry the digests pinned in `RUNTIME_SOURCES`:
  `aaba83b2…a3ba37` (30,263,723 bytes) and `ddb64e55…50ca54` (116,658,260 bytes).
- The OptiScaler-NR latest release is `v0.8.93`, zip 130,488,757 bytes, API digest
  `8003065d…d2f5fc`. The code does not pin the tag or that digest; it trusts the
  API's digest field on whatever `latest` returns.

Nothing in this audit ran `cargo test`; the ignored network tests in `dlss5.rs:880-923`
were not executed.

---

## Ranked summary

| # | Sev | Area | Finding |
|---|---|---|---|
| D1 | High | mode 5 | The neural consumer is deliberately never loaded, so "DLSS 5" runs plain DLSS/DLAA while every surface says neural rendering is installed |
| D2 | High | removal | `remove` ignores every restore error, then deletes the journal, state and all backups — one locked file destroys the rollback record |
| D3 | High | journal | `remember` fails open: a failed backup is silent and the target is overwritten anyway |
| D4 | High | journal | The journal is saved once, after all writes; a crash or mid-install error leaves files installed with no record, and the next install backs up the DLSS file as the "original" |
| D5 | Med | install | Missing runtimes/neural are silently skipped; install writes state and reports success with pieces absent |
| D6 | Med | winmm | `dlss5.rs`, the controller and the in-game page disagree about what the neural runtime is; the controller can rename a file this feature no longer creates |
| D7 | Med | journal | Journal load and save are non-atomic and error-blind; a torn journal makes Remove a no-op that still deletes state and backups |
| D8 | Med | config | `patch_ini` treats any read failure as an empty file and rewrites it, discarding the rest |
| D9 | Med | reapply | `reapply_if_installed` swallows the install error; a failed reapply leaves a remembered install with no files and no message |
| D10 | Med | downloads | 120 s whole-request timeout is below what a 116 MB archive needs on a slow link |
| D11 | Med | downloads | Neural is an unpinned moving `latest` with an optional digest |
| D12 | Med | integrity | Extracted caches are trusted at install; only the download moment was hashed |
| D13 | Med | settings | Reapply/install rewrites `OptiScaler.ini` wholesale, so feeder settings would not survive a restart (latent until a loader exists) |
| D14 | Low | modes | 4.5 leaves `OptiScaler.dll`/`.ini` in the kit and still enables the feed; the comment says the driver answers NGX, but the feed add-on is what calls DLSS |
| D15 | Low | startup | A DLSS 5 install copies ~147 MB into the kit before the window opens, every launch, because the kit is discarded on exit |
| D16 | Low | concurrency | No lock around install/remove/download; the page's `busy` flag is the only serialisation |
| D17 | Low | status | `state.json` is parsed by string sniffing in Rust and by exact-substring match in C++; whitespace or another writer breaks the agreement |
| D18 | Low | UI | In 4.5 mode the page keeps offering the neural download and shows "Download NVIDIA DLLs" because `nvngx_dlssnr.dll` is absent even when it is explicitly "not needed" |
| D19 | Low | journal | `drop_journaled` leaves the old backup file behind; backup names are index-based and can collide after an entry is dropped |
| D20 | Low | hardening | Remove acts on absolute paths read from a plaintext file with no containment check |

---

## 1. Modes 4.5 and 5

### What the code actually installs

`install` normalises anything that is not `"dlss45"` to `"dlss5"` (`dlss5.rs:607-608`),
then branches once (`:632-663`):

| Piece | 4.5 | 5 |
|---|---|---|
| `dlss5-feed.addon64` | copied | copied |
| `DLSS5_Feed.fx` | copied | copied |
| `DLSS5_Feed@DLSS5_Feed.fx` in preset | enabled (`:674`) | enabled |
| `nvngx_dlss.dll` | copied | copied |
| `nvngx_dlssnr.dll` | dropped from kit and journal | copied if cached |
| `winmm.dll` | dropped from kit and journal | dropped from kit and journal |
| `OptiScaler.dll` | left alone (not copied, not dropped) | copied |
| `OptiScaler.ini` | rewritten `Enabled=false` if it exists | rewritten `Enabled=true` |
| `state.json` mode | `dlss45` | `dlss5` |

So 4.5 is not "the driver answers NGX itself" (`:647-648`): the feeder add-on and its
effect remain installed and enabled, and the effect's own header says the add-on runs
DLSS right after the technique. That is a comment inaccuracy, not a functional fault —
plain DLAA through the feeder is presumably the intended 4.5 path. It is listed as D14
because the comment will mislead the next maintainer.

### D1 — DLSS 5 has no neural consumer loaded (High)

`dlss5.rs:632-645` deliberately copies OptiScaler under its real name and never as
`winmm.dll`, with the reason stated: the overlay process imports `winmm`, so a local
copy was loaded into the overlay, could not reach an NGX consumer, and presented a
second frame (the doubled UI fixed in commit `e748158`). The file "ships beside the kit,
inert, until a loader that works is found."

Upstream `DLSS5-Feeder` v2.0.0 describes the neural pass as driven by the project's
OptiScaler DLSS-NR fork or the RenoDX add-on, "whichever is installed", and its menu
names and reports that tool. With neither loaded, `DLSS5_Feed` still runs DLSS (the fx
comment says so) but the neural-rendering half has nothing to execute.

The launcher and the in-game page do not qualify that state anywhere:

- `status()` returns `installed: true` from the add-on and effect alone (`:774-777`).
- The page renders `Installed · DLSS 5` (`Dlss.tsx:92`).
- A 50-series card gets the green banner "the card DLSS 5 was built for"
  (`Dlss.tsx:116-119`) and the in-game page says "RTX 50 series: the card this model was
  built for" (`MSMenu.cpp:3827-3830`).
- `missing` never includes the neural consumer; it only lists feeder, neural download
  and runtimes (`:789-800`).

For a user this reads as "DLSS 5 is on". Functionally it is plain DLAA plus an inert
DLL. Either report that honestly (`status.neural_active`, an "experimental / neural
consumer not loaded" warning, a different pill) or do not offer mode 5 as an install
until the loader exists. The current wording is the defect; the disabled winmm route
was the right call.

### D5 — install succeeds with pieces absent (Medium)

`copy_journaled` returns `Ok(())` when the source does not exist (`:475-478`) and
`install` never validates the required set before writing state. Consequences:

- A 4.5 install with no `files/nvngx_dlss.dll` copies nothing, writes
  `state.json`, returns `status()` where `installed` is true (add-on + fx), and the page
  says "Installed · DLSS 4.5".
- A 5 install with no `nvngx_dlssnr.dll` or no neural runtime installs the feeder and
  `nvngx_dlss.dll`, writes state, and reports success. `missing` lists the gaps on the
  page, but the action result says installed and the install pill flips.
- `set_technique` can fail after all copies when the preset is missing or not writable
  (`:674`, `:544-554`). `write_state` is then skipped, install returns `Err`, but the
  files and journal remain and `status.installed` is true. That is a half-install with
  no mode recorded.

The fix is a required-piece check per mode before the first write, and a rollback on
any post-copy failure.

### D14 — mode switch leaves the previous mode's pieces (Low)

Switching 5 → 4.5 drops `winmm` and `nvngx_dlssnr` (journaled, restores backups), but
leaves `OptiScaler.dll` and the rewritten disabled `OptiScaler.ini` in the kit. That is
consistent with "inert until a loader", and Remove still owns both through the journal,
but the kit is neither clean 4.5 nor clean 5. Either drop both or say in the status that
the neural consumer is present and disabled.

---

## 2. Downloads and hashes

### What is right

- Feeder URL is version-pinned (`v2.0.0`) and the zip is checked before any write
  (`:221-245`). I re-downloaded it: 614,299 bytes, SHA-256 `fa41fe2c…d62584`, matching
  both `FEEDER_SHA` and the upstream release asset digest.
- Runtime URLs are version-tagged commits, and both pinned SHA-256 values match the
  upstream release metadata exactly (`:42-53`). A mismatch aborts before extraction
  (`:374-378`).
- Every extraction uses `enclosed_name()` and writes to a fixed basename, so a traversal
  entry cannot escape the cache folder (`:258-269`, `:340-353`, `:387-398`).
- `fetch` caps the body with `take(limit + 1)` and rejects over-limit results
  (`:194-214`).
- The neural digest is checked when the API supplies one (`:318-323`).

### D10 — the 120 s timeout is the practical download limit (Medium)

`ureq::AgentBuilder::timeout(120s)` (`:196-198`) covers the whole call including the
body. The `nvngx_dlssnr` archive is 116,658,260 bytes; 120 s requires about 7.8 Mbps of
sustained throughput just to finish, before TLS and redirect overhead. A 5–7 Mbps
connection fails the runtime download every time, halfway through. The neural archive
is 130 MB, same problem. The UI labels ("Downloading 130 MB…", `Dlss.tsx:235`) suggest
the size is known; the timeout does not reflect it. Use a longer overall limit or a
per-read timeout, and surface a resumable or retryable error.

### D11 — neural is an unpinned moving target (Medium)

`fetch_neural` asks `/releases/latest` (`:300-304`) and takes the first `.zip` asset
(`:308-312`). Today that is `OptiScaler-NR-v0.8.93.zip` with an API digest. The release
metadata marks the tag non-immutable, and the code does not pin the tag, the asset name,
the size or a hash of its own. The UI sentence "verified against the published digest"
is true only while GitHub supplies `digest`; the `if let Some(digest)` skips verification
otherwise (`:318-323`). Pin a version and a hash in this file the way the feeder and the
runtimes are pinned, and fail when the digest is absent.

### D12 — the extracted cache is trusted afterwards (Medium)

The hash proves the bytes that were downloaded at the moment of download. `install`
later copies `feeder/dlss5-feed.addon64`, `feeder/DLSS5_Feed.fx`,
`neural/OptiScaler.dll` and `files/nvngx_dlss*.dll` with no re-check
(`:614-663`). A modified `%LOCALAPPDATA%\PrismShade\dlss5` cache is installed as-is.
That is a same-user boundary, so the practical threat is low, but the comments claim a
pinned supply chain (`:10-13`) that the install step does not enforce. Keep per-file
hashes next to the pins and check before copy, or re-verify the zips at install.

### Smaller observations

- `download_runtimes` extracts only the exact basename and breaks after the first match
  (`:380-399`); duplicate entries in a malicious zip are harmless.
- `add_runtimes` trusts the file picker, copies only the two known names and requires at
  least one (`:409-431`). Fine.
- `download()` fetches only the feeder; runtimes and neural remain separate actions
  (`:819-827`). The page reflects that.
- `fetch_neural` writes the zip before extracting (`:325-331`); a failed extraction
  leaves a valid cached zip but no `OptiScaler.dll`, and the next click re-downloads
  rather than reusing the zip.
- The runtime archive layout was not independently listed; only the release-level
  digests were confirmed. The ignored `live_runtime_download_matches_its_pins` test
  covers extraction when run.

---

## 3. Journal and restore

### Shape

`Journal` is a pretty-printed JSON list of `{ target, backup }` under
`%LOCALAPPDATA%\PrismShade\dlss5\journal.json` (`:83-92`, `:435-473`). Targets are
absolute paths in the kit; backups are `backup/<index>-<name>`. `remember` dedupes by
target and snapshots the file before the write. `remove` walks the list in reverse,
copies a backup back when there is one, deletes the target otherwise, then deletes the
journal, state and backup folder (`:681-701`).

### D3 — `remember` fails open (High)

`:456-469` returns early, without adding an entry, when `create_dir_all` or the backup
copy fails. `copy_journaled` and `patch_ini` do not inspect that outcome and write the
target anyway (`:475-485`, `:529-534`). A full disk, a locked file or an ACL failure
therefore overwrites a file with no backup and no journal entry, and Remove can never
restore it. This is the one path that turns "remove puts the kit back" into a false
statement. Make `remember` return `Result` and refuse the write when it fails.

### D4 — the journal is not durable during install (High)

`install` loads the journal, performs every copy, and saves only at `:665`, with two
more load/save cycles for `ReShade.ini` and the preset. If the process is killed, or any
copy after the first returns `Err`, the journal on disk does not list the files already
written. In a persistent folder install the next install runs `remember` again, sees the
DLSS DLL present, and backs that DLL up as if it were the user's original. Remove then
"restores" the DLSS file it was supposed to delete.

The bundled build mitigates this because `payload::discard` wipes the kit at exit
(`lib.rs:681-690`), but a crash, a failed discard or the documented "kit beside the exe"
development shape exposes it directly. Save after each journaled write, and write the
journal via temp file + rename.

### D2 — `remove` destroys the record even when restore fails (High)

`:685-700` ignores `fs::copy` and `fs::remove_file` results, then unconditionally
deletes `journal.json`, `state.json` and the whole `backup` folder. A DLL still mapped
into a running overlay, a read-only file or an antivirus lock turns into: file remains,
backup gone, state gone, no way to retry or even know which targets failed. `remove`
returns `Ok(status)` regardless.

Correct shape: attempt every entry, collect failures, keep the journal and only the
backups for failed entries, delete the rest, and return the failure list. State should
be removed only after all targets are restored.

### D7 — load and save are error-blind and non-atomic (Medium)

`load` turns any read or parse error into `Journal::default()` (`:436-441`). `save`
ignores both serialisation and write errors (`:443-448`), writing in place with no
flush, temp file or rename. A torn write at exit, a hand edit or a disk-full condition
produces a journal that parses to empty; the next Remove silently does nothing, then
deletes the journal and state anyway. Keep a `.bak`, write atomically, and distinguish
"no journal" from "journal unreadable" — the second must not be treated as empty.

### D19 — dropped entries leak backups and names can collide (Low)

`drop_journaled` removes the entry but leaves `backup/<n>-<name>` on disk
(`:591-605`). Backup names are `format!("{}-{}", entries.len(), file_name)` (`:461`);
after a drop, a later entry can reuse the same index and, for the same basename, the
same backup path. That path is then overwritten with whatever the target holds at that
moment, which may itself be a DLSS file. Use a monotonic id or a hash of the target, and
delete the backup when the entry is dropped.

### D20 — journal targets are trusted absolute paths (Low)

Remove will copy or delete any absolute path listed in the JSON. The file is in the
user's own `%LOCALAPPDATA%`, so a local attacker who can edit it can already write those
paths; this is hardening, not a boundary break. Still: refuse targets outside the
current kit (and outside known files under the downloads root) before acting.

### D9 — a restore is a snapshot, not a merge (Low/Medium)

Because `remember` dedupes by target, Remove restores the file as it was at first
install, not as it was immediately before removal. ReShade rewrites `ReShade.ini` (window
state, effect cache) and the preset at exit; any post-install changes are discarded by
Remove. In the bundled build the kit is ephemeral, so impact is limited to the current
session; in a folder install it can discard real preferences. Either store intent
("created" vs "replaced") and remove only the token for config files, or copy the current
file to `*.before-remove` and tell the user.

---

## 4. winmm and OptiScaler removal

The winmm diagnosis and removal are correct. `install` calls
`drop_journaled(&mut journal, &kit.join("winmm.dll"))` in both modes
(`:637`, `:649`), which restores a backup if PrismShade ever replaced a real winmm and
deletes it otherwise. The comment explaining why OptiScaler must not be named `winmm`
(`:633-636`) matches commit `e748158`.

Two surfaces were not updated with it:

- **Controller recovery** (`MSWindowsController.cpp:504-518`) still treats
  `winmm.dll` in the kit as the neural consumer and renames it to `winmm.dll.off` when
  the overlay exits non-zero within 10 s. New installs never create that file, so the
  branch is dead for them. If a user has their own `winmm.dll` in a persistent kit
  folder and the overlay crashes for an unrelated reason, the controller renames the
  user's file. Retarget the branch to `OptiScaler.dll` only if a loader is reintroduced;
  otherwise delete it.
- **In-game page** (`MSMenu.cpp:3861-3879`) prints `Neural runtime: <present winmm.dll>`
  and warns when `winmm.dll` is absent. After a correct DLSS 5 install the page therefore
  says the neural runtime is "not installed" and shows the "without them the feed runs
  plain DLAA" hint. Check `OptiScaler.dll` instead, and ideally report whether it is
  actually loaded rather than merely present.

This is D6.

---

## 5. Preset technique

`TECHNIQUE = "DLSS5_Feed@DLSS5_Feed.fx"` and `MV_DEFINITION = "DLSS5_MV_PROVIDER=5"`
(`:31-32`) match the downloaded effect: the fx declares `technique DLSS5_Feed`, and
provider 5 is the built-in estimator. The install path is sound:

- `set_technique` requires the kit preset to exist, then patches only the `Techniques=`
  line (`:544-554`, `:495-527`). The editor preserves every other entry, CRLF and line
  order, appends the token once, and removes it cleanly. Unit tests cover idempotent add
  and remove (`:863-874`).
- `ReShade.ini` gets `DLSS5_MV_PROVIDER=5` appended to `PreprocessorDefinitions` only
  when the file exists (`:667-672`), so a missing ini is not silently created.
- `status.enabled` reads the preset from disk rather than trusting state
  (`:779-787`), so the toggle reflects what ReShade will load.

Two caveats:

1. `patch_ini` reads with `read_to_string(path).unwrap_or_default()` (`:531`). A
   permission error, sharing violation or non-UTF-8 file is treated as an empty file and
   rewritten with only the edited line (D8, Medium). Distinguish `NotFound` from every
   other error, and create a file only where creation is intended.
2. The editor only matches keys at column 0. An indented `Techniques=` line would cause
   a second key to be appended at EOF. ReShade writes presets flat, so this is latent,
   not observed.

The in-game toggle uses `runtime->set_technique_state` and `mark_preset_dirty`
(`MSMenu.cpp:3850-3853`), which writes through ReShade rather than this journal. That is
fine within a session; it does mean the file content diverges from the install-time
backup described in D9.

---

## 6. Reapply and failure recovery

`reapply_if_installed` runs only inside `payload::kit()` when the payload is re-extracted
(`payload.rs:203-214`). It requires `state.json` and the reshade DLL, reads the mode and
calls `install` (`dlss5.rs:705-713`). The intended case — a new payload wipes the kit,
and the person's chosen DLSS mode comes back without asking — is implemented.

### D9 — errors are swallowed (Medium)

`let _ = install(...)`. If the feeder cache is incomplete, a runtime is missing, the
preset is absent or a copy fails, the launcher starts normally with a `state.json` that
claims an install and a kit that lacks it. The DLSS page will show "Not installed" but
no reason, and the in-game page will be hidden. There is no log line, no state flag and
no notification. Return `Result` and record/surface the failure; silently forgetting is
the one behaviour that guarantees a support ticket.

Related: `write_state` ignores its write error (`:582-587`). An install can copy
everything, then fail to persist the mode; the next update reapply is skipped and the
kit loses DLSS at exit. Treat state as part of the install transaction.

### D15 — reapply copies the runtime set on every launch (Low)

The kit is deleted at exit (`lib.rs:681-690`) and re-extracted on the next start, and
`reapply_if_installed` then copies the cached pieces back. For mode 5 that is the feeder
(0.6 MB), OptiScaler (tens of MB) and both runtimes (30 MB + 117 MB) before the window
opens, because `kit()` is called from `app_info`/`kit_status`/`kit_dir` (`lib.rs:60-69`,
`:94-107`, `:142-152`). On a HDD this is a visible startup cost every single launch. A
hard link from the cache to the kit would make it near-free on the same volume; failing
that, defer the copy until after the window is up, or stop discarding the kit.

### D16 — no serialisation (Low)

The Tauri commands run install, remove, downloads and add-files without a mutex
(`lib.rs:573-630`). The page's `busy` string prevents the common double click
(`Dlss.tsx:50-63`), but two windows, a stale page or a direct invoke can overlap a remove
with an install. The journal then loses one side's entries (last save wins), which feeds
D2/D4. One process-wide `Mutex<()>` around every dlss5 entry point is enough.

### D17 — two hand-rolled state parsers (Low)

Rust reads `state.json` by locating `"mode"`, `:` and the quoted value (`:558-580`);
C++ requires the exact substring `"mode":"dlss45"` (`MSMenu.cpp:3941-3953`). The writer
uses exactly that compact shape (`:582-587`), so today they agree — but any pretty
printer, BOM or future field breaks one side silently (Rust still parses spaced JSON;
C++ falls back to "neural"). Use `serde` on the Rust side and a tolerant parse or the
same compact contract in C++.

### Failure matrix as written

| Event | Behaviour today | Recoverable |
|---|---|---|
| Feeder hash mismatch | error, nothing written; an older bad cached zip stays | yes, retry |
| Runtime hash mismatch | error before write; earlier runtime in the pair may already be updated | yes, retry |
| Neural digest mismatch | error before zip write | yes |
| Mid-install copy error | journal not saved for earlier writes; state not written; partial files | partially, via Remove if entries were saved |
| `set_technique` error after copies | files and journal present, state absent, UI says Installed but error returned | Remove works; mode lost |
| `write_state` error | install returns success, mode lost | no automatic reapply |
| App exit while a DLL is locked | `discard` fails, kit survives; next launch reuses marker and skips reapply | files stay; manual deletion is not repaired |
| Update/extract reapply failure | ignored; state remains, files absent | no auto retry, no message |
| Corrupt journal | remove no-ops, then deletes journal/state/backups | no |
| Restore copy failure | ignored, entry discarded | no |
| Slow link | 120 s timeout, whole download discarded | yes, retry |

---

## 7. Test coverage

Present and useful:

- `is_series50` / `vendor_of` classification (`:847-861`).
- `edit_list_line` add/idempotent-add/remove with unrelated entries preserved
  (`:863-874`).
- Missing-line creation only when enabling (`:925-932`).
- Two ignored live tests: runtime pins and a full feeder download → install → remove
  round trip (`:880-923`). The round trip checks the add-on, fx, `ReShade.ini`, preset
  token and restore of an unrelated technique.

Missing, in the order the findings depend on them:

1. `remove` with one target locked or read-only: journal and backups must survive.
2. Corrupt or truncated `journal.json`: Remove must refuse rather than no-op.
3. Install with a missing runtime or neural piece: must fail before state.
4. `set_technique` failure after copies: must roll back or record a resumable install.
5. Mode switch 5 → 4.5 → 5, including the winmm/nvngx_dlssnr drops and OptiScaler.ini.
6. `remember` backup failure: the target must not be written.
7. `reapply_if_installed` failure must be visible.
8. Preset/ReShade.ini with pre-existing `PreprocessorDefinitions` and `Techniques=`
   content plus CRLF (current tests use LF and one line).

There is also no build gate that runs these tests: `tools/build-spoofed.ps1:151` only
builds `payload_crypt`; no script invokes `cargo test`.

---

## 8. What is right and should not be rewritten

- The winmm removal itself is the correct fix for the doubled UI. The gap is only that
  the replacement loader does not exist yet, and the UI does not say so.
- Feeder and runtime pins are current and independently verified against the upstream
  release metadata; the feeder zip's internal layout matches the extractor.
- All three extractors use `enclosed_name()` and fixed target names.
- Downloads fail closed on hash mismatch before writing the archive.
- `status` derives `installed` and `enabled` from disk, not from the state file, so the
  page cannot claim an install whose files are gone.
- Journal restore is reverse order; the basic restore idea and per-game download cache
  are the right shape.
- Nothing third-party is bundled: the comment at the top of `dlss5.rs` matches what the
  code does.
- The 4.5/5 mode split, its state persistence and the RTX 50 warning routing are a
  sensible product shape; the issue is honesty about what mode 5 can run, not the split.

---

## 9. Priority

| Order | Fix | Effort |
|---|---|---|
| 1 | Make Remove transactional: collect failures, keep journal/backups for failed entries, return the list (D2) | small, one function |
| 2 | Make `remember` fallible and stop the write on a failed backup (D3) | small |
| 3 | Save the journal after each write; atomic temp+rename (D4, D7) | small |
| 4 | Validate the required piece set per mode before writing; roll back or record a resumable install (D5) | small |
| 5 | Expose "neural consumer not loaded" in status/UI, or hold mode 5 back until a loader exists (D1) | one field + wording |
| 6 | Point the in-game page and controller at `OptiScaler.dll`; delete the winmm recovery branch (D6) | small |
| 7 | Stop swallowing reapply and state-write errors (D9) | small |
| 8 | Distinguish read errors from absence in `patch_ini` (D8) | one match |
| 9 | Lengthen/per-operation download timeouts; pin the neural tag and hash (D10, D11) | small |
| 10 | Add the failure-path tests in §7 | medium |

Items 1–5 remove the data-loss and truthfulness problems. Items 6–9 are consistency and
network hardening. The rest is polish.

Bottom line: the download pins and the preset/edit mechanics are solid, and the winmm
removal was right. The journal currently promises more than it delivers once a write
fails, and mode 5 currently promises a neural pass that nothing in the kit loads. Fix
those two and the feature is honest; the remaining findings are ordinary hardening.


---

## 17-installer

# Audit 17 — Spoofed installer: install, upgrade, uninstall

Read-only audit of `tools/spoofed-installer.nsi` and the launcher paths that touch the
same folders. Nothing was compiled, installed, upgraded or uninstalled; every claim is
static and names its file and line. NSIS page/section/uninstaller semantics are taken
from the NSIS 3 documentation, not observed on a live setup.

There is no updater and no in-app uninstaller in the launcher. "Upgrade" means running
`PrismShade-Setup.exe` again; "uninstall" means the generated `Uninstall.exe` plus the
NSIS `Uninstall` section. The launcher's only install-shaped work is unpacking its
embedded kit at each start (`payload::kit`) and deleting it at each exit
(`payload::discard`), which is why its paths matter to this audit.

## Scope

| Area | Files | Lines |
|---|---|---|
| Setup / uninstaller | `tools/spoofed-installer.nsi` | 336 |
| Payload extract, adopt, discard | `launcher/src-tauri/src/payload.rs` | 542 |
| Launch order, exit hook, kit lookup | `launcher/src-tauri/src/main.rs`, `lib.rs` | 19 / 692 |
| Elevation | `launcher/src-tauri/src/elevation.rs` | 68 |
| Kit contents and child processes | `control.rs`, `depth.rs`, `processes.rs`, `kit.rs` | 127 / 232 / 228 / 200 |
| User effects, presets, DLSS, offsets | `shaders.rs`, `dlss5.rs`, `offsets.rs`, `captures.rs` | 24 k / 32 k / 9.5 k / 10 k |
| Native per-user paths | `windows/controller/MSWindowsController.cpp` | — |
| What the setup actually contains | `tools/build-spoofed.ps1`, `windows/CMakeLists.txt`, `tauri.conf.json` | — |

Not examined: the live payload archive (encrypted, never unpacked), an installed copy on
disk, NSIS-generated uninstaller bytes, the WebView2 profile, multi-user elevation.
Claims that depend on those are marked **verify**.

## Where each folder is owned and removed

| Path | Written by | Deleted by |
|---|---|---|
| `%ProgramFiles%\PrismShade` | setup `File` (`nsi:247-259`) | setup pre-clean (`nsi:239`), uninstaller (`nsi:302-304`) |
| `%LOCALAPPDATA%\PrismShade\kit` | launcher extract (`payload.rs:203-214`) | launcher exit (`payload.rs:155-164`), setup (`nsi:238,242`), uninstaller (`nsi:331`) |
| `...\pending-effects` | setup stage (`nsi:207-213`) | setup stage next run (`nsi:209`), launcher adopt (`payload.rs:304`), uninstaller (`nsi:317`) |
| `...\user-effects` | launcher Effects page (`shaders.rs:174-188`), controller | uninstaller only, and only when Keep is unticked (`nsi:326-328`) |
| `...\dlss5` | launcher DLSS page (`dlss5.rs:97-125`) | **never** |
| `...\cache\reshade` | controller (`MSWindowsController.cpp:365-373`) | **never** |
| `...\offsets` | launcher / injector (`offsets.rs:66-68`) | **never** |
| `...\Logs` | controller fallback log (`MSWindowsController.cpp:1173`) | uninstaller only (`nsi:332`); survives upgrades |
| `%APPDATA%\<identifier>\Settings.json` | launcher (`lib.rs:34-42`) | **never** |
| `%USERPROFILE%\Documents\PrismShade Effects` | uninstaller backup (`nsi:192-201`) | never (intended) |
| `%USERPROFILE%\Videos\PrismShade Captures` | launcher (`captures.rs:27-30`) | never (user content) |

`%LOCALAPPDATA%` is used throughout because the kit and effects are per-user; the setup
and uninstaller are per-machine and elevated (`nsi:46-48`). The two contexts are mixed,
which is the root of several findings below.

## Ranked summary

| # | Sev | Finding |
|---|---|---|
| A1 | High | In-game presets and ReShade settings live in the kit and are lost on every start and every upgrade; the kit is re-extracted even after a clean exit |
| A2 | High | Uninstall backup ignores `xcopy` failure, writes "kept this copy", then deletes `user-effects` |
| A3 | High | `stage_effects` deletes the previous `pending-effects` before staging; effects from an upgrade that was never launched are destroyed |
| B1 | High | The elevated launcher runs the kit from user-writable `%LOCALAPPDATA%`; files are not verified after extraction |
| C1 | High | The installer kills names the merged kit does not ship and never kills the names it does; a locked kit breaks the next launch |
| C2 | High | `taskkill /IM eurotrucks2.exe /F` kills the actual Euro Truck Simulator 2 game |
| C3 | High | The installer never stops the client; a mapped add-on or runtime DLL blocks the kit delete |
| C4 | High | The uninstaller kills nothing and deletes the registry anyway; uninstall while running leaves an orphan folder with no uninstall entry |
| C5 | High | Pre-clean deletes the old program folder before the new exe is proven writable; a failed `File` leaves no install and a dead uninstall entry |
| D1 | High | Every kit delete is fire-and-forget; the "stale kit" failure the section exists to prevent returns silently |
| A4 | Med | Multiple uninstalls overwrite the same Documents snapshot; the note is rewritten each time |
| A5 | Med | The effects page counts only `*.fx`; when it is skipped the backup still runs by default, and the user is never offered Keep-off |
| A6 | Med | A portable or unregistered kit is deleted with no staging |
| A7 | Med | Adoption identifies shipped files by basename; same-named user files are skipped and then deleted |
| B2 | Med | Over-the-shoulder elevation resolves `$DOCUMENTS`, `$LOCALAPPDATA`, Start Menu and Desktop to the administrator's profile |
| B3 | Med | Every app launch prompts for UAC; a standard user cannot use the installed app |
| C6 | Med | `$0` from `InstallLocation` is deleted recursively with no validation |
| C7 | Med | Kill and delete results are ignored, with a fixed 700 ms wait and no verification |
| D2 | Med | `Silent` success is reported even when `WriteUninstaller`, shortcuts or registry writes fail |
| D3 | Med | Upgrade does not remove the controller's fallback `Logs` folder |
| E1 | Med | The distribution omits helper exes the launcher still calls (`prismshade-injector.exe`, `prismshade-render.exe`, `injector.exe`) |
| E2 | Med | Process detection and the installer kill list are keyed to `injector.exe`; the merged host is `PrismShadeRuntime.exe` |
| X1 | Med | Uninstall leaves up to ~420 MB of DLSS downloads, the ReShade cache, offsets, launcher settings and the WebView2 profile |
| X2 | Med | File-delete failures do not stop registry deletion, removing the only retry path |
| X3 | Med | Uninstaller `Delete`/`RMDir`/`DeleteRegKey` results are all ignored; no reboot handling |
| A8 | Low | Mirror cleanup compares namesakes, not content |
| B4 | Low | The one artifact that asks for admin is optionally unsigned |
| E3 | Low | One image plays controller, overlay and depth host; stop must be sequenced, not name-killed |
| E4 | Low | `PrismShade-LogView.exe` is built but not installed; sealed logs have no reader in the installed app |
| X4 | Low | No `SetRegView 64`; the uninstall entry lives in the 32-bit view |
| X5 | Low | Empty `%LOCALAPPDATA%\PrismShade` root, permanent Ansel copy, hard-coded version strings |
| X6 | Low | Silent uninstall keeps effects and writes no backup — intended, but undocumented for deployment |

---

## 1. Keep and backup of effects

The separation itself is right: effects, textures and licences live in
`%LOCALAPPDATA%\PrismShade\user-effects` (`shaders.rs:174-188`,
`MSWindowsController.cpp:296-303`), and neither the setup nor the launcher deletes that
folder on upgrade. The defects are in what else is treated as disposable, and in what
happens when a copy fails.

### A1 — Presets and ReShade settings live in the kit and do not survive (High)

The ReShade preset is `PrismShadePreset.ini` in the kit. The controller creates it there
when missing (`MSWindowsController.cpp:288-294`), `ReShade.ini` names it relatively
(`PresetPath=.\PrismShadePreset.ini`, kit fixture `dlss5.rs:901-905`), and the in-game
menu saves parameter changes and **Save preset as** into the current preset's parent
folder, which is the kit (`MSMenu.cpp:561-569`, `946-970`).

The kit is then removed on two independent paths:

- every install/upgrade: `nsi:238` (registered) and `nsi:242` (unregistered);
- every launcher exit: `lib.rs:681-690` calls `payload::discard`, which removes the kit
  (`payload.rs:155-164`).

Even a crash-restart does not preserve it, because the reuse check requires
`kit\injector.exe` (`payload.rs:197`) and the merged kit never ships that file
(`build-spoofed.ps1:213-230`, `276`). So `payload::kit` takes the wipe-and-extract branch
(`payload.rs:203-212`) on every start.

Consequence: effects are kept, but the look is not. Technique selection and order, every
tuned parameter, every saved look under the kit's preset folder, and the user's
`ReShade.ini` edits are gone at the next launcher start, long before an uninstaller could
back them up. This contradicts `docs/open-issues.md:139-140` ("nothing in [the kit]
belongs to the person").

Fix: give presets and the user-tunable part of `ReShade.ini` a per-user home beside
`user-effects` (for example `%LOCALAPPDATA%\PrismShade\preset`), point `PresetPath` at
it, and seed it once from the shipped default. Change the reuse marker to a file the
merged kit actually ships (`PrismShadeRuntime.exe` or the DLL) or to a manifest, so a
normal restart does not re-extract. Treat the kit as disposable only for files the
payload owns.

### A2 — The backup result is ignored, then the source is deleted (High)

`backup_effects` runs `xcopy`, pops the exit code into `$0` and never reads it
(`nsi:192-195`). It then opens `where-this-came-from.txt` and writes "PrismShade kept
this copy" regardless of whether anything was copied (`nsi:196-200`). In the uninstall
section the call is followed by `RMDir /r "$LOCALAPPDATA\PrismShade\user-effects"`
whenever Keep is unticked (`nsi:322-328`).

Failure modes that reach the delete: destination full, a file open in another program,
a path over 260 characters, OneDrive placeholder errors, permissions on Documents,
`xcopy` returning 4/5 for locked files. `xcopy` copies what it can and returns non-zero;
the uninstaller still deletes the source. A user who ticked "Save a backup" can end with
a partial copy and no originals.

Fix: capture the exit code and require zero; on failure, either abort the deletion with a
message naming the files, or move (not copy-then-delete) each file and only delete the
source tree after a byte/entry count matches. Never write the note before the copy has
been proven.

### A3 — `pending-effects` is deleted before it is merged (High)

`stage_effects` begins with `RMDir /r "$LOCALAPPDATA\PrismShade\pending-effects"`
(`nsi:209`) and only then moves the current kit's library into it (`nsi:210`). The only
consumer is the launcher's `adopt_user_effects`, which harvests pending on the first
start of the new build and then deletes it (`payload.rs:276-307`).

If the person runs two upgrades without launching between them — or the first upgrade
fails after staging but before the app is usable (`nsi:249-257`) — the second run's
`RMDir /r` destroys the previous run's staged library. Those files came out of the old
kit and were never copied anywhere else; they are the hand-installed effects the staging
exists to save.

Fix: fold pending into `user-effects` (or a dated backup) before touching it, or refuse
to stage when pending is non-empty and the launcher has not adopted it. `RMDir /r` of the
only copy is the wrong first step.

### A4 — The backup is a single mutable folder (Med)

`backup_effects` always targets `$DOCUMENTS\PrismShade Effects` and `xcopy /E /I /Y`
overwrites same-named files without prompting (`nsi:193`). The origin note is opened `w`
(`nsi:196`). A second uninstall, or an uninstall after a reinstall with newer effects,
replaces the previous snapshot silently; the older state is unrecoverable.

Fix: write `PrismShade Effects <yyyy-mm-dd hh-mm-ss>` once per run, or keep the newest N
and never overwrite an existing non-empty folder.

### A5 — The page counts only `*.fx`, but the backup default is on (Med)

The count runs `dir /s /b ...\*.fx` (`nsi:140`). A folder holding only `.fxh`, textures,
licences or presets reports 0 and the page aborts (`nsi:155-157`). In a non-silent
uninstall `un.onInit` has already set `UnBackupEffects` to 1 (`nsi:127-136`), and the
uninstall section calls the backup whenever `user-effects\*.*` exists (`nsi:322-325`).
So a user who never saw the page can still get a large silent copy into Documents; and
a user whose effects are textures only is never offered Keep-off.

Related: with the page shown, the backup is written even when Keep is left ticked, so
every default uninstall duplicates the whole library.

Fix: count all files, not `*.fx`; set the backup default to 0 and only enable it when the
page was actually shown and ticked; skip the copy when Keep is ticked and the source is
not being removed.

### A6 — Portable and unregistered kits are deleted without staging (Med)

Staging runs only inside `ReadRegStr ... InstallLocation != ""` (`nsi:226-235`). Every
other case falls to the `Else`, which deletes the kit directly (`nsi:240-243`). A person
who used the portable folder build and then installs the setup for the first time loses
any file they added to that kit under `reshade-shaders` — including anything the Effects
page's "open folder" route put there by hand — with no move and no backup.

Fix: run the staging step whenever `kit\reshade-shaders` exists, independent of the
registry. The registry should decide where the program folder is, not whether user files
are preserved.

### A7 — Adoption matches by basename (Med)

`adopt_user_effects` builds a set of lowercase **basenames** from the payload
(`payload.rs:281-291`) and `harvest` skips any file whose basename is in that set
(`payload.rs:398-401`). A person's edited `CAS.fx`, or a custom variant that reuses a
shipped name, is treated as shipped, left in `pending-effects`, and then deleted with the
folder (`payload.rs:303-304`). Separately, when the destination already has the same
relative path, harvest leaves the incoming file behind and pending is still deleted
(`payload.rs:416-419`), so the newer staged copy is dropped without a word.

Fix: match on relative path plus content hash (or at least relative path), and account
for every entry before removing pending; move skipped collisions to a `Conflicts`
subfolder instead of discarding them.

### A8 — Mirror cleanup is name-based (Low)

`discard_mirror_copies` deletes `Shaders\User` or `Textures\User` when every file under
it has a namesake beside it (`payload.rs:313-359`). It never compares content, so an
edited file in the mirror whose original was not edited is removed. The mirror is
regenerated by the controller each session, so the practical loss is small, but the
predicate should be "identical" rather than "exists".

---

## 2. UAC and the privilege boundary

The setup is per-machine and requests admin (`nsi:46-48`); the app is installed under
`%ProgramFiles%` (`nsi:247-249`) but extracts and executes its kit under the user's
`%LOCALAPPDATA%` while elevated. That split is the main security and usability cost.

### B1 — Elevated execution from a user-writable folder (High)

Launch order: `main.rs:16-18` → `lib.rs:30-32` → `elevation.rs:33-67` re-launches the
same exe with `runas`, then the launcher unpacks the payload to
`%LOCALAPPDATA%\PrismShade\kit` (`payload.rs:146-149`, `184-215`) and spawns
`PrismShadeRuntime.exe` from there (`control.rs:13-38`, `depth.rs:122-153`). The reuse
check trusts a marker that hashes the payload, not the files on disk (`payload.rs:196-201`).

Any process running as the same user can write to that folder. It cannot replace the
first running copy (the image is locked), but it can replace DLLs/add-on files that are
loaded later in the session, and it can win the extraction-to-spawn window; the elevated
process then consumes attacker-controlled bytes. That is a standard-user-to-admin
boundary bypass on a machine where the user accepts the UAC prompt.

Fix, in preference order: hash and verify every extracted file against a signed manifest
before any use; or unpack to a machine folder with an admin-only ACL and keep only game
readable copies per-user; or stop elevating the whole launcher and elevate only the
operations that need it (the depth host / loader) behind a narrow, verified helper.

### B2 — Over-the-shoulder elevation writes the wrong profile (Med)

NSIS defaults to the current-user shell context. Under admin credentials entered for a
different account, `$LOCALAPPDATA`, `$DOCUMENTS`, `$SMPROGRAMS` and `$DESKTOP` resolve to
the administrator's profile (`nsi:140`, `193`, `261-263`, `278`). The shortcuts then land
on the admin's Start Menu and Desktop, the backup lands in the admin's Documents, and the
uninstaller's Keep/backup/delete decisions apply to the admin's `user-effects` while the
real user's folder is untouched. Same-account consent elevation is unaffected.

Fix: use `SetShellVarContext all` for shortcuts, and resolve per-user folders from the
interactive session token (`WTSQueryUserToken` + `SHGetKnownFolderPath`), or make the
install per-user and drop the admin requirement for the app itself.

### B3 — Every launch asks for UAC (Med)

`elevation.rs:33-67` runs on every start. A standard user without admin credentials
cannot get past it; declining leaves "everything that does not need a handle to another
process" working (`elevation.rs:29-32`), which is a degraded app with a kit that cannot
inject or read depth. The finish-page run is already elevated (`nsi:118-121`), so the
first launch hides the cost until the second.

Fix: split the privileged piece out; keep the window and kit extraction unelevated. If
that is not possible, state the admin requirement in the installer, not at each start.

### B4 — The admin-requesting artifact is optionally unsigned (Low)

`build-spoofed.ps1:36-38` makes signing optional and only fails when signing was
requested (`63-76`, `505-508`). The setup's manifest asks for admin (`nsi:48`), so an
unsigned release produces SmartScreen and "Unknown publisher" on exactly the file where
the user is being trained to click Yes.

Fix: refuse a release build of `PrismShade-Setup.exe` without a valid signature.

### B5 — The uninstaller inherits admin (Low)

The generated uninstaller keeps `RequestExecutionLevel admin`, so the same profile
assumption as B2 applies, and a UAC prompt appears for an operation that mostly touches
the current user's data. Acceptable if B2 is fixed; otherwise document it.

---

## 3. File locks and process shutdown

The setup's whole stale-kit fix rests on being able to delete `%LOCALAPPDATA%\PrismShade\kit`
before laying down the new build (`nsi:215-244`). The kill list does not match what the
merged build runs.

### C1 — The kill list and the shipped kit disagree (High)

The setup kills `PrismShade.exe`, `eurotrucks2.exe`, `injector.exe` and
`prismshade-injector.exe` (`nsi:224-233`). The spoofed kit staged by
`build-spoofed.ps1` contains none of the last three: its wanted list is
`213-230`, and the merged image is copied as `PrismShadeRuntime.exe` (`276`). The launcher
starts that image as the controller (`control.rs:14`), the overlay (`control.rs:46-52`,
`--overlay`) and the depth host (`depth.rs:11`, `123`, `161`). So the installer kills the
launcher and then deletes the kit **while every real process is still running from it**.

`RMDir /r` has no result check (`nsi:238`, `242`) and no retry. Whatever is locked
survives; the new launcher then calls `payload::kit`, which tries `remove_dir_all` and
`extract` into the same folder (`payload.rs:203-212`). `File::create` on a locked
`PrismShade.addon`, `PrismShadeRuntime.dll` or `dxgi.dll` fails (`payload.rs:435-449`),
`kit()` returns `None`, and the window falls back to the stored folder or the error
"Choose the kit folder first." (`lib.rs:60-69`). The setup reported success.

Fix: stop the session through the app's own route (the controller already has a
`--uninstall`/stop handshake, `MSWindowsController.cpp:1221-1226`), then kill any surviving
`PrismShadeRuntime.exe` and `overlay.exe` by full path under the kit, poll until the files
are unlocked, and only then delete. Verify the delete.

### C2 — `eurotrucks2.exe` is also a real game (High)

The kit's NVIDIA-named overlay uses that image name (`CMakeLists.txt:24`), so the setup
kills by image name (`nsi:228`) whenever a previous install exists. On a machine where
Euro Truck Simulator 2 is open, installing or upgrading PrismShade force-kills the game.
`injector.exe` is equally generic and can belong to unrelated software.

Fix: never kill by global image name. Resolve processes whose image path sits under the
known kit folder, or ask the running launcher/controller to stop its own children.

### C3 — The client is never stopped (High)

Roblox is not in the kill list. While a session is live, the client maps the kit's
`PrismShade.addon` and `PrismShadeRuntime.dll`; image files cannot be deleted or
overwritten while mapped. The setup deletes the kit regardless (`nsi:238`), then the next
start fails as in C1. The comment at `nsi:215-218` describes exactly this class of
failure but the implementation only handles the launcher.

Fix: detect the client (the launcher already knows the names,
`processes.rs:24-28`), ask the user to close it or offer to close it, then verify the kit
is removable before proceeding.

### C4 — Kill results are discarded and the wait is fixed (Med)

Every `taskkill` result is popped into `$1` and ignored (`nsi:224-233`); the only
synchronisation is `Sleep 700` (`nsi:234`). A process that takes longer, or refuses
because it is elevated differently, is not noticed. A silent install then proceeds to the
`File` write with the old image still mapped.

Fix: after each stop, loop (bounded, e.g. 10 × 300 ms) until the process is gone; treat
"still alive" as a failed install with a message and a non-zero exit code.

### C5 — The uninstaller kills nothing (High)

The uninstall section deletes `$INSTDIR\PrismShade.exe` first (`nsi:302`) and never stops
any process. If the launcher is open, `Delete` fails silently, `RMDir "$INSTDIR"` fails
(`nsi:304`), the kit delete fails if the runtime/game is live (`nsi:331`), and then both
registry keys are deleted anyway (`nsi:334-335`). Result: an orphan program folder and a
kit with no Add/Remove entry, so the user cannot retry the uninstall normally.

Fix: stop the session first (same as C1), verify the exe is deletable, and only then
delete the registry. If anything remains, keep the uninstall key and return a non-zero
exit code so the entry stays available.

### C6 — The old install is destroyed before the new one is proven (High)

`Before install` deletes both the old program folder and the kit (`nsi:238-239`) before
`File` writes the new exe (`nsi:249`). If that write fails (the exe re-spawned, AV lock,
disk full), the installer shows a message or sets exit code 3 and aborts (`nsi:250-258`).
At that point the old install is gone, no `Uninstall.exe` exists (it was in `$0`), and
HKLM still points at it from the previous run.

Fix: write `PrismShade.exe.new` first and replace only after it exists and its size/hash
is sane; delete the old tree after the new one is in place, or install into a versioned
folder and switch the shortcut. Do not delete the old uninstaller until the new one has
been written.

### C7 — The uninstaller ignores every deletion result (Med)

`Delete`, `RMDir` and `DeleteRegKey` in the uninstall section have no `ClearErrors` /
`${If} ${Errors}` and no `/REBOOTOK` (`nsi:301-336`). A locked file, a non-empty folder or
a permissions problem produces a silent partial uninstall and exit code 0.

Fix: check the paths that matter (`PrismShade.exe`, `$INSTDIR`, kit, registry) and set a
non-zero exit level when anything survives; use `/REBOOTOK` for files that can only go at
reboot.

---

## 4. Stale kit removal

Deleting the old kit on every install is the right intent. What is missing is proof that
it happened, and what happens when it did not.

### D1 — Kit removal is never verified (High)

Four sites delete the kit: `nsi:238`, `nsi:242`, `nsi:331`, and `payload.rs:155-164`.
None inspects the result. `payload::discard` explicitly documents the failure but returns
a bool nobody reads (`payload.rs:160-164`, `lib.rs:689`); NSIS `RMDir /r` has no check at
all.

Consequence: a locked or permission-denied kit survives an install, and the new build
either reuses nothing and fails to extract (C1), or runs beside stale files until the
next successful wipe. The "stale kit made a fresh install keep running a broken payload"
comment (`nsi:215-218`) describes the exact outcome that is still reachable.

Fix: after deletion, test for the folder; retry after a short wait; if it is still there,
rename it aside (`kit.old.<timestamp>`) and schedule removal, and fail the install with a
message rather than claim success.

### D2 — `$0` is deleted recursively without validation (Med)

`ReadRegStr $0 HKLM ... "InstallLocation"` (`nsi:226`) is passed straight to
`RMDir /r "$0"` (`nsi:239`). There is no check that `$0` contains `PrismShade.exe`,
`Uninstall.exe`, or even sits under Program Files. HKLM writes need admin, so this is not
an unprivileged attack, but a corrupt or hand-edited value (or a future bug writing a
parent path) turns an elevated installer into a recursive delete of an arbitrary
directory. `$0` is also never compared with `$INSTDIR`, so a wrong value deletes the wrong
tree while the intended one remains.

Fix: require an owned marker file in `$0` (`PrismShade.exe` plus a size/version check),
reject roots, system folders and paths that do not end in the expected folder name, and
fall back to "leave it and report" when the check fails.

### D3 — The fallback `Logs` folder survives upgrades (Med)

The controller writes under the kit when it can, and under
`%LOCALAPPDATA%\PrismShade\Logs` when it cannot (`MSWindowsController.cpp:1173`). The
uninstaller removes `Logs` (`nsi:332`); the installer does not. Old-build logs therefore
stay across every upgrade, which is both stale state and a privacy/cleanup issue when the
kit is being replaced precisely to remove old artifacts.

Fix: remove `Logs` in `Before install` as well, after the processes are stopped.

### D4 — The root folder and empty pending are left (Low)

`RMDir /r` removes the kit and Logs but never `%LOCALAPPDATA%\PrismShade` itself, and an
empty `pending-effects` can remain. Cosmetic, but it makes "is PrismShade installed?"
checks by folder unreliable.

### D5 — The payload marker never matches this kit (Low)

`payload.rs:197` requires `injector.exe` before trusting the marker; the merged kit does
not ship it (`build-spoofed.ps1:213-230`). The marker is therefore dead for the shipped
build — every start re-extracts. This is harmless for correctness only because the kit is
discarded at exit; it also makes every start pay the unpack cost and is part of A1.

---

## 5. Merged runtime and the files around it

The merged image is a deliberate packaging choice, but the installer and several launcher
paths still assume the older multi-exe kit.

### E1 — Helpers still expected, never staged (Med)

`offsets.rs:179` runs `kit\prismshade-injector.exe`; `captures.rs:169` runs
`kit\prismshade-render.exe`; the legacy controller path runs `kit\injector.exe`
(`MSWindowsController.cpp:440`); `set_kit_dir` and `kit::find_beside` require
`injector.exe` (`lib.rs:163`, `kit.rs:107-113`). The staging list
(`build-spoofed.ps1:213-230`) ships none of them — only `PrismShadeRuntime.exe` and the
DLLs. In an installed spoofed build, **Update offsets** and **Render take** therefore fail
with "not in the kit folder"; the legacy `run_entry` path is also unavailable.

Fix: either stage those executables or route both features through the merged runtime's
roles. If they are intentionally gone, remove the calls and their UI rather than shipping
buttons that always error.

### E2 — Process identity is still the old name (Med)

`processes.rs:115` and `148-172` treat `injector.exe` as the running controller. The
merged host is `PrismShadeRuntime.exe`, so `running.injector` is never true in this kit;
`start_session` therefore takes the "no controller" branch and spawns another watcher on
every Start (`lib.rs:256-265`), and `session_status` filters the reading out on the same
flag (`lib.rs:198`). The installer's kill list inherits the same stale assumption (C1).

Fix: one shared table of image names per build, or identify the controller by its window
class / control pipe rather than image name.

### E3 — One image, three roles (Low for install, important for stop)

Killing `PrismShadeRuntime.exe` by name would take the controller, overlay and depth host
at once, which is fine at uninstall but not during a session. The stop path must be
sequenced (`WM_CLOSE`/control pipe first, kill second), as `control::stop_session` already
does for its windows (`control.rs:70-101`). Reuse that rather than adding more taskkill
lines.

### E4 — Log viewer is not installed (Low)

`PrismShade-LogView.exe` is built and copied beside the setup
(`build-spoofed.ps1:413-420`) but the setup installs only `SOURCE_EXE` (`nsi:249`). The
controller seals logs with a per-build key (`MSWindowsController.cpp:1154-1159`), so the
installed app has logs no installed tool can read. Either install the viewer with the app
(or a Start Menu entry) or drop the "reader" claim from the distribution.

---

## 6. Uninstall completeness

The uninstall section removes the exe, `Uninstall.exe`, program folder (if empty),
shortcuts, desktop shortcut, pending-effects merge, optionally `user-effects`, the kit,
`Logs`, and both registry keys (`nsi:301-336`). What it does not remove is substantial.

### X1 — User data left behind, some of it large (Med)

- `%LOCALAPPDATA%\PrismShade\dlss5` — feeder, neural runtime, `files`, `backup`,
  `journal.json`; the download cap alone is 420 MB (`dlss5.rs:25-35`, `97-125`).
- `%LOCALAPPDATA%\PrismShade\cache\reshade` — compiled effect cache
  (`MSWindowsController.cpp:364-373`).
- `%LOCALAPPDATA%\PrismShade\offsets` — cached offset dumps (`offsets.rs:66-68`).
- `%APPDATA%\io.github.prism-shader.prismshade-windows\Settings.json`
  (`lib.rs:34-42`, identifier `tauri.conf.json:4`) and the WebView2 profile under the same
  identifier (**verify the exact folder on a live install**).
- An empty `%LOCALAPPDATA%\PrismShade` root.

The uninstaller's own copy (Documents) and captures are user content and should stay.
Ansel's 44 MB is deliberately permanent (`nsi:281-291`) but has no manifest, so it cannot
be removed later without guesswork.

Fix: extend the uninstaller's Keep decision to the per-user tool data (or add a second
page), delete `dlss5`, `cache`, `offsets` and the settings folder, then remove the root if
empty. Add an `EstimatedSize` value so Add/Remove reflects the real footprint.

### X2 — The registry is deleted after a failed file delete (Med)

`DeleteRegKey` runs unconditionally (`nsi:334-335`), so a failed exe/kit delete leaves
files but removes the only supported way to retry. This is the same event as C5; the
registry ordering is the specific fix: delete the keys only when the paths they describe
are gone, otherwise keep the entry and report the failure.

### X3 — Install/uninstall success is partly unchecked (Med)

The install checks only the main `File` write (`nsi:248-258`). `WriteUninstaller`
(`nsi:259`), `CreateDirectory`/`CreateShortCut` (`nsi:261-263`) and all registry writes
(`nsi:265-274`) are unchecked. A silent install can exit 0 with no uninstaller and no
Add/Remove entry. The uninstaller checks nothing at all (C7).

Fix: wrap each of those in `ClearErrors` / `${If} ${Errors}` and set a non-zero error
level with a rollback (or at least a clear failure) when the uninstaller or the ARP entry
did not land.

### X4 — Registry view is not pinned (Low)

A 32-bit NSIS installer without `SetRegView 64` writes
`HKLM\Software\WOW6432Node\...\Uninstall\PrismShade` and `WOW6432Node\Software\PrismShade`
(`nsi:265-274`, `334-335`). Apps & Features still lists it, but 64-bit registry tooling
and any other installer that writes the 64-bit view will not see the same entry/install
dir. Pin the view explicitly (and keep `InstallDirRegKey` in the same view).

### X5 — Small leftovers (Low)

Empty root folder (D4); `VERSION`/`VIProductVersion` hard-coded `0.1.0` while
`tauri.conf.json`/`Cargo.toml` can move independently (`nsi:32`, `52-55`), so
`DisplayVersion` can be wrong; desktop/Start Menu shortcuts of a *different* elevating
account are not cleaned (B2).

### X6 — Silent uninstall semantics (Low, document)

`/S` keeps `user-effects` and writes no backup (`nsi:127-136`, `322-328`). That is a
reasonable safe default, but managed deployment scripts should be told, because "silent
uninstall" usually means "remove everything".

---

## 7. What is right

- `user-effects` is outside the kit and outside every wipe; the design goal is correct
  even though the preset half is missing (A1).
- Adoption runs on the first start after an upgrade and handles both the fresh kit and
  the installer's staging folder (`payload.rs:276-307`).
- The rejection of the controller's own mirror is thoughtful; without it the library
  doubled on every upgrade (`payload.rs:309-360`, test `514-535`).
- The payload version/nonce/tag and the head/tail signature are sound enough for identity
  (`payload.rs:19-66`, `228-246`); the gap is verifying extracted files (B1), not the
  archive.
- The uninstaller's default is non-destructive: keep effects, backup before delete, and
  silent runs keep them too (`nsi:127-136`). The defects are in failure handling, not
  intent.
- Ansel is additive and never overwrites NVIDIA's files (`nsi:284-291`).

## 8. Fix order

1. Stop the real processes before touching the kit, by path, and verify the delete
   (C1–C3, D1). This is the upgrade break users will actually hit.
2. Check the backup and merge results before deleting anything (A2, A3). This is the
   data loss that cannot be undone.
3. Move presets and user `ReShade.ini` state out of the kit, and fix the reuse marker
   (A1, D5). This is the loss users hit every day without noticing the cause.
4. Make the uninstaller stop, verify and only then deregister (C5, X2, X3).
5. Verify extracted files or stop elevating the kit (B1), and split the privilege so
   launch does not prompt (B3).
6. Delete the per-user tool data on uninstall and add `EstimatedSize` (X1).
7. Stage by existence, not registry, and validate `$0` (A6, D2).

## 9. What was not checked

- No NSIS build, no install/upgrade/uninstall run, no VM snapshot, no clean-machine test.
- No inspection of the generated `Uninstall.exe` bytes or its UAC manifest; inheritance
  from `RequestExecutionLevel admin` is assumed from NSIS behaviour.
- The payload archive was not decrypted or listed; kit contents are taken from
  `build-spoofed.ps1`'s staging list.
- No live check of WebView2 profile location, Documents redirection (OneDrive), or
  over-the-shoulder elevation (B2 is code-derived).
- No AV/SmartScreen test, no signature verification, no multi-user test.
- The native controller's preset paths were read at `MSWindowsController.cpp:286-373`
  and `MSMenu.cpp:377-380`, `561-569`, `946-970`; the in-game menu was not exercised.


---

## 19-security

# 19 — Security audit: trust boundaries, injection privileges, path handling, ACLs, memory safety

**Date:** 2026-11-23
**Scope:** C:\Users\Kai\Windows-prism-shade at `6bcf557` (190 dirty working-tree entries)
**Mode:** read-only static review. No code changed, nothing compiled or executed.
**Focus requested:** client data, kit files, logs, payload; injection privileges; path handling; ACLs; memory safety in new code (VM `Load8`, packer consumers); DoS via malformed files.

**Limits of this audit.** Static reading only. Claims marked *verify* need a run on a machine before they are treated as facts. The manual mapper's evasion properties against Hyperion were not re-tested; only its parsing and memory safety were reviewed. `windows/addon/MSEffectFiles.cpp` and the ReShade shader pipeline were read only at the call sites named below, not line by line.

---

## Summary

| # | Severity | Finding | Where |
|---|----------|---------|-------|
| 1 | Critical | VM step budget is far too small: `fingerprint()` cannot hash 256 bytes, so the spoofed build's own integrity gate fails and it exits at startup | `windows/hardening/MSVirtualMachine.cpp:112`, `windows/hardening/MSSpoof.cpp:128,503` |
| 2 | Critical | Self-signed code-signing key committed to the repo, with a known password, and a script that installs it into `LocalMachine\Root` + `TrustedPublisher` | `build-signing.pfx`, `sign-fresh.ps1` |
| 3 | Critical | Kernel driver source does not compile: nested function definition plus a duplicate `psd_dispatch_ioctl`. Any `.sys` in the tree cannot be reproduced from source | `windows/driver/psdrv.c:110-123` |
| 4 | High | The launcher elevates first and then executes/consumes user-writable state (kit dir, `Settings.json`, `journal.json`, kit `ReShade.ini`, payload marker). Medium-integrity → high-integrity escalation path | `elevation.rs`, `control.rs`, `payload.rs`, `dlss5.rs`, `shaders.rs`, `roblox.rs` |
| 5 | High | Manual-map image build trusts `SizeOfHeaders` against a `SizeOfImage`-sized buffer: heap overflow on a crafted PE | `windows/loaders/MSManualMap.cpp:3173-3189` |
| 6 | High | Import resolution walks the import directory and thunk arrays with no upper bound: OOB read and OOB IAT write on a crafted PE | `windows/loaders/MSManualMap.cpp:552-588` |
| 7 | Medium | `dlss5::remove()` deletes/copies arbitrary absolute paths named by `%LOCALAPPDATA%\PrismShade\dlss5\journal.json`, in an elevated process | `launcher/src-tauri/src/dlss5.rs:591-605, 681-701` |
| 8 | Medium | Shader install can write the preset to any absolute `PresetPath=` found in a user-writable kit `ReShade.ini` | `launcher/src-tauri/src/shaders.rs:193-209, 259-283` |
| 9 | Medium | Malformed `depth.bin` header sizes drive unchecked allocations in the renderer (crash/DoS) | `windows/render/MSRendererMain.cpp:420-426`, `MSDepthCodec.cpp:228,235` |
| 10 | Medium | Payload zip extraction has no uncompressed-size or entry-count cap (disk-fill / zip bomb), and the in-place kit marker is trusted from a user-writable folder | `launcher/src-tauri/src/payload.rs:193-217, 430-461` |
| 11 | Medium | Neural runtime is fetched from a third-party GitHub release and verified only against that release's own digest — no pinned hash | `launcher/src-tauri/src/dlss5.rs:296-327` |
| 12 | Low | `%TEMP%\prismshade-bridge-<pid>.txt` is trusted as a pointer/size into the client | `windows/overlay/MSOverlayFeed.cpp:285-307` |
| 13 | Low | Elevated relaunch re-quotes its own arguments without escaping embedded quotes | `launcher/src-tauri/src/elevation.rs:20-27` |
| 14 | Low | Injector `launchsection` concatenates extra arguments into an unquoted command line | `windows/loaders/MSWindowsInjector.cpp:741-751` |
| 15 | Low | Log seal is AES-CBC with no MAC: tamperable without detection | `windows/platform/MSLogCrypto.cpp:136-194` |
| 16 | Low | VM fault state is a process-global, non-atomic `Fault` | `windows/hardening/MSVirtualMachine.cpp:45-49` |
| 17 | Verify | Release build must carry `--features custom-protocol`, or the window loads `http://localhost:1422` and that page gets IPC | `launcher/src-tauri/Cargo.toml:16-17`, `tauri.conf.json:9` |

Positives worth keeping in the record: the control pipe's DACL and peer checks are correct (finding P1 below); zip entry names are validated in both `shaders.rs` and `payload.rs`; `roblox::allowed()` canonicalises and shape-checks before spawning; the VM's `Load8` window check is sound (P2); recordings and collection archives are bounded.

---

## 1. Critical — the VM's step budget makes the spoofed build refuse itself at startup

`MSVirtualMachine.cpp:112`:

```cpp
const std::uint64_t budget = static_cast<std::uint64_t>(count) * 64 + 64;
```

The fingerprint program (`MSVirtualMachine.cpp:63-96`) is 16 instructions, so the budget is `16*64+64 = 1088` executed instructions. One loop iteration costs 10 instructions (`Compare`, `JumpIfZero`, `Move`, `Add`, `Load8`, `Xor`, `Multiply`, `MoveImmediate`, `Add`, `Jump`). The loop runs `size` times, so the ceiling is about **108 bytes**, after which `run()` exits the loop and faults with reason 7.

`MSSpoof.cpp:117-141` hashes the first **256 bytes** of the first executable section:

```cpp
const std::size_t size = section->Misc.VirtualSize < 256 ? section->Misc.VirtualSize : 256;
...
if (!vm::fingerprint(code, size, computed)) return false;
```

256 bytes needs 2562 steps. It always fails. `apply()` treats that as tampering (`MSSpoof.cpp:503`) and calls `refuse()`, which terminates `PrismShade.exe` and `injector.exe` (`MSSpoof.cpp:407-421`). The unit test at `windows/tests/MSVirtualMachineTests.cpp:108` only hashes 9 bytes, which is why this never showed up.

**Impact:** every `--features spoof` build exits at startup on every machine. It is also an availability weapon: the same path fires if the checked section ever grows or if `fingerprint` is reused on anything larger than ~108 bytes.

**Fix sketch:** budget must scale with the program's *work*, not its length — e.g. pass the loop bound in (or compute `budget = count * 64 + size * 16`) and cap only runaway branches by tracking backward edges, not total steps. Add a test that fingerprints 4 KiB against the C loop.

---

## 2. Critical — signing key and a machine-wide trust anchor in the working tree

- `build-signing.pfx` is **tracked by git** (2645 bytes), and `sign-fresh.ps1:11` exports it with the literal password `prismshade`.
- `sign-fresh.ps1:6-8` adds the certificate to `LocalMachine\Root` and `LocalMachine\TrustedPublisher`.

Anyone with a copy of this repository can sign a binary that verifies as "PrismShade Builder" on any machine where that script was ever run, and can add their own root CA if they can re-run it elevated. The self-signed root also means every Authenticode check on the build is effectively decorative.

**Impact:** supply-chain impersonation of PrismShade builds; permanent trust-store poisoning on the dev machine. The key's presence in the repo contradicts the stated packaging rule that refuses `.key`/`.pem`/`.pfx` in a kit (`tools/build-spoofed.ps1:317`) — the rule protects the kit, not the repository.

**Fix sketch:** revoke/delete the cert from both stores, delete the PFX from the index and history, rotate, and keep signing material outside the tree. Sign releases with a hardware- or service-held key, not a self-signed root.

---

## 3. Critical — the kernel driver source is not compilable

`windows/driver/psdrv.c:110-123` opens `psd_dispatch_ioctl`, defines an entire second function body inside it, then defines `psd_dispatch_ioctl` again at file scope:

```c
static NTSTATUS psd_dispatch_ioctl(PDEVICE_OBJECT device, PIRP irp)
{
static BOOLEAN psd_caller_is_elevated(void)
{ ... }
static NTSTATUS psd_dispatch_ioctl(PDEVICE_OBJECT device, PIRP irp)
{
```

`tools/driver/build-driver.ps1:89` builds this file with MSVC `/TC`, which rejects both the nested function definition and the duplicate definition. Two consequences:

1. Any `psdrv.sys` in the tree was built from different source and cannot be audited or reproduced. Given what the driver does, that is a trust problem in itself.
2. Whatever "elevated caller only" gate was reviewed is not necessarily the gate in the shipped binary.

**Impact:** unverifiable ring-0 component; the documented access control cannot be confirmed against the artifact.

**Fix sketch:** split the gate into a real function above the dispatcher, rebuild, and record the resulting `.sys` hash per release. Treat "driver does not build from HEAD" as a release blocker.

---

## 4. High — the elevated launcher consumes user-writable state

`ensure_elevated()` (`lib.rs:30`) relaunches with `runas` before Tauri starts, and every child inherits that token. After elevation the launcher treats the following as trusted:

| Input | Location | Effect |
|---|---|---|
| `kit_dir` (`Settings.json`) | `%APPDATA%\...\Settings.json` — user-writable | `control::start_watcher` / `open_overlay` spawn `<kit>\PrismShadeRuntime.exe` or `<kit>\overlay.exe` **elevated**, with no signature or hash check (`control.rs:13-38, 40-68`) |
| `%LOCALAPPDATA%\PrismShade\kit` marker + `injector.exe` | user-writable | `payload::kit()` trusts the `.payload` stamp and reuses a planted kit (`payload.rs:193-217`) |
| `journal.json` | `%LOCALAPPDATA%\PrismShade\dlss5` | arbitrary absolute-path delete/copy on `dlss5_remove` (finding 7) |
| kit `ReShade.ini` `PresetPath=` | kit folder | arbitrary absolute-path preset write (finding 8) |
| `roblox_target` | `Settings.json` | `roblox::allowed()` accepts any `*strap*.exe` whose ancestor folder is named e.g. `Fishstrap`, anywhere under `%LOCALAPPDATA%` (`roblox.rs:157-162`) — then spawns it **elevated** |

A medium-integrity process running as the same user can therefore write `%LOCALAPPDATA%\Foo\Fishstrap\evilstrap.exe`, set `robloxTarget` in `Settings.json`, and wait for Start or auto-boot. The launcher validates the *shape* of the path, not the binary. The same class of attack works through `kit_dir`: point it at a folder containing `injector.exe` and the elevated launcher starts it.

**Impact:** medium → high integrity code execution; the UAC prompt only has to be accepted once per launch, and the payload is then launched by a signed-looking, already-elevated parent. Note the launcher also *re-elevates on every start*, so this is not a one-shot.

**Fix sketch:** the elevated process must not execute unsigned binaries from user-writable paths. Either run the kit unelevated and elevate only the specific operations (the injector), or verify a signature/hash against a manifest before spawning, and drop `roblox::allowed`'s ancestor-name heuristic for an exact expected parent (`<LocalAppData>\<Bootstrapper>\`).

---

## 5. High — heap overflow building the manual-map image

`MSManualMap.cpp:3173-3189`:

```cpp
std::vector<std::uint8_t> virt(imageSize, 0);
{
   const DWORD headerBytes = (headerSize < image.size()) ? headerSize
      : static_cast<DWORD>(image.size());
   std::memcpy(virt.data(), image.data(), headerBytes);
```

`imageSize` is `SizeOfImage`, validated only as non-zero and ≤ 256 MiB. `headerSize` is `SizeOfHeaders`, validated against the *file* size, not against `SizeOfImage`. A PE with `SizeOfHeaders > SizeOfImage` (and a file large enough) writes past the end of `virt` before any section is copied. Everything after that (`IMAGE_FIRST_SECTION(virt.data() + e_lfanew)`, section copies, relocations, imports) then operates on a corrupted heap.

The payload is read from disk and unsealed (`map_internal` → `read_file` 64 MiB cap, `unseal_payload`), so the trigger is a crafted/sealed payload file, not only a malformed kit DLL. The same buffer is the input to findings 6.

**Impact:** heap corruption in the injector process — crash at best, controlled write at worst. Cheap to fix, so it should not wait for a threat model.

**Fix sketch:** reject `SizeOfHeaders > SizeOfImage`, reject `SizeOfHeaders < sizeof(IMAGE_NT_HEADERS64) + e_lfanew`, and clamp `headerBytes` to `min(headerSize, imageSize, image.size())` before the copy. Clamp each section's `VirtualSize + VirtualAddress` against `imageSize` before `rva_ptr` (currently done for the write loop but not for `apply_relocs`' block walk, which relies on `dir.Size`).

---

## 6. High — unbounded import-directory walk and IAT writes

`MSManualMap.cpp:552-588` has no end pointer at all:

```cpp
auto *desc = rva_ptr<IMAGE_IMPORT_DESCRIPTOR>(image, impDir.VirtualAddress);
for (; desc->Name != 0; ++desc) {
   ...
   auto *origThunk = rva_ptr<IMAGE_THUNK_DATA64>(image, ...);
   auto *iatThunk  = rva_ptr<IMAGE_THUNK_DATA64>(image, desc->FirstThunk);
   for (; origThunk->u1.AddressOfData != 0; ++origThunk, ++iatThunk) {
      ...
      iatThunk->u1.Function = reinterpret_cast<ULONGLONG>(fn);   // OOB write
```

`impDir.Size` is read but never used, and neither `Name`, `OriginalFirstThunk` nor `FirstThunk` is checked against `imageSize`. A crafted import descriptor whose thunk array never reaches a zero runs off the buffer, calling `GetProcAddress` on arbitrary out-of-bounds "names" and writing 8 bytes per iteration into memory past the image. Contrast `apply_relocs` (`:591-626`), `find_export_rva` (`:632-683`) and `erase_export_directory` (`:685-724`), which are properly bounded — this function is the outlier.

**Impact:** OOB read plus bounded-but-arbitrary-length OOB write in the injector, driven by a file. Same trigger as finding 5.

**Fix sketch:** bound the descriptor loop by `impDir.VirtualAddress + impDir.Size`, require `Name`/`OriginalFirstThunk`/`FirstThunk` to be in range, and bound the thunk loop by the containing section end (or by `(impDir.Size - consumed) / sizeof(IMAGE_THUNK_DATA64)`), refusing on the first out-of-range entry.

---

## 7. Medium — DLSS journal drives elevated file delete/copy by absolute path

`dlss5.rs:436-473` loads `journal.json` with `serde_json` and keeps every `target` as a free string. `remove()` (`:681-701`) then:

```rust
for entry in journal.entries.iter().rev() {
   let target = PathBuf::from(&entry.target);
   match &entry.backup {
      Some(backup) if Path::new(backup).is_file() => { let _ = fs::copy(backup, &target); }
      _ => { let _ = fs::remove_file(&target); }
   }
}
```

`journal.remember` (`:450-472`) has the same shape on install: `fs::copy(target, backup)` and later copy back. No containment check against the kit or `%LOCALAPPDATA%` anywhere.

**Impact:** in the elevated launcher, a user-writable JSON names any absolute path: delete any file the elevated user can delete, or overwrite it with the contents of a file the attacker also controls. Same-user attacker + one UI action ("Remove DLSS 5").

**Fix sketch:** refuse any journal entry whose target is not under the kit dir or the DLSS root, and store paths relative to a fixed root. Validate on load, not only on write.

---

## 8. Medium — preset writes follow an absolute path from the kit

`shaders.rs:193-209`:

```rust
let Ok(config) = fs::read_to_string(kit_dir.join("ReShade.ini")) else { return default; };
for line in config.lines() {
   if let Some(value) = line.strip_prefix("PresetPath=") {
      let candidate = std::path::Path::new(value);
      return if candidate.is_absolute() { candidate.to_path_buf() } else { kit_dir.join(candidate) };
```

`enable_installed` (`:259-283`) then reads that file as text, appends `Technique@file.fx` tokens, and writes it back. The kit folder is usually extracted to a user-writable location, so the file whose path is chosen here is attacker-chosen text, written by an elevated process.

**Impact:** arbitrary-file clobber (content is the target's own text plus appended tokens, so it is a corruption primitive rather than a clean write). Also a way to make a "successful" install invisible or to corrupt a user file outside the kit.

**Fix sketch:** only accept `PresetPath` values that canonicalise inside `kit_dir`; fall back to the default otherwise. Same rule already applied in `captures::delete`.

---

## 9. Medium — malformed take headers drive unchecked allocations

`MSRendererMain.cpp:420-426` reads `header.depthWidth`/`depthHeight` straight from `depth.bin` and does:

```cpp
reduced.resize(static_cast<std::size_t>(depthWidth) * depthHeight);
```

There is no upper bound; the pair is only checked for `>= 2`. `depthcodec::decode` then allocates `std::vector<std::uint32_t> levels(pixels)` and each `unpack` allocates `rawSize` read from the stream, again unbounded (`MSDepthCodec.cpp:228, 235`). The colour path has a 7680×4320 cap (`:369`); the depth sidecar has none.

**Impact:** a crafted `%USERPROFILE%\Videos\PrismShade Captures\<take>\depth.bin` aborts or OOMs `prismshade-render.exe` on render. Local DoS only — `std::bad_alloc` is uncaught in `main`, so the process dies rather than the desktop.

**Fix sketch:** cap depth dimensions (e.g. 7680×4320) before any allocation, and cap `rawSize` at `pixels * 5 + slack` (the encoder's own `bound()` is already the right contract). Wrap renderer `main` in a catch for `std::exception`.

---

## 10. Medium — payload extraction has no size or cardinality cap; kit marker is trusted from a user-writable folder

`payload.rs:430-461` streams each zip entry to disk with no uncompressed-size limit and no entry count limit; a 200 MiB payload can expand to fill the volume. `adopt_user_effects`/`harvest` (`:276-307, 379-428`) then walk the extraction tree and move files with `fs::rename`.

The reuse path is the more interesting one (`:193-217`):

```rust
let wanted = format!("{}-{:016x}", bytes.len(), payload_signature(&bytes));
if folder.join("injector.exe").is_file()
   && fs::read_to_string(&stamp).map(|mark| mark.trim() == wanted).unwrap_or(false)
{ return Some(folder); }
```

The signature is FNV over the first and last 64 KiB plus the length (`:230-246`) — not a cryptographic check — and the marker lives in `%LOCALAPPDATA%\PrismShade\kit`. A same-user process can plant a kit and a marker (or just replace `injector.exe` after a legitimate extraction, since the marker is not re-checked against the files) and the elevated launcher will run it. This is the concrete instance of finding 4.

**Impact:** zip-bomb disk fill; escalation as in finding 4.

**Fix sketch:** cap total expanded bytes (e.g. 512 MiB, mirroring `shaders.rs:12`), cap entry count, and use a keyed MAC (or SHA-256 of the full payload, not head/tail) for the marker. Re-verify on every start or drop the "reuse" shortcut.

---

## 11. Medium — the neural runtime has no pinned digest

`dlss5.rs:296-327` asks the GitHub API for the latest release of `jlrouzies-fr/OptiScaler-DLSSNR-PreSR-Multipass`, picks the first `.zip` asset, downloads it, and compares it to `asset.digest` — the same release's own metadata:

```rust
if let Some(digest) = &asset.digest {
   let expected = digest.strip_prefix("sha256:").unwrap_or(digest);
   if !expected.is_empty() && sha256_hex(&bytes) != expected.to_ascii_lowercase() {
```

That detects transit corruption and nothing else. A compromised or renamed repo, or a new release, is accepted and copied into the kit as `OptiScaler.dll`, then loaded by the game. By contrast the feeder (`FEEDER_SHA`) and both NVIDIA runtimes (`RUNTIME_SOURCES`) are pinned.

**Impact:** supply-chain code execution in the game process via a third-party release.

**Fix sketch:** pin the release tag and the asset SHA-256 in source, exactly as `download_runtimes` does. Treat "no digest" as refusal, not as acceptance.

---

## 12. Low — `%TEMP%` bridge file is trusted as a client pointer

`MSOverlayFeed.cpp:285-307` opens `%TEMP%\prismshade-bridge-<pid>.txt`, parses a hex address, then `OpenProcess(PROCESS_VM_READ)` on the target and reads at `base + offset`. Any same-user process can write that file (it is not ACL-restricted beyond the user profile) and steer the overlay's reads to an arbitrary address inside Roblox. Values are only used as depth/thumbnail data, so this is a UI-spoof/DoS primitive, not a read primitive — and the overlay is not cross-process arbitrary.

**Impact:** falsified depth, overlay crash, misleading diagnostics.

**Fix sketch:** write the file with an explicit DACL equal to the current user only (the control pipe already has the SDDL pattern at `MSControlPipe.cpp:79`), or pass the address through the pipe instead of a file.

---

## 13. Low — elevated relaunch quoting

`elevation.rs:20-27` wraps an argument in quotes only when it contains a space, and never escapes an embedded `"`. `ShellExecuteW` with `runas` passes the parameter string to the child, whose `CommandLineToArgvW` then re-splits it. An argument containing `"` can therefore split or merge the child's arguments.

**Impact:** argument confusion in your own elevated relaunch. No shell is involved, so this is not command injection.

**Fix sketch:** use the standard double-the-backslashes-before-a-quote routine, or pass no arguments across the boundary (the launcher needs none).

---

## 14. Low — injector `launchsection` command line

`MSWindowsInjector.cpp:741-751` concatenates arguments `4..n` after the exe path with no quoting:

```cpp
std::wstring commandLine = L"\"" + std::wstring(arguments[2]) + L"\"";
for (int index = 4; index < count; ++index) { commandLine += L" "; commandLine += arguments[index]; }
```

Operator-run bench tool; the child is the target client. Not a remote trigger.

**Fix sketch:** quote each argument per `CommandLineToArgvW` rules.

---

## 15. Low — logs sealed without authentication

`MSLogCrypto.cpp:136-194` uses AES-256-CBC with a random IV per record and no MAC. `decrypt_file` trusts the length prefixes and the final padding byte. Anyone who can write the `.plog` can flip ciphertext bytes or splice records; the result is garbage or a truncated read, not forged plaintext, but there is no tamper evidence.

**Impact:** diagnostics can be corrupted silently; no integrity claim is possible.

**Fix sketch:** switch to AES-GCM (or append an HMAC per record) and reject on tag failure. Low priority because the key is compiled into the same binary anyway.

---

## 16. Low — VM fault state is global and racy

`MSVirtualMachine.cpp:45-49` stores `Fault gFault` in a plain global; `run()` resets it at entry and writes on fault, `last_fault()` returns a reference. Two threads calling `run()`/`fingerprint()` concurrently race, and the reported fault can belong to another caller.

**Impact:** diagnostics only today (`MSSpoof` is single-threaded at the call sites), but the public API invites concurrent use.

**Fix sketch:** `thread_local Fault`, and return by value.

---

## 17. Verify — release build must embed the frontend

`Cargo.toml:16-17` notes that without `custom-protocol` a release binary loads `devUrl` (`tauri.conf.json:9`, `http://localhost:1422`) instead of the bundled `frontendDist`. If a shipped build lacks the feature, any local process that binds port 1422 before launch serves the window, and that page inherits the Tauri IPC surface (create/remove kit, DLSS install, `taskkill`, `explorer` launches) *inside an elevated process*. The Tauri CLI normally adds the feature for `build`, but `tools/build-spoofed.ps1:182` passes `--features spoof` explicitly, so it is worth confirming on the actual artifact.

**Check:** run the shipped exe with the network stack monitored, or dump the binary for `localhost:1422`. If present in a release, this is high severity.

---

## P1 — Positive: control-channel ACLs and peer identity

`MSControlPipe.cpp:72-136` gets this right and is worth preserving as the pattern:

- pipe name is `\\.\pipe\PrismShadeControl-v1-<user SID>-<session>` (`:59-70`);
- DACL is `D:P(A;;GA;;;<sid>)` — current user only (`:79`);
- `PIPE_REJECT_REMOTE_CLIENTS` and `FILE_FLAG_FIRST_PIPE_INSTANCE` (`:84-86`);
- both directions re-check peer SID, session, creation time, and full image path (`:104-117, 130-134`);
- the client opens with `SECURITY_SQOS_PRESENT | SECURITY_IDENTIFICATION` (`:96-97`).

The driver's device is the opposite end of the same idea: `FILE_DEVICE_SECURE_OPEN` is set (`psdrv.c:216-217`), but the IOCTLs use access `0` (`FILE_ANY_ACCESS`, `psdrv.h:33-38`) and rely only on `SeTokenIsAdmin` (`psdrv.c:114-121`). Prefer `FILE_WRITE_ACCESS` so the I/O manager checks the handle too, and check for an enabled elevation (integrity level / `TokenElevation`) rather than group membership. *Verify* the filtered-token behaviour on the target OS before deciding whether this is currently exploitable from a non-elevated admin process.

## P2 — Positive: VM `Load8` confinement

`MSVirtualMachine.cpp:174-181` is correct for the stated contract:

```cpp
const auto address = static_cast<std::uintptr_t>(registers[instruction.src] + instruction.immediate);
const auto low = reinterpret_cast<std::uintptr_t>(memory);
if (memory == nullptr || address < low || address - low >= memorySize) { fault(pc, 5); return false; }
```

Unsigned wraparound lands below `low` and is refused; `memorySize == 0` is refused; every register index is checked before the switch (`:116`); every jump target is range-checked (`:161, 170`); the register file is on the stack. The only defects are the budget (finding 1) and the global fault (finding 16).

## P3 — Positive: archive and path validation

- `shaders.rs:313-352` refuses symlink entries, `..`, drive/absolute components, reserved DOS names, trailing dots/spaces, control characters, case-colliding destinations, >30000 entries, >512 MiB expanded, >64 MiB per file, and size mismatches against the central directory.
- `payload.rs:168-180` rejects non-normal path components; `entry.enclosed_name()` is used again at `:435`.
- `captures.rs:154-182, 241-252` canonicalises and requires containment for both render and delete.
- `roblox.rs:119-163` canonicalises and shape-checks before spawn (weakness noted in finding 4).

## P4 — Positive: bounded consumers

`MSRecording.cpp:58-69` refuses frames over 64 MiB and requires an exact read. `MSWindowsPipe.cpp:32-59` chunks transfers, refuses zero/over-long completions, and honours a stop event. `MSOverlayFeed.cpp:104-114` validates the depth header's process id and payload length before use. `find_qsvc`-style unbounded scans in `MSManualMap.cpp` (`find_qword_addresses`, `scan_swapchain_*`, `scan_vtable_fingerprint`) are capped by the 6 GiB scan budget and bounded output arrays — heavy, but not unbounded.

---

## Recommended order of work

1. Fix the VM budget and add a 4 KiB fingerprint test (finding 1). Until then the spoof build does not start.
2. Remove the PFX and the root-store install; rotate anything already signed (finding 2).
3. Repair `psdrv.c` and record the driver hash per release (finding 3).
4. Bound the manual-map header copy and the import walk, then fuzz the mapper with truncated/malformed PEs (findings 5-6).
5. Decide the elevation model: either the launcher stops elevating, or every path it executes or deletes from is contained and verified (findings 4, 7, 8, 10).
6. Pin the neural runtime digest; cap payload extraction (findings 10-11).
7. Cap depth dimensions and catch `std::exception` in the renderer (finding 9).
8. Confirm `custom-protocol` in the release artifact (finding 17).

No files under `windows/`, `launcher/`, or `tools/` were modified by this audit.


---

## 20-error-handling

# Error-handling audit — windows/overlay, windows/bridge, windows/controller

Read-only static audit. No source was modified. Nothing was built or executed.

Scope: `windows/overlay/`, `windows/bridge/`, `windows/controller/` (`.cpp`/`.h`),
with controller call sites into `loaders/` and overlay calls into `transport/`
followed only where they affect error propagation.

Focus: unchecked HRESULTs, ignored Win32 returns, empty catch blocks, early
returns without logs, and state left inconsistent after a failure.

Severity means: **High** = a failure leaves the process/session in a wrong or
unrecoverable state, or fabricates diagnostics; **Medium** = failure is invisible
and degrades behaviour silently; **Low** = diagnostics/cleanup gap with limited
runtime impact.

## Summary

| ID | Severity | Area | Silent failure |
|----|----------|------|----------------|
| EH-01 | High | bridge | `capture_stop` aborts before cleanup when hook disable fails; state stays "running" |
| EH-02 | High | bridge | `logFile = nullptr` makes every capture diagnostic `if (logFile)` dead |
| EH-03 | High | overlay | rejected depth frame does not clear `depthReady`; stale depth keeps drawing |
| EH-04 | High | controller | `begin()` failure paths leave `session.failure == 0`; UI reports code 0 |
| EH-05 | High | controller | depth readback ignores `ReadProcessMemory` failure and prints fabricated values |
| EH-06 | High | overlay | capture backends fail with stale `last_result == S_OK`; no error surfaces |
| EH-07 | High | overlay | constant-buffer `Map` failure draws with the previous frame's constants |
| EH-08 | Medium | overlay | empty `catch (...)` in `OverlayControl` destructor |
| EH-09 | Medium | controller | effect/texture mirror ignores every filesystem error |
| EH-10 | Medium | controller | `ReShade.ini`/preset write failures return silently |
| EH-11 | Medium | controller | watcher skips a target forever when runtime/effects/probe state is missing |
| EH-12 | Medium | overlay | recorder drops video and depth frames without a counter or log |
| EH-13 | Medium | overlay | recording readback failure is silent |
| EH-14 | Medium | overlay | DWM composition change / input switch failures hide state without a log |
| EH-15 | Medium | overlay+bridge | bridge worker and pipe publisher threads die without a failure signal |
| EH-16 | Medium | overlay | desktop capture ignores `ReleaseFrame`, timer and affinity-restore results |
| EH-17 | Medium | overlay | window capture event/handler setup failures are swallowed |
| EH-18 | Medium | bridge | shared-depth release unchecked; refusal reasons are invisible without a bridge |
| EH-19 | Medium | overlay | overlay render allocation failures leave stale `last_result` or bind null views |
| EH-20 | Medium | controller | attach/depth-mode and snapshot errors are not distinguished or logged |
| EH-21 | Medium | controller | overlay crash handling silently mutates the kit (`winmm.dll` rename) |
| EH-22 | Low | overlay+bridge | diagnostic loops ignore read/open errors, producing "no data" instead of "read failed" |
| EH-23 | Low | overlay | `--check` event open failure becomes an unexplained timeout |
| EH-24 | Low | overlay/controller | class/window/tray registration results ignored |
| EH-25 | Low | controller | cleanup/ack results ignored (`TerminateProcess`, pipe ack, `startup(false)`) |
| EH-26 | Low | controller | control-pipe identity helpers fail without recording why |
| EH-27 | Low | bridge | factory-hook and extra-swapchain adoption failures only move counters |

## High

### EH-01 — `capture_stop` can leave the capture half-stopped and unrecoverable
`windows/bridge/MSDepthCapture.cpp:1618-1626`

`MH_QueueDisableHook` results are ignored (1618-1619). If `MH_ApplyQueued()`
fails (1623), the function returns `ERROR_INVALID_FUNCTION` at 1626 **before**
`publisher_stop()`, `color_publisher_stop()` (1629-1630), `running = false`
(1631), readback teardown (1632-1634) and the close log (1635-1637).

State left behind: `enabled == false`, `stopping == true`, `running == true`,
publishers live, readback textures/com-device retained, `logFile` still open.
A later `capture_start` hits `if (running) return ERROR_INVALID_STATE;`
(`MSDepthCapture.cpp:1164`) and can never restart until process exit. The only
log of the failure is the MinHook status at 1625, which is also dead when
`logFile` is null (EH-02).

Fix: on any disable/apply failure, continue to the cleanup block, aggregate the
status, and log which stage failed before returning.

### EH-02 — every runtime capture diagnostic is compiled but unreachable
`windows/bridge/MSDepthCapture.cpp:1172` (`logFile = nullptr;`)

The comment explains the log object is skipped because manual-map lacks CRT
setup. But the raw Win32 `diag_step` path exists and the rest of the file still
guards diagnostics on `logFile`. Every following guarded write is dead:
`1174, 1187, 1190, 1198, 1213, 1223, 1232, 1237, 1248, 1264, 1268, 1270,
1274, 1335, 1514, 1530, 1538, 1551, 1590, 1605, 1616, 1625, 1635`.

Consequence: readback allocation failure (665), present/candidate rejection
(689), probe-device failure (1248/1268/1274), hook-restart failure (1213) and
stop failure (1625) all produce no artifact. `DEPTH bridge=none` /
`bridge-frames=0` in the controller log cannot be explained from the client side.
The diagnostic code is misleading during review because it looks active.

Fix: route these through `diag_step`/`diag_value` (already present), or delete
the dead branches so the absence of diagnostics is explicit.

### EH-03 — a rejected depth frame leaves `depthReady` true and stale depth on screen
`windows/overlay/MSWindowsOverlay.cpp:1177-1183`, consumed at `1207-1208`, `1214`

`depthReady` is assigned only in the `SharedDepth` (1167) and `DepthBytes` (1176)
branches. The `else` branch (1177-1183) logs and drops a `Candidate` frame but
does **not** set `depthReady = false`. It also leaves the previously uploaded
`depth_`/`depthView_` in the renderer.

For the next 250 ms, `currentDepth = depthReady && now - depth.capturedMilliseconds <= 250`
(1207-1208) is true with the new header's timestamp, so the overlay draws the
previous depth take and reports it as current (`sceneDepthStatus`, 1214).
This is the exact stale-depth condition the comment at 1178 claims to prevent.

Fix: in the reject/drop branch set `depthReady = false`.

### EH-04 — `begin()` failures are reported to the controller as error code 0
`windows/controller/MSWindowsController.cpp:658, 673-677` (plus 666-670)

- 658: job creation or `SetInformationJobObject` failure returns `false`
  without setting `session.failure` or logging which call failed.
- 666-670: `CreateProcessW` failure logs to stderr but still leaves
  `session.failure == 0`.
- 673-675: `AssignProcessToJobObject` failure terminates the overlay silently
  and returns `false`.
- 677: `ResumeThread` failure returns `false` silently.

The caller stores `session.failure` (997) and publishes it as the failure code
(1001), so the console line becomes
`STATUS Failed: runtime loading ... loader-status=0` (`1012`) — indistinguishable
from success-code 0 and with no statement of which step failed.

Fix: set `session.failure = GetLastError()` and log the step at each of these
returns.

### EH-05 — depth-mode bridge readback ignores `ReadProcessMemory` failures
`windows/controller/MSWindowsController.cpp:1310-1315, 1320-1321`

The marker and key reads discard their `BOOL`, and the frame loop `break`s
silently on a failed read (1320-1321). With `bridgeKey == 0`, the `bridge_field`
decodes at 1322-1332 still run and print values derived from an uninitialised
(or stale) key. The summary at 1346-1347 then reports `detour-hits=0
bridge-frames=0` as if the client published nothing, when the real cause may be
an access/protection failure.

Fix: check each read; print `RPM error=<last error>` and distinguish it from
"no frames".

### EH-06 — capture backend returns `false` with a stale `last_result`
`windows/overlay/MSDesktopCapture.cpp:128`; `windows/overlay/MSWindowCapture.cpp:513-514, 522-525`

- `copy_client` returns false at 128 when `target_client_bounds` fails (window
  minimized/moved) without setting `state.lastResult`; only the crop failure at
  137-139 records `kCaptureRefused`. `next_frame` therefore returns false with
  the previous `S_OK`, and the overlay treats it as an ordinary no-frame tick.
- `WindowCapture::next_frame` returns false at 514 for invalid content size
  without setting `lastResult`.
- `Recreate` failure at 522-525 records the HRESULT but still returns `true`,
  so the overlay's "frame failed" log at 1109 never fires; the frame continues
  with the old `poolSize` and stale geometry.

Consequence: a capture that has stopped producing usable frames shows no error
line and no state change; the session sits on the last image.

Fix: set `lastResult` on every false return and let the caller log on change;
return false when `Recreate` fails or mark the frame geometry stale.

### EH-07 — a constant-buffer map failure draws with the previous frame's constants
`windows/overlay/MSOverlayRender.cpp:710-712`

`set_blend` returns silently when `Map` fails. `draw()` continues, binds the
constant buffer, and issues the draw with whatever constants were last written
(size, inverse texel, sharpen/downscale flags, blend). That produces a frame with
the wrong scale/blend but no error and no `last_result` change.

Fix: propagate the failure from `set_blend` and fail the draw (or skip the draw)
before `Draw`/`Present`.

## Medium

### EH-08 — empty catch in the control-worker destructor
`windows/overlay/MSWindowsOverlay.cpp:178`

`} catch (...) { }` swallows every exception from the final status report in
`~OverlayControl`. The controller then sees the renderer disappear without a
final `Stopping`/`Failed` report. Nothing is logged.

Fix: at minimum `fputs("ERROR final control report failed\n", ...)`, but there
is no log handle in the destructor; capture one at `start` or use
`OutputDebugStringW`.

### EH-09 — the effects/textures mirror ignores every filesystem error
`windows/controller/MSWindowsController.cpp:85-88, 98, 110, 123-125, 132-135`

`link_file` discards the remove result, the hard-link result and the copy result
(and its `error_code`). `mirror_tree` returns silently when directory creation
fails (98), skips a file when parent creation fails (110), and ignores prune
failures (123-125, 132-135). The preset build then compiles without an effect or
with a stale one, and the only symptom is the game's effect chain missing a pass.

Fix: log the failing path and error_code once per failed operation.

### EH-10 — config writes return silently
`windows/controller/MSWindowsController.cpp:290-294, 399-400, 421-422`

Preset creation (`if (file)` with no `else`), the empty-config write, and the
rewrite of an existing config all `return` on open failure with no line. The
controller continues with a stale or missing `ReShade.ini`; the effect search
path and cache settings silently do not apply.

Fix: `std::fprintf(stderr, "ERROR ReShade.ini ... error=%lu\n", GetLastError())`
on each failure.

### EH-11 — watcher silently never prepares a target
`windows/controller/MSWindowsController.cpp:986-993`

If `runtime_image()`/`PrismShadeRuntime.dll` or the ReShade proxy is missing
(986-989), or `controlState.prepare(target)` returns false (993), the loop does
`continue` with no log. The session remains selected but never moves past
`Preparing`; the console keeps saying "Waiting". A race that removes `dxgi.dll`
after startup therefore produces a permanently idle watcher.

Fix: log the missing prerequisite once per target and mark the session failed
with a real code.

### EH-12 — recorder drops frames silently
`windows/overlay/MSRecorder.cpp:150, 158, 162, 171, 283-289`

- `MFCreateMemoryBuffer` failure returns with no counter (150).
- `MFCreateSample` failure drops the frame silently (158).
- `WriteSample` result ignored (162).
- `Finalize` result ignored (171), so a truncated `color.mp4` looks complete.
- `recording::write_frame` failure does not increment `bytes_`, but `frames_`
  is still incremented at 289; the take records a frame that has no depth row.

Fix: count and log drops (`FRAME dropped reason=...`), check `Finalize`, and
advance `frames_` only on a successful depth write (or record the gap).

### EH-13 — recording readback failure is invisible
`windows/overlay/MSWindowsOverlay.cpp:1382-1386`

`renderer->read_frame(...)` false just means "no submit this tick"; no log and
no dropped-frame counter. A take can end up with large gaps and the log still
reports only `RECORD stop frames=...`.

Fix: log the first failure and count subsequent ones; include the count in the
stop line.

### EH-14 — overlay visibility/input transitions fail without a log
`windows/overlay/MSWindowsOverlay.cpp:490-494, 638-640`;
`windows/overlay/MSOverlayWindow.cpp:165`

- `switch_input` returns silently when `set_overlay_editing` fails (491), so the
  chord appears dead and the menu never takes input.
- On `WM_DWMCOMPOSITIONCHANGED`, a failed `configure_overlay_window` hides the
  window (639) with no line explaining why the overlay vanished.
- `set_overlay_editing` reads `GWL_EXSTYLE` (165) without checking for failure;
  a failed read yields 0 and the function then writes a style derived from 0
  (the `SetWindowLongPtrW` error check does not cover the read).

Fix: log the failing call and last error; check `GetWindowLongPtrW` for 0 with
`SetLastError(ERROR_SUCCESS)` before modifying.

### EH-15 — worker and publisher threads die without a failure signal
`windows/overlay/MSOverlayFeed.cpp:26-30`;
`windows/bridge/MSDepthPublisher.cpp:149`; `windows/bridge/MSColorPublisher.cpp:41`

- The bridge feed worker's catch blocks log but do not set `failure_`, unlike
  the colour/depth workers (18-19, 23-24). If that thread dies, the overlay
  keeps presenting with no depth and never reports a feed failure.
- Both publishers create their first pipe inside the worker. A creation failure
  logs once and `return`s (149 / 41), while `publisher_start` /
  `color_publisher_start` already returned success. No retry, no flag, no
  overlay-visible failure. This is the development-only pipe path, but its
  start result is a lie.

Fix: set `failure_` in the bridge catch; have the publisher thread record a
status and let `publisher_start` expose it (or retry with a bounded backoff).

### EH-16 — desktop capture ignores cleanup/whole-frame results
`windows/overlay/MSDesktopCapture.cpp:211, 229, 284, 288`

- `SetWaitableTimer` result ignored (211); with a dead timer, `frame_event()`
  never signals and the loop falls back to polling with no log.
- `SetWindowDisplayAffinity(..., kNoDisplayAffinity)` on stop ignored (229); a
  failure leaves the overlay window excluded from capture for the rest of the
  process.
- `ReleaseFrame` ignored (284); a failure that invalidates the duplication only
  appears on the next `AcquireNextFrame`, one iteration later.
- `state.frames` is never reset in `start`/`stop` (288), so the counter spans
  sessions.

Fix: record/report these results; reset `frames` in `stop`.

### EH-17 — window capture setup failures are swallowed
`windows/overlay/MSWindowCapture.cpp:340, 410-420, 454, 495, 448-466`

- `CreateEventW` unchecked (340); a null event silently disables frame-driven
  pacing.
- `DuplicateHandle` failure (410) and handler allocation failure (417-419) are
  silent, so `add_FrameArrived` is never attempted and `frameEventRegistered`
  stays false with no line.
- `remove_FrameArrived` result ignored (454).
- `frames` is never reset on stop (448-466), and the partial-failure states in
  `start` (fail lambda at 371 does not roll back on most failures) rely on the
  next `start` beginning with `stop()`.

Fix: log the event/handler failures; reset `frames`; have `fail` call `stop()`.

### EH-18 — shared-depth release unchecked and refusals invisible
`windows/bridge/MSSharedDepth.cpp:42-50, 81`;
`windows/bridge/MSColorPublisher.cpp:145-152`

- `create_surface` returns false at 42/46/48/50 with no reason. The caller
  (`capture_start` 637-638) only stamps a progress stage, so a surface that is
  created but not viewable has no diagnostic.
- `ReleaseSync(0)` is unchecked (81). A failure leaves the key held and the next
  producer `AcquireSync` fails forever; the frame drops silently by design
  (`shared_depth_publish` returns false).
- `publisher_color_status` returns immediately when `bridgeBase == 0`
  (`MSDepthPublisher.cpp:42`), so in pipe mode every colour refusal recorded by
  `report()` is discarded. The Present thread has no other log.

Fix: check `ReleaseSync`; return/log a `create_surface` reason; keep a small
in-process refusal counter for the pipe path.

### EH-19 — overlay render allocation failures leave stale status or null views
`windows/overlay/MSOverlayRender.cpp:61, 68-74, 292, 340, 613-615`

- `initialize` returns false at 61 (null adapter) and 68-74 (LUID fallback)
  without touching `lastResult_`, so the caller logs
  `ERROR D3D11 overlay initialization HRESULT=0x00000000`
  (`MSWindowsOverlay.cpp:922`).
- `CreateShaderResourceView` for `previousColor_` is unchecked (292, 340); a
  failure disables frame generation with no line, because the draw checks
  `previousColorView_` only.
- The blank-pixel texture/SRV creation (613-615) is unchecked; a failure binds
  a null colour view and presents black while the overlay believes it drew.

Fix: set `lastResult_` on every false return; log the SRV failures once.

### EH-20 — controller attach/depth-mode errors are not distinguished
`windows/controller/MSWindowsController.cpp:872, 1259, 1263, 1284`

- Snapshot creation/first-entry failure returns an empty process list (872),
  indistinguishable from "no Roblox running"; the watcher waits forever.
- `--attach`: `identify`/`begin` failure calls `finish` and returns 1 with no
  message (1259).
- `GetExitCodeProcess` after the overlay exits is unchecked (1263), leaving
  `result = 1`; only a successful call overrides it.
- Depth mode reads the target exit code unchecked (1284); a failure prints
  `target-exited code=0`.

Fix: log each failure and its `GetLastError`, and make "can't inspect" a failed
session rather than an empty enumeration.

### EH-21 — overlay crash handling silently edits the kit
`windows/controller/MSWindowsController.cpp:507-518`

When an overlay exits non-zero within 10 s, the controller renames `winmm.dll`
to `winmm.dll.off`. The rename result is checked only to decide whether to print
the success line (513-516); a failed rename is silent, and the kit is mutated
without any other notice. The `exists` error_code is also discarded (511).

Fix: log the rename failure and print the mutation even if the rename fails;
prefer a config flag over mutating installed files.

## Low

### EH-22 — diagnostic reads report "no data" instead of "read failed"
`windows/overlay/MSOverlayFeed.cpp:205, 213, 243, 296, 308`;
`windows/overlay/MSDepthViewer.cpp:35-38`

`ReadProcessMemory` failures in `drain_pass_ring` return silently (205, 243),
the counter read is unchecked (213), `ReadFile`'s result is unchecked (296) so
a failed read is treated as an empty bridge file, and `OpenProcess` failure in
the bridge loop retries every 500 ms with no line (308). The depth viewer also
treats pipe-open failure as "no frames" (35-38).

Fix: log the first failure per code path and use distinct state names for
"absent" vs "unreadable".

### EH-23 — `--check` event open failure becomes an unexplained timeout
`windows/overlay/MSWindowsOverlay.cpp:813-816`

`OpenEventW` failure leaves `positiveDepth` null. The check loop then runs to
its 18 s deadline (863) and exits "not passed" without saying the event could
not be opened (and with which error).

Fix: log the open failure and return a distinct exit state.

### EH-24 — class/window/tray registration results ignored
`windows/overlay/MSWindowsOverlay.cpp:665, 685, 697, 698`;
`windows/controller/MSWindowsController.cpp:1383, 1405`

`AddVectoredExceptionHandler`, `SetProcessDpiAwarenessContext`, `RegisterClassW`,
`RegisterWindowMessageW`, the controller's `RegisterClassW`, and
`Shell_NotifyIconW(NIM_ADD)` are all unchecked. If `RegisterWindowMessageW`
returns 0, the add-on control channel is dead; if the class registration fails,
`CreateWindowExW` reports a generic failure. The tray icon can be absent with no
notice.

Fix: check and log each; treat a zero overlay message as a startup failure.

### EH-25 — cleanup and acknowledgement results ignored
`windows/controller/MSWindowsController.cpp:719-720, 848, 1367, 1435, 1440`;
`windows/overlay/MSWindowsOverlay.cpp:1455`

`EnumWindows`/`GetProcessId` for the overlay close path, the second
`TerminateProcess` (720), the control ack transfer (848), `startup(false)` on
startup (1367), tray delete and `SetEvent(finished)` are unchecked. Most are
benign, but the overlay force-kill and the ack are part of the shutdown contract.

Fix: log the non-benign ones (force-kill, ack) with `GetLastError`.

### EH-26 — control-pipe identity helpers fail without recording why
`windows/controller/MSControlPipe.cpp:11-18, 59-70, 72-89, 98-102`

`token_user` returns an empty vector on open/query failure (11, 15, 17);
`control_pipe_name`/`create_control_pipe` then return empty/null with whatever
`GetLastError` happens to hold. `WaitNamedPipeW`'s result is ignored at 99.
The caller's `control initialization error=%lu` (controller 1375) can therefore
report a stale code, and the overlay's "controller unavailable" line (261) can
report a code from a different call.

Fix: `SetLastError` explicitly on each early return and check `WaitNamedPipeW`.

### EH-27 — factory-hook/adoption failures only move counters
`windows/bridge/MSDepthCapture.cpp:916-918, 1447-1460, 1031-1041, 1529, 1557`

- More than seven adopted chains are dropped silently (916-918).
- `factory_hook` results are ignored (1459-1460); only the published counters
  change, and the diag write is dead (EH-02).
- `capture_provide_hook_targets` returns on the first zero entry (1036) without
  clearing a previously delivered target set, so a partial delivery leaves
  stale targets active.
- `MH_Uninitialize` results are ignored (1529, 1557).

Fix: log per-failure through `diag_value` and clear the target set before
populating it.

## Intentional fallbacks (not counted as findings)

These were reviewed and are deliberate, with the failure represented by state
or a status value: window capture without a border falling back to desktop then
bordered window (`MSCapturePolicy.h:55-77`), optional cursor/border/min-interval
requests (`MSWindowCapture.cpp:425-440`), `SetMaximumFrameLatency` failure
(`MSOverlayRender.cpp:82`), duplicate-renderer activation
(`MSWindowsOverlay.cpp:285-290`), frame-generation interpolation requiring both
views (`MSOverlayRender.cpp:727`), and frame drops under `try_to_lock` mailbox
contention (`MSDepthPublisher.cpp:217`, `MSColorPublisher.cpp:225`).

## Verification gaps

- Nothing was compiled, run, or reproduced; every finding is from source reading.
- Whether `MH_ApplyQueued` can fail during `capture_stop` on a live client is
  inferred from the MinHook contract, not observed in a dump.
- The stale-depth path (EH-03) depends on a non-uploadable depth header arriving
  after a valid one; that ordering is plausible in the logs but was not replayed.
- Line numbers are from the working tree at the time of the audit.


---

## 21-performance

# 21 — Performance audit: windows/ hot paths and launcher sync

Read-only. No source was modified, no binary was built or run. Every number below is either
**computed** from the code (pixel counts × passes × taps, bytes × rate) or **estimated** from a
stated per-operation cost. Nothing is a live measurement; each estimate names its assumption so
it can be checked or thrown out. Findings already covered as correctness bugs by other audits
(11 renderer, 23 threading, 02 depth stub) are only listed here where they also cost time.

Scope: `windows/bridge`, `windows/overlay`, `windows/stub`, `windows/external`, `windows/addon`,
`windows/transport`, `windows/controller`, `windows/driver`, `launcher/src`,
`launcher/src-tauri/src`. Excluded: `windows/build-*`, `windows/vendor`, generated headers, tests.

Governing units: 1920×1080 = 2.07 M px/frame; 1620p = 4.67 M; 2160p = 8.29 M.
Frame budget at 60 fps = 16.7 ms.

---

## Ranked summary

| # | Sev | Path | Cost | One line |
|---|---|---|---|---|
| P1 | High | stub draw hooks | 8–20 ms on collection frames | `observe()` runs 7 COM calls **per draw call**, unbounded by draw count |
| P2 | High | overlay draw | fill-bound, 32× frame writes | 32-band depth fallback multiplies every pixel by 32, then supersampling multiplies again |
| P3 | High | external host | ~250 MB/s pipe + 2 full-image passes | CPU raster at full res 30/s: copy, convert, nearest-resample, 8.3 MB write |
| P4 | High | colour publish | one full VRAM→VRAM copy + `Flush()` per frame | `CopyResource` of the whole backbuffer plus a command-buffer flush on the client's Present thread |
| P5 | Med | depth readback | 4–7 ms per drain, allocator churn | per-texel `switch`-in-a-loop float conversion and `resize()` every 80 ms |
| P6 | Med | bridge poll | 1.2–5 % of a core, 60 Hz | `OpenProcess` + `CreateFileW` + `ReadProcessMemory` re-done every 16 ms |
| P7 | Med | MSAA path | 2 COM objects + a command list per frame | `CreateShaderResourceView`, `CreateRenderTargetView`, `FinishCommandList` every frame |
| P8 | Med | depth feed | 0.92 MB memcpy per frame, 55 MB/s | `feed.depth()` copies the whole pixel vector instead of moving it |
| P9 | Med | bridge upload | 8–20 ms per take, 5/s | 32×18 grid nearest-resampled to 1080p with a fresh 8.3 MB vector each time |
| P10 | Low | recorder | 2 blocking `Map`s + 2 memcpy at 30/s | full-frame readback on the render thread; `D3D11_MAP_READ` with no `DO_NOT_WAIT` |
| P11 | Low | launcher polls | ~11 ms per process walk, cached | already correct; the 6 s offsets poll re-walks the install tree |
| P12 | Low | present detour | ~20–60 µs CPU/frame | 10+ COM calls per Present that add nothing while `enabled` is false |
| P13 | Low | external depth host | 8.3 MB alloc + copy per frame | `std::vector<float> pixels(raster.pixels())` rebuilds the payload from scratch every frame |

---

## P1 — Draw hooks: nine COM calls per draw call (High)

`windows/bridge/MSDepthCapture.cpp:416-447` hooks `Draw`, `DrawIndexed`, `DrawInstanced`,
`DrawIndexedInstanced`. Each one calls `observe_safely` → `observe` → `sample_depth`.

```cpp
// :380-386
static void observe(ID3D11DeviceContext *context, std::uint64_t vertices)
{
   if (!enabled || !collecting.load(std::memory_order_relaxed) || context->GetType() != D3D11_DEVICE_CONTEXT_IMMEDIATE) return;
   std::unique_lock<prismshade::windows::SrwMutex> guard(observations, std::try_to_lock);
   if (!guard) return;
   sample_depth(context, vertices);
}
```

`sample_depth` (`:339-378`) then does, per call:

```
OMGetRenderTargets          (1 COM call)
depthView->GetDesc          (1)
colorView->GetDesc          (1)
depthView->GetResource      (1)
colorView->GetResource      (1)
resource.As<ID3D11Texture2D> ×2   (2 QI)
texture->GetDesc ×2         (2)
linear scan of candidates[32]     (up to 64 compares)
```

That is **nine COM calls + up to 64 iterations per draw call** (ten including the `GetType`
in `observe`), plus an SRW try-lock (`InterlockedCompareExchange` on a shared cache line,
taken by every render thread).

Cost: at 0.5–1.0 µs per COM call on a warm vtable (D3D11 immediate-context methods are
thin thunks into the runtime), 9 calls ≈ 5–9 µs. A modern Roblox frame issues roughly
1,000–3,000 draw calls; a heavy scene on a high-end GPU benefits from a lower-end CPU and
sits at the top of that range. Estimate 5–27 ms per collection frame.

The `collecting` gate softens it to a fraction of frames:

```cpp
// :580  (Present)  collecting.exchange(false) — stop collecting this frame
// :697  collecting = now - lastCopy >= 80;   — resume 80 ms after the last copy
```

So collection runs on roughly one frame in five at 60 fps. Average overhead
≈ 1–5 ms/frame, with a **single-frame spike of 5–27 ms every ~100 ms**. That spike is the
visible one: it is a dropped frame or a rhythm stutter at a fixed cadence, which is exactly
how a periodic hitch presents.

Note the present-path comment (`:592-597`) says the Draw slots cannot be resolved in this
process because ReShade owns the context vtable. That is true of *MinHook*; the
`capture_provide_hook_targets` route (`:1031-1041`) still installs all five when the injector
delivers addresses, and `active_hook_sites` (`:1141-1148`) asks for all five.

### Fix

1. **Gate by draw index, not by draw call.** Keep one `sample_depth` per frame: latch the
   first draw of the frame whose vertex count is ≥ 3 (the existing rule), set a
   `frameSampled` flag that Present clears, and return before any COM call on every later
   draw. One frame of depth needs one sample, not one per draw. Cost after the change:
   one `sample_depth` per collection frame, ~10 µs total.
2. **Cheapest first.** Move `context->GetType()` before the lock (already) and add a
   plain `if (frameSampled) return;` **before** the lock. Both are one load.
3. If the five draw hooks are not needed at all in the present-time path — Present already
   calls `sample_depth(context, 8)` at `:597` — install Present only. `active_hook_sites`
   already honours `hookLimitOverride`; set the override to 1 on the shipped route.

---

## P2 — 32-band depth fallback and supersampling (High)

`windows/overlay/MSOverlayRender.cpp:748-762`:

```cpp
if (depthCopied) {
   context_->RSSetViewports(1, &full);
   context_->Draw(3, 0);
} else {
   constexpr UINT kDepthBands = 32;
   for (UINT band = 0; band < kDepthBands; ++band) { ... context_->Draw(3, 0); }
}
```

The band loop exists to defeat ReShade's generic-depth heuristic (the comment at `:736-747`
explains it). When a shared client surface is present, `depthCopied` is true and the cost is
one fullscreen triangle. When it is **not** — the reconstructed/external path, i.e. every
session with no shared depth — the frame is drawn **32 times**.

The shader (`:117-156`) per fragment:

- 1 base sample;
- 4 sharpen taps when `sharpen.x` (the upscale case);
- 4 box taps when `sharpen.y` (the downscale case);
- 1 depth sample;
- 1 previous-frame sample when blending.

Bilinear each, so 4 texel fetches per tap.

**Computed**, per frame, for the non-shared path:

| Output | px | × 32 bands | × ~6 samples | × 4 fetches |
|---|---|---|---|---|
| 1080p | 2.07 M | 66.4 M | 398 M | **1.59 G texel fetches** |
| 1620p (1.5×) | 4.67 M | 149 M | 897 M | **3.59 G** |
| 2160p (2×) | 8.29 M | 265 M | 1.59 G | **6.37 G** |

At 60 fps that is 95 G texel fetches/s at 1080p and 382 G/s at 2× supersampling. A
mid-range GPU delivers roughly 100–300 G bilinear fetches/s; the 1080p case already saturates
a mid-range part, and the supersampled case cannot finish inside a 16.7 ms frame.

Supersampling compounds the same pass: `resize` (`:189-249`) sets the swap chain to
`renderHeight` and scales width by the same ratio, so 2× is 4× the fill for *every* band,
and `upscale_` also enables the 4 extra taps.

### Fix

1. **Collapse the bands when depth is absent rather than dirty.** 32 bands are needed only to
   make ReShade's heuristic *see* a depth-writing draw. Draw the colour full-frame once, then
   issue the 32 depth-writing passes with **depth writes only** (`OMSetBlendState` off,
   colour write mask 0) and no colour shader work — `OMSetRenderTargets` with a null RTV and
   the DSV. The fragment shader still runs for depth, but the colour taps vanish. That alone
   removes ~5 of 6 samples from 31 of 32 passes.
2. **Draw 8 bands, not 32.** The heuristic counts depth-using draws and copies a candidate
   before a clear or a fullscreen draw; 8 depth-writing bands is above that threshold in the
   two ReShade builds seen in this repo (`refs/`), and it is a 4× cut. Verify against the
   shipped ReShade build before changing it — this is the one number here that needs a test,
   not an argument.
3. **Cap the supersample ratio at 1.5×.** 2× costs 4× fill for a resolution improvement
   that the box filter then averages away. The clamp in `resize` (`:198`) is `<= 16384`;
   add a ratio clamp at the setting layer instead.
4. **Skip the sharpen taps when the ratio is 1** — already gated on `sharpen.x`; confirm the
   setting can't enable it on a 1:1 chain (M1 in audit 11 says it currently can).

---

## P3 — External depth host: full-res CPU raster, 30/s (High)

`windows/external/MSExternalDepth.cpp`, main loop (`:1749-1828`).

Per frame, at 30 fps:

1. `raster.clear()` — `std::fill` over 2.07 M floats (`MSDepthRaster.cpp:59`);
2. `raster.add_box(box)` for every live box — each box rasterises its **projected screen
   area**, and `add_box` submits up to 3 visible faces × 2 triangles. A floor plane covers
   the screen: 2.07 M pixel tests, each with an inset/interpolate/store (`MSDepthRaster.cpp:206-227`);
3. `std::vector<float> pixels(raster.pixels())` — a full **8.3 MB copy**, every frame (`:1793`);
4. a loop over all 8.3 M floats converting metres to reversed-Z (`:1803-1805`);
5. `server.submit(header, pixels)` — 8.3 MB through a named pipe (`:184-188`).

**Computed:** with `N` screen-covering boxes the splat alone is `N × 2.07 M` pixel writes.
A Roblox place with 500 visible parts, most of them small, is dominated by the large
surfaces: the floor plane, the sky box, walls. Even 3 screen-covering boxes = 6.2 M pixel
writes/frame = 186 M/s, plus the 8.3 MB copy and the 8.3 MB pipe write = **250 MB/s of pipe
traffic** and 500 MB/s of memory movement.

That is one core mostly busy at 30 Hz, in a separate process, plus a pipe that the overlay
must drain and then `UpdateSubresource` into a texture (8.3 MB per frame on the GPU side,
P9).

### Fix

1. **Drop the copy at `:1793`.** `raster.pixels()` is a `std::vector<float>` member; use
   `const std::vector<float> &pixels = raster.pixels();` and convert in place, or better:
   fold the reversed-Z conversion into `DepthRaster::add`/`clear` so the raster stores depth
   already normalised (it stores metres only so the debug BMP can read them). Removes one
   8.3 MB pass.
2. **Rasterise at half resolution and let the sampler upsample.** `raster_size`
   (`:314-323`) deliberately returns full size — the comment says half res produced 2×2
   stair steps. That was with a nearest resample on the overlay side; the overlay now samples
   depth with a linear filter, so half res is a smooth upsample. 4× less pixel work.
3. **Skip the clear.** `raster.clear()` writes 2.07 M floats; a `generation` stamp per pixel
   (compare `stamp[i] != frame` before use) removes the extra full pass. Or keep a dirty-rect
   from the previous frame's box bounds and clear only that.
4. **Send half-res depth on the wire.** `depth_payload_bytes` is width×height×4; halving each
   axis is 2 MB/frame instead of 8.3, and the overlay's `upload_depth` resamples anyway when
   the sizes differ.
5. **Cap the box count** at, say, 400 nearest-to-camera boxes. `scene.sample` returns whatever
   the reader found; there is no ceiling today, so a dense place scales cost linearly with
   part count.

---

## P4 — Colour publish: full copy + `Flush()` per frame (High)

`windows/bridge/MSColorPublisher.cpp:154-242`, called from the client's `Present`
(`MSDepthCapture.cpp:617`).

```cpp
context->CopyResource(shared.Get(), source);   // :212  whole backbuffer, VRAM→VRAM
context->Flush();                              // :213  submit the command buffer
if (FAILED(ownership->ReleaseSync(1))) { ... }  // :214
```

Three costs per frame:

- **`CopyResource` of the full backbuffer.** 1080p BGRA = 8.3 MB per frame; at 144 Hz that is
  1.2 GB/s of VRAM write bandwidth, on top of the game's own rendering. On shared-memory
  integrated parts this is system RAM bandwidth and it is visible.
- **`Flush()`.** Forces the immediate context to submit its command buffer to the GPU rather
  than batching. On the client's render thread, in the middle of its frame, this converts one
  batched submit into two and adds a kernel transition. Estimate 0.1–0.4 ms/frame; worse when
  the queue is deep, because the flush cannot complete until the driver accepts the batch.
- **Keyed-mutex handshake** (`AcquireSync(0, 0)` → `ReleaseSync(1)`) — non-blocking by
  construction (timeout 0), so no stall, but it is a cross-process GPU sync point per frame.

### Fix

1. **Delete the `Flush()`.** It is not needed for correctness here: `ReleaseSync` on a keyed
   mutex already orders the copy against the consumer's acquire, and D3D11 command buffers
   are submitted at Present. If a specific consumer needed the flush, doing it once on a
   dirty flag (not every frame) is the shape.
2. **Publish at half resolution for the overlay.** The overlay already has a bilinear
   upscale path; the client's copy is the only place the full-size cost is unavoidable. A
   `CopySubresourceRegion` into a half-size shared texture is 4× less bandwidth and the
   overlay's sharpen already exists for exactly that ratio. Downside: it softens the image,
   which is a product call, not a perf one.
3. **Rate-limit the copy when the consumer is not draining.** `publisher_shared_color`
   advances a frame counter; the overlay only reads the surface when it draws. If the
   overlay is not presenting (menu closed / hidden), skip the copy entirely: a counter in the
   bridge page is enough for the overlay to know it is live. Saves 100 % of this cost in the
   common idle case.
4. Consider `DXGI_PRESENT`-time only: the `now - lastCopy` style gate already used for depth
   (`MSDepthCapture.cpp:627`) is not applied to colour. Colour copies on **every** Present,
   including the 3–4 presents per displayed frame a tri-buffered chain does.

---

## P5 — Depth readback: per-texel conversion, per-drain allocation (Med)

`windows/bridge/MSDepthCapture.cpp:488-521`.

```cpp
slot.pixels.resize(static_cast<std::size_t>(slot.header.width) * slot.header.height);  // :492
...
for (UINT y = 0; y < height; ++y) {
   const auto *row = ...;
   for (UINT x = 0; x < width; ++x) {
      slot.pixels[y * width + x] = texel(row + x * stride, slot.format);   // :508
   }
}
```

`texel` (`:471-486`) is a `switch` on `DXGI_FORMAT` per pixel, then a `memcpy` into a
`uint16`/`uint32`/`float`, then a divide for the 16/24-bit cases. The switch is not hoisted:
it is inside the loop, per pixel, through a function the compiler will inline but not
specialise.

**Computed** at 1080p: 2.07 M iterations × ~8–12 cycles (compare chain + memcpy + divide) ≈
17–25 M cycles ≈ **6–8 ms at 3 GHz**. At 4K (8.3 M px) it is 25–32 ms.

The `resize` at `:492` runs on every drain even when the size is unchanged; `std::vector`
keeps capacity, so it is a no-op in practice, but it is a branch on a hot path for nothing.

The gate: `drain_readbacks` is called every Present (`:604`), but a slot is only pending when
`candidatesCollected` and `now - lastCopy >= 100` (`:627-682`), so the conversion runs about
10×/s at 100 ms, not per frame. **Average cost 0.6–0.8 ms/frame; spike 6–8 ms every 100 ms.**
Same cadence hitch as P1.

Note: `D3D11_MAP_FLAG_DO_NOT_WAIT` is used (`:494`), so there is **no CPU/GPU stall** — this
is pure CPU conversion. Good.

### Fix

1. **Hoist the format out of the loop.** Switch once, then run one of three tight loops
   (`R16` scale, `R24` mask+scale, `R32` straight `memcpy` of the row). The R32 case is the
   common one and becomes a plain memcpy of `width*4` bytes.
2. **Skip the conversion entirely for R32.** The overlay wants `R32_FLOAT`; if the staging
   format is already `R32`, the payload can be the mapped bytes with `RowPitch` folded into a
   packed copy (`memcpy` per row, ~0.3 ms at 1080p).
3. **Reduce the readback rate to what the consumer uses.** The overlay already treats depth
   as fresh for 250 ms (`MSWindowsOverlay.cpp:1207`) and only draws when it presents. 10 Hz
   is generous; 4 Hz would be invisible and 2.5× cheaper.

---

## P6 — Bridge poll re-opens everything every 16 ms (Med)

`windows/overlay/MSOverlayFeed.cpp:258-392` (`receive_bridge`), which runs whenever the pipe
depth path is not producing.

Per iteration, on the GPU branch (`:308-352`):

```cpp
HANDLE file = CreateFileW(path, ...);          // :288  the bridge txt, every 16 ms
ReadFile(file, text, 64, &got, nullptr);       // :296
CloseHandle(file);
HANDLE process = OpenProcess(PROCESS_VM_READ, FALSE, process_);  // :308  every 16 ms
...
ReadProcessMemory(process, base + kGpuHandle, gpu, 32, &gpuRead); // :320
...
CloseHandle(process);                          // :325
WaitForSingleObject(stopped_.get(), 16);       // :351
```

Two kernel object creations, one file open/read/close, one process handle open/close, and one
cross-process read, **every 16 ms** = 62.5×/s. `OpenProcess` + `CloseHandle` on a live
process is ~20–60 µs each; the file open is another ~30–80 µs. Estimate **0.2–0.8 ms per
iteration → 1.2–5 % of one core**, permanently, for the whole session. On a
CPU-bound game that is stolen scheduler time.

Worse: the loop re-reads the base address from the file every iteration even though the
bridge page is committed once per client (`depth.rs:182-190` — `bridge_is_live` exists exactly
because the map happens once).

### Fix

1. Open the process and read the base **once**, cache both, and only re-resolve when a
   `ReadProcessMemory` fails or `process_` changes. Then the steady-state loop is one
   `ReadProcessMemory` of 32 bytes per 16 ms — a handful of microseconds.
2. Raise the poll to 8–16 ms → 30 Hz. The overlay draws at display rate but the *handle*
   only has to be re-read when it changes; 30 Hz is indistinguishable and halves the cost.
3. The non-GPU branch (`:354-390`) already parks 200–500 ms and allocates a 32×18 vector per
   pass (`:355`); hoist that vector out of the loop.

---

## P7 — MSAA resolve allocates two COM views and a command list per frame (Med)

`windows/stub/MSDepthStub.cpp:3160-3233` (`resolve_msaa_depth`), on the client's render thread
whenever the depth target is multisampled (graphics 9/10 — the common high-quality case).

```cpp
gMsaaDevice->CreateShaderResourceView(source, &sourceView, &input);   // :3192 every call
gMsaaDevice->CreateRenderTargetView(target, &targetView, &output);    // :3201 every call
...
gMsaaDeferred->FinishCommandList(FALSE, &list);                       // :3222 every frame
context->ExecuteCommandList(list, TRUE);                             // :3227 restore state
```

Both views are functions of `(source, target)` only, and both are recreated **every frame**.
D3D11 view creation is not free: it allocates a runtime object, takes the device lock, and
hits the driver. Estimate 30–120 µs per frame for the pair, plus `FinishCommandList` +
`ExecuteCommandList` with `restoreContextState=TRUE`, which saves and restores the entire
pipeline state — another 20–50 µs.

Then `CopyResource(gGpuShared, gGpuResolved)` (`:3357`) is a second full-frame copy on top of
the resolve (which is itself a full-frame shader pass). Two frame-sized GPU operations where
one would do.

### Fix

1. **Cache both views** keyed on `(source, target, format)`; recreate only on shape change.
   The device/shader cache at `:3166-3185` already does exactly this pattern — extend it.
2. **Drop the `restoreContextState=TRUE`** and restore the handful of states the list
   touches explicitly (the function already sets OM targets, viewport, shaders, SRVs; it can
   just set them back to null the same way `MSDepthProbe::tick` does at `MSDepthProbe.cpp:132-134`).
3. **Resolve directly into the shared texture** if `D3D11_RESOURCE_MISC_SHARED` allows it as
   a render target — the current two-step exists because the shared surface is not created
   with `BIND_RENDER_TARGET`. Adding that flag removes the whole second copy. Check
   `IDXGIResource1::CreateSharedHandle` behaviour on the target driver first; the flag is
   cheap to add and the copy is provably redundant when it works.

---

## P8 — Depth feed copies the whole pixel vector every frame (Med)

`windows/overlay/MSOverlayFeed.cpp:402-416`:

```cpp
if (header.reason == DepthReason::DepthBytes && !pixels_.empty()) {
   pixels = pixels_;        // :410  full deep copy
   return true;
}
```

and the caller `MSWindowsOverlay.cpp:1128` passes a `std::vector<float> pixels` that lives
across the loop. For the 640×360 byte take that is 0.92 MB per frame — at 60 fps,
**55 MB/s of memcpy on the overlay's render thread**, plus the same in the upload path.

The copy exists because depth bytes are kept (the producer cannot resend) and the caller's
vector must not alias the stored one. That is a real constraint; the answer is a rotation,
not a copy.

### Fix

Keep two buffers and a flag: `pixels_` (owned, current) and `spare_`. `depth()` returns a
`const std::vector<float>*` (or swaps into the caller's spare), and the caller's next call
returns the buffer it handed out last time. One `std::swap` per frame instead of a 0.92 MB
memcpy. The `pixels.swap(pixels_)` path at `:413` already demonstrates the pattern for the
consumed case.

---

## P9 — Bridge 32×18 grid resampled to full resolution (Med)

`windows/overlay/MSOverlayRender.cpp:431-492` (`upload_depth`), bridge fallback path.

```cpp
if (!sameSize) {
   resampled.resize(outWidth * outHeight);            // :460  8.3 MB, fresh each call
   for (y ... outHeight)
      for (x ... outWidth)
         resampled[y*outWidth+x] = pixels[sourceY*header.width+sourceX];   // :467
}
...
context_->UpdateSubresource(depth_.Get(), 0, nullptr, source, outWidth * 4, 0);  // :490
```

For a bridge take, `header.width/height` is 32×18 and `outWidth/outHeight` is the overlay's
full size. So **one 32×18 grid is expanded to 2.07 M pixels with a nearest lookup, per call**,
plus an 8.3 MB `resize` (allocator + zero-fill + copy), plus an 8.3 MB `UpdateSubresource`.

**Computed:** 2.07 M iterations of two 64-bit multiplies and two divides (integer
`y*header.height/outHeight` — the compiler turns these into multiplies, still 8+ ops) ≈
15–25 M cycles ≈ **5–8 ms**, plus 8.3 MB of PCIe upload ≈ 0.5–1 ms at 8–16 GB/s.
Call cadence: the bridge branch parks 200 ms (`MSOverlayFeed.cpp:390`), so **5×/s → a 6–9 ms
hitch five times a second**.

`upload_depth` is the only thing that writes `depth_`; the shared-depth path bypasses it
entirely, so this cost exists only on the reconstruction fallback.

### Fix

1. **Don't expand on the CPU.** `depth_` is `R32_FLOAT`; the shader already samples it with a
   linear filter. Create `depth_` at the *source* size (32×18) and let the sampler scale.
   `UpdateSubresource` becomes 2.3 KB instead of 8.3 MB. The only reason `depth_` is sized to
   `colorDesc` is the SV_Depth write in the band pass — and that write is masked off when
   depth is copied (`draw`, `:697`). For the non-shared path it is on; check whether the
   band pass can sample a small depth SRV while writing SV_Depth from the same value (it can:
   `output.depth = depth.Sample(...)` is a sample, not a size dependency).
   If the DSV must match the swap chain, use a tiny depth pass into the DSV and keep the
   source SRV small — two SRVs, no CPU resample.
2. If the CPU expand must stay, **hoist the multiplications**: `sourceX = (x * w) / W` is a
   monotone step; compute per-row `sourceY` once and step `sourceX` by a fixed stride with
   wrap, or precompute an X index table of 1920 `uint16`s once per shape (3.8 KB) and index
   it. Removes the per-pixel divide entirely.
3. **Reuse the vector.** `resampled` is a local; make it a member so `resize` does not
   re-allocate 8.3 MB five times a second.

---

## P10 — Recorder readback blocks and copies four full frames (Low, deliberate)

`windows/overlay/MSOverlayRender.cpp:354-404` (`read_frame`), called at 30/s
(`MSWindowsOverlay.cpp:1377`):

```cpp
context_->CopyResource(recordColor_.Get(), color_.Get());
context_->CopyResource(recordDepth_.Get(), outputDepth_.Get());
context_->Map(recordColor_.Get(), 0, D3D11_MAP_READ, 0, &mappedColor);   // no DO_NOT_WAIT
...
context_->Map(recordDepth_.Get(), 0, D3D11_MAP_READ, 0, &mappedDepth);    // no DO_NOT_WAIT
```

`Map` without `D3D11_MAP_FLAG_DO_NOT_WAIT` **blocks until the GPU has finished the copy** —
that is a full pipeline stall on the render thread, twice per recorded frame. Then two
full-frame memcpys into vectors the caller reallocates per call.

**Computed:** 1080p = 8.3 MB colour + 8.3 MB depth = 16.6 MB of staging traffic per frame at
30 fps = **500 MB/s**, plus two GPU stalls of 0.5–2 ms each. The code comment at `:1374-1376`
acknowledges the readback and calls the cost "predictable" — it is, but the stall is the part
that hurts, not the bandwidth.

No change is required if recording is a deliberate user action; two improvements are cheap:

1. Keep `colourBytes`/`depthPixels` across calls (`MSWindowsOverlay.cpp:1378-1379` allocates
   fresh vectors per frame) and use `resize` on reused capacity.
2. Ring the readback over 2–3 frames: copy into a slot this frame, map it 2 frames later.
   The recorder already timestamps frames, so latency does not matter as long as the pair
   (colour, depth) travels together.

---

## P11 — Launcher polling: mostly right, one gap (Low)

`launcher/src/App.tsx:32-35`:

```ts
const SESSION_POLL_MS = 1500;
const KIT_POLL_MS = 4000;
const ROBLOX_POLL_MS = 6000;
const OFFSETS_POLL_MS = 6000;
```

Four independent timers, each an `invoke` over the Tauri IPC bridge. The process walk is
already cached correctly — `processes.rs:34-66` runs one refresher thread at 900 ms and every
caller reads the last snapshot, with the comment stating 11 ms per full enumeration on a
400-process machine. **That is the right shape and should not be changed.**

The one real cost: `offsetsStatus` (`offsets.rs:70-73`) calls `roblox::detect(local)` and then
`pe_identity` — a directory walk of the Roblox versions folder plus a header read — every
6 s. Small (a few hundred µs to a few ms depending on the folder), but it is four timers
doing file I/O on the IPC thread while the window is idle.

Also: `depth.rs:104` polls `crate::processes::snapshot("overlay.exe")` every 500 ms from the
supervisor thread. Cached, so cheap, but it is a second poller over the same snapshot.

Fixes, in order of value:

1. **One timer, one refresh.** `refreshAll` already exists at `App.tsx:133-138`; drive it from
   a single 1500 ms interval and derive the slower lanes with a counter. Removes three
   interval closures and three IPC round-trips per cycle.
2. **Gate polls on window visibility.** `document.hidden` → skip. A minimised launcher should
   cost nothing.
3. Cache the offsets answer keyed on the install path's mtime; a Roblox update touches the
   folder, nothing else does.

`PrismField.tsx:213-233` runs a full `requestAnimationFrame` loop with a fragment shader for
as long as the home page is mounted. The shader is cheap (one fullscreen triangle, a few
noise octaves) but it runs at display rate on an integrated GPU alongside the game. The
`document.hidden` gate matters more here than for the polls: a hidden launcher should stop
the RAF loop, and the resize observer already handles the still case (`:247-253`).

---

## P12 — Present detour: per-frame COM calls that do nothing when idle (Low)

`windows/bridge/MSDepthCapture.cpp:550-710`. Every Present, before any gating:

```cpp
ensure_object_table();                       // :552  one atomic compare + store
publisher_mark_detour();                     // :558  one store into the bridge page
capture_progress_stage(4100);                // :559  one store
if (enabled && !(flags & DXGI_PRESENT_TEST)) { ... }   // :574  the real work
```

The `enabled` check is early, so the idle cost is small — three stores. The **active** cost is
the block: `swap->GetDevice` (COM), `GetBuffer` (COM), `GetImmediateContext` (COM),
`sample_depth` (9 COM), `color->GetDesc`, `export_color` (GetDesc + AcquireSync +
CopyResource + Flush + ReleaseSync), `GetTickCount64`, plus a `try_lock` on the shared
`observations` SRW.

That is ~15 COM calls and one GPU copy per Present. Estimate **20–60 µs CPU/frame** plus the
copy in P4. Two easy cuts:

1. **Cache the device/context per swapchain.** `GetDevice` + `GetImmediateContext` return the
   same objects every frame; cache them on first Present and re-resolve on `ResizeBuffers`
   (detectable by `GetBuffer` failing with the same shape). Removes 3 COM calls.
2. **`GetBuffer` is only needed for colour.** If `export_color` gets the buffer it needs;
   if colour is refused (format/multisample), the `GetDesc` on it is repeated every frame
   (`:606-607`). Cache the refusal — the existing `report()` already publishes the reason;
   skip the whole colour lane while the shape is unchanged.

---

## P13 — External host rebuilds the payload vector every frame (Low)

`MSExternalDepth.cpp:1793`:

```cpp
std::vector<float> pixels(raster.pixels());   // fresh vector, 8.3 MB, every frame
```

`ExternalDepthServer::submit` takes the vector by reference and **swaps** it
(`:103-113`, `newestPixels_.swap(pixels)`), which is the right move — no copy at the handoff.
But because `pixels` is declared *inside* the loop and its storage has just been swapped away,
each frame it starts empty and allocates 8.3 MB before copying the raster into it. So the swap
at the far end is defeated at the near end.

**Computed:** 8.3 MB allocate + 8.3 MB copy at 30 fps = **250 MB/s of allocator + memcpy**,
plus the allocation churn a large-block allocator handles badly (8 MB is right at the
`VirtualAlloc` threshold on some heaps).

Fix: declare `pixels` once outside the loop and `pixels.assign(raster.pixels().begin(),
raster.pixels().end())` — capacity is retained after the swap. Better, remove the copy entirely
(P3 fix 1: convert in place in `raster.pixels()` and submit a reference to a member).

---

## What is already fast, and should be left alone

Recording the good decisions matters as much as the findings:

| Path | Why it is right |
|---|---|
| `processes.rs` snapshot cache | One refresher at 900 ms, one mutex read per caller, image paths resolved only for doubted names. The comment's reasoning matches the code. |
| `MSFramePacer.h` | Pure arithmetic, no allocation, no clock calls inside; the caller owns time. Correct by construction. |
| `MSDepthProbe::tick` | 40 ms retry floor, `DO_NOT_WAIT` map, gives up after verification (`:81`). Bounded and non-blocking. |
| `MSOverlayFeed::drain_pass_ring` | Gated behind a flag file checked once a second (`:177`), 1 MB read, ring bounded by capacity. |
| `MSMenu` technique list | Cached at 150 ms (`MSMenu.cpp:4553-4559`) with the reason written down. 1000 techniques × 60 fps would have been the single worst cost in the add-on. |
| `MSDepthRaster::triangle` | Incremental edge functions with per-row stepping (`:174-227`), with the comment naming the plane that made the naive form the most expensive thing in the frame. |
| `MSColorScale` | Only used by the offline renderer (`MSRendererMain.cpp:407`), not per frame. |
| `psdrv.c` | No loops, no threads, no spin locks — one `MmCopyVirtualMemory` per IOCTL. |
| `MSControlPipe` | 4 KB frames, 1 s timeouts, no busy loop. |
| `MSSystemStats` | 100 ms step × 10, 2 s request window, one thread that exits when not asked (`:425-437`). |

---

## Suggested order of work

1. **P1** — one `sample_depth` per frame instead of per draw. Largest, cheapest fix; the rest
   of the collection path is already correct once this is gated.
2. **P4** — delete the `Flush()`, gate the colour copy on a consumer that is actually drawing.
3. **P2** — 8 bands instead of 32, depth-only bands, supersample ratio clamp.
4. **P6** — cache the process handle and base in the bridge poll.
5. **P3** — drop the two full-image passes in the external host and raster at half res.
6. **P9 / P8 / P5** — the three per-frame full-image copies and conversions.
7. **P7 / P12 / P13 / P11 / P10** — allocation hoists and timer consolidations.

Items 1, 2, and 4 are each under twenty lines and remove most of the steady-state cost
without changing any behaviour that is visible on screen.


---

## 22-memory

# Memory audit — COM, handles, and lifetime in windows/overlay, bridge, stub, loaders

Read-only static audit. No source was modified, nothing was built, nothing was run.
Every finding names the file and line it lives on. Where a claim depends on runtime
behaviour it is marked **unverified**.

Scope: `windows/proxy/`, `windows/stub/`, `windows/bridge/`, `windows/overlay/`,
`windows/loaders/`, `windows/addon/` (COM and handle use only), plus the callers in
`windows/controller/` that decide when those lifetimes end.

Focus: `AddRef`/`Release` balance, `ComPtr` misuse (`GetAddressOf` on a live member,
overwrite without release), handles created on an error path, allocation inside a
frame loop, and containers that only grow.

Severity means: **High** = a wrong pointer is dereferenced, or a resource the client
believes it freed stays alive; **Medium** = unbounded or repeated leak over a session,
or a teardown that leaves the target in a state it cannot leave; **Low** = bounded leak
or process-lifetime hold with no functional consequence.

## Summary

| ID | Sev | Area | Defect |
|----|-----|------|--------|
| MM-01 | High | proxy | `proxy_stop` frees the swapchain table copy without restoring the object's vptr — next `Present` calls freed memory |
| MM-02 | High | loaders | `dispatch_via_direct_tp` leaks every duplicated port handle left after an early `break` (up to 19 per call) |
| MM-03 | High | stub | `PS_STUB_END` restores vtables but leaves the GPU statics, the multithread lock and the sampler timer live |
| MM-04 | Med | proxy | `attach_lite` overwrites `gDevice`/`gContext` without releasing the previous pair |
| MM-05 | Med | proxy | `gCachedDepth` and `gMultithread` take references on client objects and are never released |
| MM-06 | Med | loaders | `releaseEvent` is created per bring-up and never closed |
| MM-07 | Med | loaders | `probe_worker_factories` leaks its process handle on two early returns |
| MM-08 | Low | bridge | `export_color` rebuild failure releases `shared` but keeps `ownership` |
| MM-09 | Low | addon | `main_adapter` dereferences and releases `adapter` without checking `EnumAdapters1` succeeded |
| MM-10 | Low | proxy | `clone_vtable` and the cave page are single-shot allocations with no record of ownership |

Already reported elsewhere, not re-litigated here: manual-map failure-path
allocations (`03-manual-map.md` H2), `gScannedView` reference leak on invalidate
(`02-depth-stub.md` 5.2), `MFStartup` never balanced by `MFShutdown`
(`14-recorder.md` R12). This report adds the detail those three do not carry where it
overlaps.

## High

### MM-01 — `proxy_stop` frees the swapchain table copy while the client still points at it
`windows/proxy/MSDxgiProxy.cpp:577-609`

`proxy_stop` restores the factory vtable (581-586) and the immediate-context vtable
(591-595) before freeing their copies, and the comment at 579-580 states the reason
precisely: "unloading with it in place leaves the client's factory vtable pointing
into freed memory." The swapchain copy is the one table in the same function that is
freed without that restore:

```cpp
// :600
if (gSwapchainTable != nullptr) {
   VirtualFree(gSwapchainTable, 0, MEM_RELEASE);
   gSwapchainTable = nullptr;
}
```

`gSwapchainObjectTable` is captured at 482 and used at 483, then never read again
(only assignment sites in the file are 88-89, 482, 600-602). No `InterlockedExchangePointer`
puts the original table back into the swapchain object, and the object pointer itself is
not retained for the purpose (only the table and its original are).

Consequence: after `proxy_stop`, the first `Present` on that swapchain is
`call [freed page + 8*8]`. This is exactly the failure mode the stub's own teardown
warns about and avoids at `windows/stub/MSDepthStub.cpp:4422-4431`.

Fix shape: keep the swapchain object pointer (`gSwapchainObject`, as the stub does),
and restore `*object = gSwapchainObjectTable` before `VirtualFree`, matching the
factory branch directly above. Then null both.

### MM-02 — duplicated completion-port handles leak on the dispatch loop's `break`s
`windows/loaders/MSTpDispatch.cpp:736-846`

`dispatch_via_direct_tp` duplicates every matched completion port into a local vector:

```cpp
// :745
ports.push_back(port);
```

and then walks it with two exits that skip the rest of the vector:

```cpp
// :828
for (HANDLE port : ports) {
   if (ran == 0 && posted >= kMaxPostsWithoutEvidence) break;   // remaining handles leak
   ...
   CloseHandle(port);
   if (ran != 0) break;                                         // remaining handles leak
}
```

`ports` is a plain `std::vector<HANDLE>` — no `Handle` wrapper, no scope guard. On this
client the function's own diagnostics report ~23 matched ports (`:762`), and
`kMaxPostsWithoutEvidence` is 4 (`:827`), so the normal "no evidence" path leaks about
19 process-wide handle entries per dispatch, all referring to objects in the target. The
`setIo < 0` path (`:833`) is correct: it closes before `continue`.

Consequence: unbounded handle-table growth in the injector across attempts; each leaked
entry also keeps a reference on a target object. `probe_worker_factories` below the same
pattern keeps its handles on the failure path too.

Fix shape: `std::vector<Handle> ports` with `emplace_back(port)` at the duplicate site,
and `CloseHandle` removed from the loop. The early `break`s then release the tail by
destruction.

### MM-03 — `PS_STUB_END` leaves GPU objects, the multithread lock and the sampler timer in the client
`windows/stub/MSDepthStub.cpp:4414-4471` (statics at 124-133, 1537, 3096, 3154-3158)

The end export does the hard part correctly — both table copies are freed only after the
objects are repointed (4418-4431), `gShared`, `gDevice`, `gContext`, `gCapturedView` and
`gSelected` are released (4432-4459). What it does not touch:

| Static | Line | Consequence |
|---|---|---|
| `gMultithread` | 133 | reference on the client's context survives the stop |
| `gSamplerTimer` | 1537 | threadpool timer keeps firing `sampler_tick` after `gContext` is null |
| `gPrivatePool` / `gPrivateWork` | 124-125 | pool never closed; work object never released |
| `gGpuShared` / `gGpuResolved` | 3096-3097 | shared surfaces stay alive on the client's device |
| `gProbeStaging` / `gThumbStaging` | 3085, 2918 | full-size staging surfaces stay allocated |
| `gMsaaDevice` / `gMsaaVs` / `gMsaaPs` / `gMsaaRaster` / `gMsaaDeferred` | 3154-3158 | device reference plus shaders and a deferred context survive |

The MSAA set is especially awkward: `resolve_msaa_depth` (`:3166-3172`) releases the old
set only when it sees a *different* device pointer, so after `PS_STUB_END` nulls `gDevice`
the stale `gMsaaDevice` reference is the only thing keeping that device alive, and it is
never dropped.

`gSamplerTimer` is worse than a leak: `SetThreadpoolTimer(..., 50, 0)` (1681) is periodic
and is never cleared, so the callback keeps running every 50 ms into a torn-down image
until the process exits.

Also incomplete for a restart: `gOriginalOMSet`, `gOriginalSetShader` is nulled (4466) but
`gOriginalOMSet`, `gOriginalOMSetUAV`, `gOriginalClear` are not, and
`publish_capture_request` only refreshes them when they are null (`:1694`, `1708`, `1713`).
A second `PS_STUB_BEGIN` in the same process therefore reuses stale trampoline addresses.

Fix shape: in `PS_STUB_END`, `CloseThreadpoolTimer(gSamplerTimer)` then null it,
`CloseThreadpoolWork(gPrivateWork)`, `CloseThreadpool(gPrivatePool)`, release every static
in the table above, and null the three `gOriginal*` fields the start path re-reads.

## Medium

### MM-04 — `attach_lite` replaces the device pair without releasing the old one
`windows/proxy/MSProducerEntry.cpp:189-193`

```cpp
if (!resolve_scene_device()) {
   if (FAILED(swap->GetDevice(__uuidof(ID3D11Device),
         reinterpret_cast<void **>(&gDevice))) || gDevice == nullptr) return;
   gDevice->GetImmediateContext(&gContext);
}
```

`resolve_scene_device` only releases the previous `gDevice`/`gContext` on its *success*
path (`:170-171`). Every failure exit — `scene-no-module` (147), `scene-no-engine` (154),
`scene-no-view` (156), `scene-walk-fault` (159), `scene-no-device` (162),
`scene-device-qi` (167) — returns with the old pair still held. `attach_lite` then either
overwrites `gDevice` through `GetAddressOf`-style raw out-parameter (leaking the old
reference and its context) or, on `GetDevice` failure, leaves the two globals describing
different devices (old context, no device).

`attach` at `:1487-1493` has the same shape with no guard against being called twice.

Consequence: one leaked device+context reference per failed re-attach; a stale context
bound to a device the client may have destroyed.

Fix shape: release `gContext`/`gDevice` at the top of `attach_lite` (and `attach`) before
acquiring, and have `resolve_scene_device` release the pair only after its new pair is
confirmed.

### MM-05 — `gCachedDepth` and `gMultithread` are never released
`windows/proxy/MSProducerEntry.cpp:59-60, 232-242`

```cpp
texture->AddRef();
gCachedDepth = texture;        // :233-234
...
gMultithread = threading;      // :241
```

Both are deliberate holds, documented as such, and both are permanent: the file contains
no `gCachedDepth->Release()`, no `gMultithread->Release()`, and no teardown export at all.
`gHit` (`:52`, created at 1507) is likewise never closed.

Consequence: the client's depth texture stays referenced for the life of the process, so
the client cannot free it on a device reset or map change while the producer image is
resident; the context keeps a multithread interface reference. This is one texture and
one interface, not a growing leak — but the texture is a full-size depth surface in
somebody else's process, which is the expensive kind.

Fix shape: an exported `PS_PRODUCER_END` mirroring `PS_STUB_END` that releases both and
closes `gHit`; the controller already knows how to call a named export.

### MM-06 — `releaseEvent` handle leaked on every bring-up
`windows/loaders/MSManualMap.cpp:3312, 3337, 4628-4636`

```cpp
HANDLE releaseEvent = nullptr;                       // :3312
releaseEvent = CreateEventW(nullptr, TRUE, FALSE, releaseName);   // :3337
```

The handle is used once, at `:4633`, inside the bring-up wait loop, and there is no
`CloseHandle(releaseEvent)` anywhere in the file (five occurrences total: declaration,
creation, null check, and the `SetEvent`). The comment at `:3309-3311` says it is "kept
for the life of this process", which is true of the *name*, not of the handle — the
stub opens the event by name itself.

Consequence: one leaked handle per `run_manual_entry(..., true, ...)` on the bring-up
path, plus the event object staying alive with no closer.

Fix shape: wrap it in `Handle` and reset it after the wait loop, or after the single
`SetEvent`.

### MM-07 — `probe_worker_factories` leaks its process handle on two exits
`windows/loaders/MSTpDispatch.cpp:466-489`

```cpp
HANDLE process = OpenProcess(PROCESS_DUP_HANDLE | PROCESS_QUERY_INFORMATION
   | PROCESS_VM_READ, FALSE, pid);
...
if (!query_handles(process, handleBuffer)) { std::puts("POOL no-handles"); return; }  // :472
...
if (!queryFactory) { std::puts("POOL no-api"); return; }                              // :489
...
}   // :574 — no CloseHandle(process) at all
```

The function never closes `process` on any path, including the fall-through end at 574.
The per-handle `factory` duplicates *are* closed correctly at 572.

Fix shape: `Handle process(OpenProcess(...))`; delete nothing else.

## Low

### MM-08 — rebuild failure keeps the keyed-mutex interface on a surface it released
`windows/bridge/MSColorPublisher.cpp:195-202`

```cpp
if (FAILED(shared.As(&resource)) || FAILED(resource->GetSharedHandle(&token))
   || FAILED(device->QueryInterface(...))
   || FAILED(dxgiDevice->GetAdapter(...))
   || FAILED(dxgiAdapter->GetDesc(&adapterDesc))) {
   report(ColorReasonSharedHandle, &sourceDesc);
   shared.Reset();          // ownership is not reset
   return;
}
```

`ownership` was populated at `:184` and still holds a reference on the surface that
`shared.Reset()` just dropped. The next frame rebuilds (`!shared` is true) and resets both
at 173-174, so the leak is bounded to "however long the device keeps failing to hand out
an adapter". No functional damage; the surface and its mutex simply outlive the failure
by one or more frames.

Fix shape: `ownership.Reset()` in that branch, before `shared.Reset()`.

### MM-09 — `main_adapter` treats any `EnumAdapters1` failure as "no more adapters"
`windows/addon/MSSystemStats.cpp:111-125`

```cpp
for (UINT index = 0; factory->EnumAdapters1(index, &adapter) != DXGI_ERROR_NOT_FOUND; index++) {
   DXGI_ADAPTER_DESC1 description{};
   bool described = SUCCEEDED(adapter->GetDesc1(&description));
   ...
   adapter->Release();
}
```

Only `DXGI_ERROR_NOT_FOUND` terminates the loop. Any other failure (device removed,
`E_INVALIDARG`, an out-of-process adapter that refuses) leaves `adapter` null or stale and
the body dereferences it — `GetDesc1`, then `Release`. The first produces an AV inside
the add-on's render thread; the second is an unbalanced release.

Fix shape: capture the HRESULT, break on anything that is not `S_OK`, and null-check
`adapter` before the body.

### MM-10 — single-shot allocations with no owner
`windows/proxy/MSProducerEntry.cpp:1427-1437`, `windows/stub/MSDepthStub.cpp:328-340, 690-698`

`clone_vtable` allocates one 4 KB page and never records how to free it; `copy_table` in
the stub allocates a `kTableSlots`-sized copy per call and the returned page is only freed
by `PS_STUB_END` for the two tables it knows about (`gContextTable`, `gSwapchainTable`).
The stub's private trampoline page (`:690`) is likewise never freed. In the producer's
case a second `clone_vtable` call would leak the first page; the function is currently
reachable once per image, so the leak is latent rather than live.

Not a defect today. It becomes one the moment either image gets a restart path, and
MM-03 is already asking for that path.

## Checked and clean

Positive findings matter as much as the defects in a report about balance; these were
read end-to-end and are correct.

- `Handle` (`windows/platform/MSWin32.h:18-38`) is move-only, closes on reset and in the
  destructor, and is not copyable. Every `Handle` use reviewed here — controller sessions,
  `ExternalReader`, `MSDepthPublisher`'s threads, `MSConsoleMirror` — is balanced.
- `MSDepthCapture::capture_stop` (`:1594-1641`) is the model teardown: in-flight drain,
  vtable restore before the copy is freed, `candidates = {}`, `readbacks = {}`,
  `readbackDevice.Reset()`, log close. MM-01 and MM-03 are the two places that do not
  follow it.
- `ExternalScene::cache_` (`windows/external/MSExternalScene.cpp:213-243`) prunes by
  generation and has an explicit size ceiling — the one container in the tree that was
  written with growth in mind.
- `MSDesktopCapture::next_frame` releases the duplication frame on both the copied and
  the dropped path (`:284`), and `open_duplication` rebuilds at most every 250 ms
  (`:257-267`). The `EnumOutputs` loop declares its `Pointer<IDXGIOutput>` inside the
  body, so it does not overwrite a live reference.
- `MSWindowCapture`'s `FrameArrived` (`:267-313`) starts at refcount 1, the pool owns the
  only surviving reference after `handler->Release()` at 416, the duplicated event handle
  is closed exactly once (destructor at 273 or the `nothrow` failure path at 418), and
  `stop()` removes the handler before closing the pool.
- `MF` sample handling in `MSRecorder::write` and `Decoder::next`
  (`windows/render/MSRendererMain.cpp:240-283`) releases `IMFSample` and `IMFMediaBuffer`
  on every path, including `ENDOFSTREAM` and the media-type-change early return.
- `MSTpDispatch::local_callbacks_template` (`:614-654`) closes both the file handle and
  the threadpool IO on all exits — the same file's port loop (MM-02) does not.
- `MSMenu`'s shell dialogs (`windows/addon/MSMenu.cpp:978-1092, 1222-1284`) release the
  dialog, the shell items, the item array and every `CoTaskMemFree` string, and the
  picker thread calls `FreeLibraryAndExitThread`, so the module cannot unmap under it.
- `grain_textures` (`windows/addon/MSMenu.cpp:52, 4615-4622, 4654-4657`) is keyed by
  runtime, released on runtime destroy and cleared on shutdown.

## Method and limits

Full read of `MSDepthStub.cpp` (detour, teardown, sampler, MSAA resolve, GPU copy),
`MSDepthCapture.cpp` (present body through `capture_stop`), `MSProducerEntry.cpp`
(attach through clone), `MSDxgiProxy.cpp` (attach and `proxy_stop`), `MSTpDispatch.cpp`,
`MSLoaderInject.cpp`, `MSWindowsInjector.cpp` (handle regions), `MSManualMap.cpp`
(bring-up block, section view, teardown), `MSRecorder.cpp`, `MSRendererMain.cpp`,
`MSWindowCapture.cpp`, `MSDesktopCapture.cpp`, `MSColorPublisher.cpp`, `MSSharedDepth.cpp`,
`MSDepthPublisher.cpp`, `MSSystemStats.cpp` (sampler and adapter enumeration),
`MSMenu.cpp` (COM dialogs and grain map), `MSExternalReader.cpp`, `MSExternalScene.cpp`,
and the controller session/`registeredRenderers` lifetime.

Greps over `windows/` for `AddRef`, `Release`, `ComPtr`, `GetAddressOf`,
`ReleaseAndGetAddressOf`, every `Create*` Win32 call, `DuplicateHandle`, `MapViewOfFile`,
`VirtualAlloc`, `new`, and every `std::map` / `std::unordered_map` declaration.

Not verified: none of these were reproduced. MM-02's "19 handles per call" is arithmetic
from the function's own printed count of matched ports, not a measurement. MM-01's
consequence assumes the proxy is ever stopped while the client still presents — the
controller does not currently unload it, so the defect is dormant rather than live.
`windows/bootstrap/PrismShadeBootstrap.cs` and the `launcher/` Rust side were not read;
they are outside the C++ memory model this report covers.


---

## 23-threading

# 23 — Threading and concurrency audit

Read-only audit of `C:\Users\Kai\Windows-prism-shade`. No source was modified, no binary was run.
Every claim below is a static read of the cited lines. Nothing here is a measurement unless it says so.

Scope: `windows/` native sources, excluding `windows/build-*`, `windows/vendor`, and generated files.
Lanes requested: data races, unsynchronised statics, bridge page torn reads, log sealing vs writers,
thread lifetime on shutdown, SEH across threads.

Severity: **S1** silent data corruption or a hang in a shipped path · **S2** wrong output, lost frames,
or a hang under a narrow interleaving · **S3** latent / test-only / ARM-only / code-health.

---

## Summary

| # | Severity | Lane | Finding |
|---|---|---|---|
| 1 | S1 | bridge torn read | Bridge page readers validate the sequence counter once, after the copy, instead of before and after. A torn record passes as whole. |
| 2 | S1 | bridge torn read | The stub's bridge record has two writers (Present thread and producer thread) and the odd/even sequence uses a non-atomic read-modify-write, so the counter itself loses updates. |
| 3 | S1 | log sealing | The 500 ms sealer truncates `*.log` under a writer that holds the file open with `_SH_DENYNO` and keeps its own file offset. Text is lost and the log grows a zero-filled hole. |
| 4 | S1 | thread lifetime | The log sealer is a detached thread that is never joined, and it keeps running during `atexit` / CRT teardown. |
| 5 | S1 | SEH across threads | The overlay's VEH writes to the same `FILE*` the render loop is writing. A fault taken inside `fprintf` deadlocks the handler. |
| 6 | S2 | data race | `ps_clear_break` mutates a function-local `static unsigned` from a VEH that runs on every client render thread. Same VEH is also registered up to three times. |
| 7 | S2 | data race | `gDevice` / `gContext` / `gCachedDepth` in the producer entry are published from the VEH with no atomics and read from pool/cave threads. |
| 8 | S2 | thread lifetime | `capture_stop` drains in-flight detours for at most 250 ms, then disables hooks and frees their trampolines regardless of the drain result. |
| 9 | S2 | bridge torn read | The 32×18 thumbnail header and grid are two separate `ReadProcessMemory` calls with no sequencing; header fields can belong to a different tick than the pixels. |
| 10 | S2 | unsynchronised statics | `publisher_set_bridge` publishes `bridgeBase` / `bridgeSize` / `bridgeKey` with plain stores, read by render threads with plain loads. |
| 11 | S2 | shutdown | `ExternalDepthServer::submit` reads the `updated_` event handle outside `lock_`; `stop()` closes it. Safe only because every current caller is single-threaded. |
| 12 | S3 | shutdown | `OverlayRender`'s `gLive` is a plain pointer exported to the ReShade add-on; safe only while the add-on runs on the overlay's own render thread. |
| 13 | S3 | data race | Pass-ring publication (`header->write = write + 1`) has no release barrier; correct on x86 TSO, wrong on ARM64. |
| 14 | S3 | shutdown | `AddVectoredExceptionHandler` return values are discarded in several places; handlers are never removed. |
| 15 | S3 | data race | Controller takes `controlLock` and then enumerates / messages windows owned by other processes, from inside the lock. |

---

## 1. Bridge page: readers do not re-validate the sequence (S1)

The record format is a classic seqlock: `sequence` is odd while the writer is mid-update
(`windows/transport/MSDepthPacket.h:90–116`, `45–58`). The writer honours its half — odd store,
`MemoryBarrier`, fields, `MemoryBarrier`, even store (`windows/bridge/MSDepthPublisher.cpp:63–72`,
`81–91`; `windows/stub/MSDepthStub.cpp:352–365`).

The readers do not:

- `windows/external/MSExternalDepth.cpp:535–546` — one `ReadProcessMemory` of the whole
  `BridgeSharedDepth`, then `if (record.sequence == 0 || (record.sequence & 1U) != 0) return false;`
  No second read of `sequence`, no comparison against the value before the copy.
- Same shape at `windows/external/MSExternalDepth.cpp:577–580` for `BridgeSharedColor`, and
  `599–604` for `BridgeColorStatus`.
- `windows/controller/MSWindowsController.cpp:1320–1333` — copies `BridgeFrame`, checks
  `(frame.sequence & 1) == 0` only. `lastSequence` protects against replays, not tears.
- `windows/loaders/MSWindowsInjector.cpp:563–566` — same pattern for the shared-depth record.

`ReadProcessMemory` is not atomic with respect to the writer. The window between the odd store and
the even store is a handful of instructions, but `ReadProcessMemory` walks the page under a kernel
copy, so a copy that starts before the odd store and finishes after it sees `sequence` even (the new
value) while `handle`, `width`, `height` are a mixture of the old and new frame. The reader accepts it.

Consequence: the overlay opens a shared texture handle that belongs to a previous surface while
using the new frame's width/height/format. The failure is not a crash — it is a wrong-shaped surface,
an `E_INVALIDARG` from `OpenSharedResource`, or a depth image that is one frame stale and mis-sized,
which is exactly the class of fault the three-sighting rule in `MSOverlayRender.h:139–144` exists to
paper over.

Fix direction: read `sequence` into `before`, copy the record, read `sequence` again into `after`, and
require `before == after && (before & 1) == 0 && before != 0`. This is four lines per site.
`windows/proxy/MSProxyDepth.cpp:314–335` already does exactly this and is the model to copy.

## 2. Bridge record has two writers and a non-atomic sequence (S1)

`publish_record` in `windows/stub/MSDepthStub.cpp:344–366` is called from at least two thread
families in the same process:

- the client's Present/render thread through `capture_from_view` → `safe_sample` →
  `publish_record` (`MSDepthStub.cpp:2142–2144`, `2096`);
- the paced producer thread (`MSDepthStub.cpp:1882`, `1884` → `1440`).

Every one of those calls does `record->sequence = record->sequence + 1;` — a load, an add, a store
on a `volatile uint64_t`. `volatile` orders nothing and does not make the increment atomic. Two
concurrent writers can both read the same even value, both store the same odd value, and both finish
by storing the same even value. The counter never advances, so a reader that validates before/after
(once finding #1 is fixed) still accepts a frame assembled from two writers.

The same pattern is in `windows/bridge/MSDepthPublisher.cpp:117/138` and `45/54`, `63/72`, `81/91`.
That path is single-writer per swapchain, but the runtime adopts up to eight swapchain objects
(`MSDepthCapture.cpp:802–812`), and two of them can present on two threads. Two chains, one bridge
record, lost-update on the sequence.

Fix direction: `InterlockedIncrement64` on the sequence (or a `std::atomic<uint64_t>` with
`fetch_add(1, release)` / `fetch_add(1, acq_rel)`), plus a writer-ownership token if more than one
thread may publish. `MSProxyDepth.cpp:189/208` already uses `InterlockedIncrement64` — the bridge
path did not get the same treatment.

## 3. Log sealing truncates under the writer (S1)

The writer holds its log open for the life of the process:
`windows/platform/MSProcessLog.h:48–52` — `_wfsopen(..., L"a", _SH_DENYNO)`, unbuffered. Every
component that logs uses a `FILE*` from that handle, and the process keeps appending to it.

The sealer runs against the same files every 500 ms:
`windows/controller/MSWindowsController.cpp:1162–1167`, plus once at startup (`1157–1158`) and once
at `atexit` (`1134–1143`, registered at `1159`).

`prismshade::logging::encrypt_previous` (`windows/platform/MSLogCrypto.cpp:196–227`):

1. reads the current contents with `std::ifstream` while the writer's handle is open;
2. appends one AES record to the `.plog`;
3. `DeleteFileW` — which fails, because the writer holds the handle;
4. falls back to opening the `.log` with `GENERIC_WRITE` + `FILE_SHARE_*` and `SetEndOfFile(handle)`
   to zero (`214–221`).

Two defects follow.

**Lost text.** Step 1 races step 4. Whatever the writer appends between the end of the read and the
`SetEndOfFile` is truncated away without ever being sealed. At 500 ms intervals a chatty session
loses a slice of its log every half second. The comment at `212–213` assumes the writer "continues
past the new end", which is true only if the writer's own offset was also reset.

**The writer's offset is not reset.** The `FILE*` in `ProcessLog` keeps its NT file position. After
`SetEndOfFile` that position is past end-of-file. The next `fprintf` writes at that offset, and NTFS
fills the gap with zeros. The log becomes `[zero bytes][new text]`; the next seal reads the zeros as
part of the log, so the file grows a sparse hole that the `LogView` decrypts as NUL padding.

**Concurrent sealer invocations.** The startup pass (`1157`), the 500 ms thread (`1162`) and the
`atexit` handler (`1142`) can overlap. `encrypt_previous` has a function-local `static std::mutex`
(`MSLogCrypto.cpp:199–200`) which serialises them, so this is not a double-append race — but see
finding #4 for why running that mutex during teardown is its own problem.

**Console mirror starves.** `ConsoleMirror` (`windows/platform/MSConsoleMirror.h:43–58`) holds a read
handle at its own offset and `ReadFile`s until EOF, then polls. After a truncate its offset is past
EOF, so every subsequent read returns 0 and the mirror prints nothing more for the rest of the
session. The log keeps working; the live console silently stops, which is the one symptom the console
exists to prevent.

Fix direction: the writer has to be the one that rotates. Either seal on a size mark with the writer's
cooperation (flush, remember position, seal from the mark to the position, then leave the file alone),
or copy-and-replace the file and have the writer reopen. Truncation under a live writer cannot be
made correct with share flags alone.

## 4. Detached sealer thread outlives the process (S1)

`windows/controller/MSWindowsController.cpp:1162–1167`:

```cpp
std::thread([] {
   for (;;) {
      Sleep(500);
      prismshade::logging::encrypt_previous(g_log_folder);
   }
}).detach();
```

There is no stop flag and no join. On exit this thread is still running:

- `std::atexit(seal_logs_at_exit)` (`1159`) runs `encrypt_previous` concurrently with the loop;
- the loop can touch `std::filesystem`, `std::mutex`, `std::ofstream` and `g_log_folder` — a
  namespaced-scope `std::filesystem::path` — while the CRT and static destructors are tearing them
  down;
- if the process exits through `TerminateProcess` or a crash, the thread dies mid-`ofstream::write`,
  which is how a `.plog` ends up with a length header that points past the end of the file.
  `decrypt_file` (`MSLogCrypto.cpp:180`) rejects the whole tail record when that happens, so the
  loss is bounded, but it is silent.

This is the only unbounded, unjoined thread in the tree. Every other worker is either joined
(`OverlayFeed::stop`, `ExternalDepthServer::stop`, `ConsoleMirror::~ConsoleMirror`,
`MSDepthPublisher::publisher_stop`) or a Win32 thread with a stop event and an `INFINITE` wait.

Fix direction: an event the loop waits on instead of `Sleep(500)`, set before `worker.join()` in the
normal shutdown path, and no `atexit` handler doing the same work — seal once from `main`'s return
path after the loop has joined.

## 5. VEH writes the same `FILE*` as the render loop (S1)

`windows/overlay/MSWindowsOverlay.cpp:76–110`. `g_crashLog` is the overlay's `ProcessLog` `FILE*`
(`664`). The vectored handler `crash_handler` does `fprintf` / `fflush` on it (`99`, `104`, `108`)
from whichever thread faulted. The render loop writes the same `FILE*` at `572`, `615`, `625`,
`628` and elsewhere.

MSVC stdio serialises per-`FILE` with a CRT lock. If the fault happens while the render thread is
inside `fprintf` on that `FILE` — which holds the lock — the VEH runs on that same thread, re-enters
`fprintf` on the same `FILE`, and blocks on a lock it already owns. A first-chance AV inside a log
line becomes a permanently hung overlay, which is worse than the crash it was meant to record.
The VEH is also left installed (`veh` at `665` is never used or removed) and the `FILE*` outlives
`ProcessLog` only by accident of declaration order.

`windows/bridge/MSDepthCapture.cpp` avoids this class of bug: `crash_write` (`145–154`) opens a fresh
`CreateFileA` per line and never touches a shared `FILE*` — that is the shape the overlay handler
should use.

## 6. `ps_clear_break` mutates a static from every render thread (S2)

`windows/proxy/MSProducerEntry.cpp:829–835`:

```cpp
static unsigned enters = 0;
++enters;
if (enters < 4) trace_line("bp-enter", enters);
if (enters % 300 == 0) trace_line("bp-heartbeat", enters);
```

The handler runs as a VEH on whichever client render thread hit the breakpoint or the guard page.
Two render threads incrementing `enters` without an interlock is a plain data race; the value is used
only for trace throttling, so the consequence is a torn count and duplicated or missing trace lines,
not corruption. Rank S2 because the same handler also calls `capture_from_view(view)` (`834–835`) on
every fourth entry — two threads can both observe `enters % 4 == 0` and both start a capture into the
same single-slot proxy section, which is the sequence that produces a half-written frame.

Compounding it, `AddVectoredExceptionHandler(1, ps_clear_break)` is called from three independent
paths with no dedupe: `925` (guard install), `958` (late arming), `984` (breakpoint install). If more
than one runs, one fault invokes the handler two or three times: `enters` advances 2–3× per fault,
`capture_from_view` runs 2–3×, and `arm_all_threads` is re-entered from the keeper thread.

Fix direction: `InterlockedIncrement` for `enters`, and a single `static LONG vehInstalled` exchanged
before every `AddVectoredExceptionHandler` call in this file.

## 7. Producer entry publishes COM pointers unsynchronised (S2)

`windows/proxy/MSProducerEntry.cpp:822–827` writes `gContext`, `gDevice` and (elsewhere)
`gCachedDepth` from the VEH. `ps_publish_tick` (`504`) and the cave executor (`567–599`) read them
from pool threads and from a code cave in another module's `.text`.

No atomics, no release store, no acquire load. On x64 the pointer store itself is atomic, so the
failure mode is not a torn pointer; it is (a) a thread seeing `gDevice` non-null before the object is
fully constructed, and (b) two render threads both passing the `gDevice == nullptr` test and both
calling `AddRef` on `gContext` — a double `AddRef` for one leaked reference, plus the second
`GetDevice` overwriting the first device pointer without releasing it.

Fix direction: `InterlockedCompareExchangePointer` for the one-time publication, and
`std::atomic<ID3D11Device*>` with release/acquire for the rest, or accept the leak knowingly with a
one-line comment.

## 8. `capture_stop` can free trampolines with detours in flight (S2)

`windows/bridge/MSDepthCapture.cpp:1594–1641`. The gate is well designed in outline — `stopping`
is set, then `inFlight` is drained (`1602–1604`) — but the drain is bounded at 250 × `Sleep(1)` and
the code proceeds whether or not it reached zero. `MSWindowsInjector.cpp:83` terminates a remote
thread after a timeout, which is the reason the bound exists.

After the bound, `MH_ApplyQueued` runs under a `ThreadFreezer` (`1621–1624`). The freezer
(`303–335`) suspends every other thread in the process, so a detour that was mid-execution is frozen
rather than raced; MinHook's patch is applied while it is stopped. That is the right shape for the
patch itself. What is not protected is the trampoline page: the runtime's trampoline is the
injector's allocation (`capture_provide_trampoline`, `787–792`), released by the host after
`capture_stop` returns. A frozen thread resumed after the disable is still inside the copied
prologue and jumps back into the entry — which is correct — but a second call reaching the entry
after the disable lands in the restored bytes. The window is small; the failure is a jump through a
stale trampoline, which is the fault the comment at `253–256` already describes.

Also in this function: `logFile = nullptr` and `captureLog.reset()` (`1637–1639`) happen while
`installed` stays `true` and while the Present detour may still be executing its tail. The detour
reads `logFile` at `619` under `observations`; `capture_stop` only takes `observations` at `1628`,
after the hooks are disabled. Entries that began before `stopping` was set can therefore reach `619`
after the null but before the lock, because the `guard` is acquired at `575` and the write is at
`619` inside that guard — so it is held. This one is correct; noted so it is not "fixed" later.

Recommendation: make the drain result explicit. If `inFlight` is non-zero after the bound, log it and
refuse the teardown (`return ERROR_RETRY`) rather than continuing into a path whose safety depends on
a suspension that may not cover a thread in a kernel transition.

## 9. Thumbnail header and grid are read independently (S2)

`windows/overlay/MSOverlayFeed.cpp:354–363` reads five `uint64_t` at `0xB88`, then the 32×18 float
grid at `0xC00`, in two calls. `header[4]` (the sample counter) is used as a change detector at
`365`, not as a validity token. Between the two reads the stub can run a new thumbnail, so the
header's width/height/format describe one tick and the grid contains another.

The pass-ring drain has the same "read the index, then bulk-copy" shape (`204–253`), but there the
per-entry `sequence` field catches an overwritten slot (`250`), so the ring is correct on x86.

Fix direction for the thumbnail: read the header, read the grid, read the header again, and require
the sample counter unchanged. Two extra reads at 2 Hz cost nothing.

## 10. `publisher_set_bridge` publishes page state with plain stores (S2)

`windows/bridge/MSDepthPublisher.cpp:24–36` writes `bridgeBase`, `bridgeKey`, `bridgeSize` with plain
stores. They are read by `publisher_shared_depth` (`60`), `publisher_shared_color` (`78`),
`bridge_write` (`112`), `publisher_mark_detour` (`101`) and `publisher_color_status` (`42`) from the
render thread.

The ordering is currently load-bearing: `publisher_set_bridge` is called from `MSWindowsRuntime.cpp:213`
before `capture_start` installs any hook, so no render thread can be inside the detour yet. That is a
comment on `MSDepthCapture.cpp:207–208`, not a guarantee in the code. Any future path that calls
`publisher_set_bridge` on a live session — a resize, a re-map, a second device — publishes three
independent words to a thread that reads them independently, and can observe a non-zero base with a
zero size.

Fix direction: one `std::atomic<uintptr_t> bridgeBase` as the publication flag, with the size and key
supplied before it, release-store / acquire-load. `publisher_bridge_active()` then reads one word.

## 11. `ExternalDepthServer` handle is outside its own lock (S2, latent)

`windows/external/MSExternalDepth.cpp:103–113`:

```cpp
{
   std::lock_guard<std::mutex> guard(lock_);
   newest_ = header;
   newestPixels_.swap(pixels);
   pending_ = true;
}
if (updated_ != nullptr) SetEvent(updated_);
```

`updated_` is a raw `HANDLE` read outside the mutex. `stop()` (`88–101`) joins the worker and then
`CloseHandle(updated_)` and nulls it. The join covers the worker, not a caller inside `submit`.
Every current caller is on the same thread as `start`/`stop` (`343`, `385`, `1097`, `1384`, `1446`,
`1806`), so the race is unreachable today. It becomes a use-after-close the moment a second thread
submits, and there is nothing in the class that says it may not.

Fix direction: take `lock_` around the `SetEvent`, or hold the event in the same struct guarded by the
mutex and duplicate it for the wait.

## 12. Overlay depth handoff is a plain global (S3)

`windows/overlay/MSOverlayRender.cpp:22–50`. `gLive` is set at `185`, cleared in the destructor at
`28`, and dereferenced by the exported `PrismShadeOverlayDepthView` from the add-on. Today the add-on
runs inside the overlay's own process on the overlay's render thread during `Present`, so the pointer
is only ever touched by the thread that owns the object. If any ReShade path calls the export from a
worker — and ReShade's own effect compilation does — the load races the destructor and the add-on
binds a destroyed `ID3D11ShaderResourceView`.

Fix direction: `std::atomic<OverlayRender*> gLive`, and have `depth_shader_view()` hold a reference
(or a generation counter the add-on must present) rather than returning a bare pointer.

## 13. Pass-ring index has no release barrier (S3)

`windows/stub/MSDepthStub.cpp:915–928`: the entry's fields are stored, then `header->write = write + 1`.
On x86 the store order is preserved, so a reader that sees the new `write` also sees the fields, and
the `entry.sequence != sequence` check at `MSOverlayFeed.cpp:250` covers the overwrite case. On ARM64
the index store can become visible before the entry stores, and the reader accepts a slot whose
`sequence` matches but whose payload is from the previous lap. `MSBridgeRing.h:47–50` declares the
header as plain `uint32_t`.

Fix direction: `std::atomic_thread_fence(std::memory_order_release)` before the index store, and an
acquire load in the drain. One line each.

## 14. VEH registration leaks (S3)

`windows/overlay/MSWindowsOverlay.cpp:665` stores the `PVOID` and never removes it.
`windows/bridge/MSDepthCapture.cpp:221–226` installs once (guarded by `InterlockedExchange`).
`windows/runtime/MSWindowsRuntime.cpp:103–108` installs once (atomic exchange).
`windows/proxy/MSProducerEntry.cpp:925/958/984` has no guard at all (see finding #6).

Handlers that are never removed are fine for a process that is about to exit and wrong for a module
that can be unloaded and reloaded — `MSDepthCapture` is manual-mapped and stays resident by design
(`1636`), so this is latent rather than live.

## 15. Control lock held across window enumeration (S3)

`windows/controller/MSWindowsController.cpp:809–841`. Under `controlLock` the server calls
`collect_renderers()` (`811`) and, on detach, `close_registered` → `EnumWindows` (`798`) which sends
messages to windows in other processes. A message delivered synchronously (`WM_CLOSE` is posted, but
`SendMessageTimeoutW` is used in `process_responding`, `784`) can re-enter this process while the lock
is held. `watch()` takes the same lock at `902`, `913`, `992`, `999`, `1016`, `1039`, `1048`.

Nothing in the current call graph re-enters, but the lock is held across arbitrary other-process
message dispatch, which is the classic way a UI lock deadlocks. Copy the renderer list, release the
lock, then close.

---

## What is already right, and should not be "fixed"

- **Keyed mutex on both shared surfaces.** `MSSharedDepth.cpp:36–46`, `MSColorPublisher.cpp:181–210`.
  Bounded acquires (`2 ms`, `0 ms`), `WAIT_ABANDONED` handled, and the surface refused outright when
  the interface is missing. The one documented unsafe mode (shared without a key) cannot be reached.
- **`publish_depth` / `publish_color` mailboxes.** `MSDepthPublisher.cpp:214–227`,
  `MSColorPublisher.cpp:59–65`, `224–241`. `try_to_lock` on the render thread, drop on contention,
  full lock on the worker. Bounded acquire timeout on the keyed mutex. This is why the pipe path does
  not stall the game.
- **`proxy_depth_read` / `proxy_depth_copy`.** `MSProxyDepth.cpp:314–354`. The only correct seqlock
  reader in the tree: `before`, copy, `after`, require equal. Findings #1 and #9 should be rewritten
  to match it.
- **`InFlightGuard` + `stopping`.** `MSDepthCapture.cpp:255–263`, `556–557`. Counting entries and
  short-circuiting after the stop flag is the right gate; only the bounded drain (finding #8) is
  incomplete.
- **`OverlayFeed` worker shutdown.** `MSOverlayFeed.cpp:39–46` sets the event then joins all three
  workers; every blocking call inside them carries a timeout, so the join terminates.
- **`ConsoleMirror` / `OverlayControl` destructors.** `MSConsoleMirror.h:60–63`,
  `MSWindowsOverlay.cpp:168–179`. Event, join, then the final report. Correct order.
- **`ThreadFreezer` around MinHook apply.** `MSDepthCapture.cpp:303–335`, used at `1621–1624`.
  Suspending every other thread before writing a jump over live code is the only shape that survives
  this target, and the `Sleep(1)` after the sweep acknowledges the documented `SuspendThread` lag.
- **`MSProducerEntry`'s `__try` around foreign COM calls.** `519–527`, `716–717`, `821–839`.
  The filter records and continues search; it does not swallow a real fault silently.

---

## Recommended order

1. Findings #1, #2, #9 — the bridge page is the product path and both sides of it are wrong.
2. Findings #3, #4 — log sealing destroys the artefact it is trying to protect, and the thread
   doing it outlives the process.
3. Finding #5 — a hang in the crash handler is worse than the crash.
4. Findings #6, #7 — the producer entry is the path that already cost sessions; the double `AddRef`
   and double capture are real under a multi-threaded Present.
5. Finding #8 — decide whether the drain may fail, and make the code say so.
6. The S3 block, as touched.

No test covers any of this. `windows/tests/MSDepthMapTest.cpp:255–258` and
`windows/tests/MSStubSelfTest.cpp:161–165` assert on the sequence but read it the same torn way as
production, so a fix to the readers will not be caught by the suite. A seqlock test that flips the
sequence between the two reads, with a writer thread, is the missing fixture.


---

## 24-reverse-cost

# Audit 24 — Reverse-engineering cost of the shipped package

Read-only audit. Nothing was edited, built, signed or run. Every claim is read from
the source that produces the shipped file, except two constants recomputed from that
source with a short Python expression (marked *recomputed*).

Scope:

| Stage | File | What it is supposed to buy |
|---|---|---|
| scrub | `tools/pe_scrub.py` | no PDB path, no Rich header, no build date |
| obfuscate | `tools/pe_obfuscate.py` | section names, timestamp, a junk section |
| pack | `tools/pe_pack.py` | `.text` encrypted at rest, decryptor entry |
| strings | `tools/msprotect.py`, `windows/platform/MSProtect.h` | 26 literals in ChaCha20 |
| guard | `tools/pe_guard.py`, `windows/hardening/MSIntegrity.cpp` | file/memory `.text` compare |
| runtime checks | `windows/hardening/MSSpoof.cpp`, `MSVirtualMachine.cpp` | anti-debug, anti-patch, anti-hook, VM |
| stub hook | `windows/stub/MSDepthStub.cpp`, `windows/loaders/MSManualMap.cpp` | depth capture inside the client |
| delivery | `tools/build-spoofed.ps1`, `tools/embed_payload.py`, `launcher/src-tauri/src/payload.rs` | one file, PSA1 envelope |

---

## 1. The ranked answer

Effort is for someone who already knows the pipeline; a competent reverser with IDA
and no source is at the top of every range.

| # | Path | Yields | Effort | Skill |
|---|---|---|---|---|
| 1 | `PrismShade.exe --extract-kit <dir>` | every kit image on disk, PSA1 defeated by the product itself | 1 min | none |
| 2 | `dumpbin /exports PrismShadeDepthStub.dll` | the stub's hook entry points, by name | 2 min | none |
| 3 | Read the guard: the hypervisor test is computed and discarded | (d) half of it is free | 0 min | none |
| 4 | XOR the two `.rdata` arrays → msprotect key | 26 strings, all log/INI text | 10 min | low |
| 5 | One-byte XOR of a packed image, key read from the decryptor | full runtime / stub plaintext, offline | 5 min | low |
| 6 | Memory dump of the running host after unpack | same plaintext, no arithmetic | 5 min | low |
| 7 | Patch the bytecode VM result: one 8-byte constant or one branch | (d) done | 10 min | low |
| 8 | Find the hook: `[context]` points at a private page, not `d3d11` | the whole hook set and the stub image | 15 min | medium |
| 9 | Find the hook: diff mapped `dxgi`/`d3d11` `.text` against the file | the 12-byte cave thunk, the `Present` patch | 20 min | medium |
| 10 | Patch behaviour: `apply()` → `ret`, or the five predicates → safe | guard fully off, no integrity check notices | 30–90 min | medium |
| 11 | Re-sign the patched file with `build-signing.pfx` | a released-looking build | 5 min | none |

Items 1–7 together are under half an hour and produce a fully unpacked, fully
annotated copy of the runtime with every check mapped. Items 8–10 are the only real
work in the set, and item 10 is mostly *finding* the functions — applying the patch
is a handful of bytes.

---

## 2. What the pipeline actually leaves behind

Order in `tools/build-spoofed.ps1`: guard (129) → assemble (196) → scrub + obfuscate
(324–340) → sign (344) → pack stub (356) → pack runtime (364) → zip (404) → encrypt
kit (428) → scrub + obfuscate + embed the launcher (437–448) → sign (455) → installer.

### 2.1 The guard is never applied (High)

`tools/build-spoofed.ps1:129-140`:

```powershell
if (-not $NoGuard) {
    Step "Sealing .text with a guard checksum"
    Push-Location $root
    try {
        # ... comment only ...
        if ($LASTEXITCODE -ne 0) { throw "pe_guard failed" }
    } finally { Pop-Location }
}
```

There is no `pe_guard.py` invocation in that block, and none anywhere else in the
tree — `grep` finds the tool, its own docstring, and this one `throw`. The exit-code
test sees zero from the preceding `msprotect check` (`:116`) and passes.

So `MSIntegrity::arm()` takes the "no guard in this build" path
(`MSIntegrity.cpp:112-117`), `present` stays false, and every later `intact()` returns
true (`:143-152`). The file-versus-memory compare — the only mechanism in the kit
that anchors the running image to the shipped bytes — does not exist in the shipped
artifact.

### 2.2 Even if it ran, obfuscation would disarm it (High)

`MSIntegrity::text_range` locates the code section **by name**:
`std::memcmp(section->Name, ".text", 5)` (`MSIntegrity.cpp:90`). `pe_obfuscate.py:78-83`
renames every section before the kit ships. A guard trailer written at `:129` and read
after `:335` would find no `.text`, `text_range` returns false, and `arm()` returns
true at `:128`. Two independent reasons the guard is inert.

The script's own comment explains why the *runtime* is not covered (packed file
ciphertext versus plaintext memory), but misses that the trailer also cannot survive
the rename for the images it was meant to cover.

### 2.3 The guard trailer format, for the record

`[u32 crc32(.text raw bytes)][u64 size][b"PSGUARD001" + 6 zeros]`, 28 bytes appended
(`pe_guard.py:26-27`, `:79-81`). `arm()` reads the trailer, re-CRCs the file's `.text`,
then compares file bytes to memory at `VirtualAddress` (`MSIntegrity.cpp:119-151`).
Correct shape; never armed.

### 2.4 The pack key is in the decryptor it protects

`pe_pack.py:69-75` emits a 67-byte (EXE) / 73-byte (DLL) trampoline that declares
everything a reader needs:

```
53 51 52 41 50                          push rbx, rcx, rdx, r8
48 8D 1D 00 00 00 00                    lea rbx,[rip+0]
48 81 EB <u32 = stub_va+lea+7>          sub rbx, imm32      ; rbx = image base
[48 83 FA 01 75 xx]                     DLL only: cmp rdx,1 ; jne past decrypt
48 89 D9                                mov rcx, rbx
48 81 C1 <u32 = text_rva>               add rcx, text_rva   ; region
48 BA <u64 = span>                      mov rdx, span       ; length
B0 <key>                                mov al, key
30 01 48 FF C1 48 FF CA 75 F6           xor [rcx],al ; inc rcx ; dec rdx ; jnz
...
```

Key, region and length sit in one 40-byte window. The key is `Get-Random -Minimum 1
-Maximum 255` (`build-spoofed.ps1:359`, `:367`), i.e. 1..254 key space even if the
field were not readable.

`pe_pack.py` also turns the code section RWX (`:128`, `0xE0000020`), clears the
relocation directory and `DYNAMIC_BASE` (`:120-121`). Consequences below: the mapped
bytes equal the file bytes, so a memory dump and a file decrypt agree — and the code
page is writable for the life of the process.

### 2.5 The `.pskit` landmark is added after obfuscation

`build-spoofed.ps1:439-443` runs scrub, obfuscate, then `embed_payload.py`, which
writes a section named `.pskit\0\0` (`embed_payload.py:22`). The launcher's own
section names are randomised; the one section that holds the payload is plainly named,
at a fixed relationship to the end of the image. It costs one `dumpbin /headers`.

### 2.6 The payload seal key is committed, and the envelope opens itself

- `windows/loaders/MSSeal.h:5-16` states the payload key is committed at
  `tools/harden/keys/runtime.key` and gives the unseal command. Both
  `tools/harden/keys/runtime.key` and `dist/harden/runtime.key` are tracked by git.
  `kPayloadKey` is also a constant in the image that unseals (`:24-29`).
- The PSA1 envelope is defeated by the product: `--extract-kit <folder>` is documented
  in shipped `README.txt` and implemented at `launcher/src-tauri/src/lib.rs:549`. The
  key is `option_env!("PRISMSHADE_PAYLOAD_KEY")` (`payload.rs:35`) — a compile-time
  string in the launcher.
- `build-signing.pfx` is tracked at the repo root (`git ls-files`), and the kit is
  signed **before** zipping (`build-spoofed.ps1:344-347`). A patched, re-signed image
  is indistinguishable from a release to anything that trusts that certificate.

None of this is a secret from the person running the binary — `MSProtect.h:14-18` says
so plainly. It is listed because the same paragraph is usually read as "the shipped
kit is protected", and the shipped kit is the file on disk.

---

## 3. (a) Decrypt runtime code

Four routes, cheapest first. All four end at the same plaintext.

### A1 — let the product unpack for you (1 minute)

Run the installed `PrismShade.exe --extract-kit <folder>` (or just run the product once:
the kit is unpacked to `%LOCALAPPDATA%\PrismShade\kit` on first run, per the
`build-spoofed.ps1` header comment and shipped `README.txt`). PSA1 is AES-256-GCM with
the key in the launcher; the launcher is the tool that opens it.

Result: every image in the kit, including `PrismShadeRuntime.exe` and
`PrismShadeDepthStub.dll` — packed, but with headers, section table and entry point
intact.

### A2 — read the key out of the decryptor (5 minutes, offline)

No running, no client, no VM. Read the entry section, take the first 80 bytes, find the
`B0 ?? 30 01 48 FF C1 48 FF CA 75 F6` window, and everything is in front of it:

```python
import struct, sys
blob = bytearray(open(sys.argv[1], 'rb').read())
pe = struct.unpack_from('<I', blob, 0x3c)[0]
nsec = struct.unpack_from('<H', blob, pe + 6)[0]
opt = pe + 24
optsz = struct.unpack_from('<H', blob, pe + 20)[0]
entry = struct.unpack_from('<I', blob, opt + 16)[0]

for i in range(nsec):
    at = opt + optsz + i * 40
    vsize, va, rsize, raw = struct.unpack_from('<IIII', blob, at + 8)
    if va <= entry < va + max(vsize, rsize):
        break
stub = bytes(blob[raw:raw + 80])

sig = stub.find(b'\xB0')
while sig >= 0 and stub[sig + 2:sig + 10] != b'\x30\x01\x48\xFF\xC1\x48\xFF\xCA':
    sig = stub.find(b'\xB0', sig + 1)
key = stub[sig + 1]
text_va = struct.unpack_from('<I', stub, sig - 14)[0]   # 48 81 C1 <u32>
span    = struct.unpack_from('<Q', stub, sig - 8)[0]    # 48 BA    <u64>

for i in range(nsec):
    at = opt + optsz + i * 40
    vsize, va, rsize, raw = struct.unpack_from('<IIII', blob, at + 8)
    if va == text_va:
        for off in range(span):
            blob[raw + off] ^= key
        break
open(sys.argv[1] + '.plain', 'wb').write(blob)
```

Derived from `pe_pack.py:54-86`; the DLL form shifts by six bytes for the `cmp rdx,1`
gate, which is why the scan matches the loop bytes rather than a fixed offset. Verified
against the generated stub layout from that source (a 67-byte EXE stub with the key at
offset 40, a 73-byte DLL stub at offset 46).

The result is a normal PE: imports, exports, `.rdata`, entry point back at the original
RVA. No symbols — `pe_scrub.py` removed the PDB path and `msprotect` removed the
interesting literals — so the disassembler shows the algorithms and not their names.

### A3 — brute force (1 minute, no reverse at all)

254 keys. Wrong keys leave obvious garbage in the first decoded instructions; scoring by
a disassembler's decode success, or by the expected `48 8B`/`40 53`/`48 83 EC` prologue
family, converges on the first pass. `pe_pack.py` calls this out itself: "the key sits in
the stub".

### A4 — not decrypt at all, dump instead (5 minutes)

The decryptor runs before any of our code, and `pe_pack.py:115-121` guarantees the mapped
bytes equal the file's bytes (relocations emptied, ASLR off). So a dump of the process
after start contains exactly the plaintext A2 produces, with the extra caveat that the
host role wipes its own PE headers (`MSSpoof.cpp:300-377`) — the code pages are
untouched; only the header page goes.

Under a debugger the anti-debug in `apply()` fires first (`MSSpoof.cpp:477-489`), so the
practical form is an out-of-process dump by a tool that is not a debugger. That is
already the recommended shape for the kit's own logging, and the guard only blocks
`MiniDumpWriteDump` **inside its own process** by rewriting its own import thunk
(`MSSpoof.cpp:80-112`) — it does not touch anyone else's.

### A5 — the string layer (10 minutes, worth little)

`msprotect` derives its ChaCha20 key as `kKey[i] ^ kKeyMask[i] ^ (0xA5 + 31*i)`
(`MSProtect.h:154-164`, `msprotect.py:257-261`); both arrays are in `.rdata`, so the key
falls out in one pass. The generated spoof build holds 26 values, all log/INI text —
`EffectSearchPaths`, `KeyOverlay`, "CAPTURE paused", and so on. Nothing security-bearing
is in there. The *build tag* is recoverable too and names the commit, which is useful for
matching a leaked binary to a build — for the publisher, not the attacker.

---

## 4. (b) Find the stub hook

There are three mechanisms, and they leave different marks.

| Mechanism | Where | Mark |
|---|---|---|
| cloned context vtable | host clones 160 slots, writes detour addresses, flips the object's vptr (`MSManualMap.cpp:1121-1276`) | `[context]` is a private `PAGE_READWRITE` page, not `d3d11`'s `.rdata` |
| code-cave thunk in a signed module | `find_code_cave` scans loaded modules for 0x90/0xCC runs, writes `mov rax,detour; jmp rax` (`:856-953`) | 12 bytes inside `dxgi`/`d3d11` `.text` that differ from the file on disk |
| `Present` detour (`48 B8 <imm64> FF E0`, 12 bytes) | `MSDepthStub.cpp:2170-2290` | same diff, at the `Present` entry; a trampoline page nearby |
| `Dr0`/`Dr1` breakpoints | entry route (`MSDepthStub.cpp:173-230`) | visible in every thread's context registers |

### B1 — read the exports (2 minutes)

The stub's exports are generated per configure (`MSStubNames.h.in`) — `PS_STUB_ATTACH`,
`PS_STUB_OM_ENTRY`, `PS_STUB_SAMPLE`, and so on — but the file sits on disk in the kit
under its real name. `dumpbin /exports` gives every detour entry by name, and the
section table gives the image layout. The generated names protect against an observer
who only has memory; they protect nothing against a folder listing.

### B2 — find the flipped vptr (15 minutes)

The host allocates the clone with `VirtualAllocEx(..., PAGE_READWRITE)` in the client
(`MSManualMap.cpp:1226-1227`) and writes `[context] = clone + 1` (`:1245`, `:1268-1274`).
A real COM object's vptr points into a module's read-only data, so:

- read 8 bytes at the context object, `VirtualQueryEx` that pointer;
- `MEM_IMAGE` with a module base in `d3d11.dll` = untouched;
- `MEM_PRIVATE`, `PAGE_READWRITE`, not in the module list = the clone.

One query per object, no signature, no debugger, and it survives the export-name
randomisation entirely. The clone's contents then name every detour (slots 33, 34, 9, 53
per `:1235-1238`), and each detour address lands in the mapped stub image.

Caveat from the code itself: `:1158` records that this client "dispatches its draw slots
from a cached pointer", so a table scan finds the clone but proves nothing about which
slot is live. The thunks are the ground truth.

### B3 — diff the signed modules (20 minutes)

`find_code_cave` accepts any run of `0x90`/`0xCC` inside a loaded executable section
(`:892-895`). A detector is the inverse: read `dxgi.dll`/`d3d11.dll` `.text` from disk,
read the same range from the client, byte-compare. The cave appears as
`48 B8 <8 bytes> FF E0` where the file has padding; the `Present` patch appears as the
same 12 bytes at the `Present` RVA. Both are inside images the client itself can hash, so
the comparison needs no prior knowledge of the stub.

This also catches the re-arm thunk (`gRearmEntry`, audit 03 R4) — the same 12 bytes in
the same kind of place.

### B4 — read the debug registers (15 minutes)

`GetThreadContext(..., CONTEXT_DEBUG_REGISTERS)` on each client thread returns `Dr0`/`Dr1`
as the stub set them (`MSDepthStub.cpp:190-230`). Works cross-process for a same-user
process with `THREAD_GET_CONTEXT|THREAD_SUSPEND_RESUME`, or trivially from inside the
client. Hardware breakpoints are not hidable from the thread they are set on.

### B5 — the stub image itself

Manually mapped: no MZ in memory (headers are zeroed before the write,
`MSManualMap.cpp:3225-3232`), not in the module list, private pages, and — because
`pe_pack` marked the code section writable — one `PAGE_EXECUTE_READWRITE` region among
otherwise RX pages. `VirtualQueryEx` walks it in a loop; the RWX code page is the one
page an ordinary module never has.

`MSSpoof::erase_headers` does not run in the client (it runs in the host roles,
`MSWindowsController.cpp:1171` / `MSWindowsOverlay.cpp:658`), so the mapped stub is the
only image whose headers are gone — another pointer to it.

---

## 5. (c) Patch behaviour

The cheapest complete answer is a **file** patch, because nothing compares the file to
itself at run time once the guard is dead (§2.1) and the bytecode hash compares memory
with memory (§6.2). The order:

1. Unpack (A1 or A2).
2. Patch.
3. Run it. Repacking is optional — leaving the image unpacked removes one whole layer
   for the next analyst and costs nothing functionally. If the file must look shipped,
   re-run `pe_pack.py` with any key, or sign the unpacked file with the committed pfx.

For a memory patch, the work is the same minus the repack: `pe_pack` leaves the code
section RWX (`pe_pack.py:128`), so `WriteProcessMemory` lands without a
`VirtualProtectEx` — and a protection change is the one call a client-side guard watches
for.

### 5.1 The one-byte patch

`apply()` (`MSSpoof.cpp:466-516`) is the whole guard in one function: arm, five checks,
the sealed-program check, the bytecode check, hide-thread, clear-breakpoints,
block-dumpers, erase-headers, start watchdog. It returns `void`. Overwrite its first
byte with `C3` and:

- no anti-debug, no watchdog thread, no dumper block, no header wipe, no VM check, no
  integrity check;
- nothing in the product notices — every action in `apply()` is defensive, none of it is
  a dependency of capture, overlay or transport.

The cost is locating `apply`, not patching it. Two hints for that search:
`apply` calls eight distinct callees in one basic block, and the `where` argument is
dead (`(void)where`, `:515`), so the `"overlay"`/`"injector"` literals are folded away
and will not appear in `.rdata` — do not look for them.

### 5.2 The surgical patch, if `apply` must keep running

| Target | Patch | Effect |
|---|---|---|
| `debugger_attached` (`:177`) | `31 C0 C3` at entry | debugger branch never fires |
| `api_hooked` (`:213`) | `31 C0 C3` | hook branch never fires |
| `reverser_running` (`:148`) | `31 C0 C3` | process-name scan never fires |
| `in_virtual_machine` (`:251`) | `31 C0 C3` | hypervisor branch never fires (already dead, §6.1) |
| `integrity::intact` | `B0 01 C3` | always true |
| `bytecode_integrity` (`:117`) | `B0 01 C3` | always true |
| sealed-program compare (`:498`) | invert/skip the `jne`, or change the constant | VM result accepted |

All seven are leaf-ish, all are reached only from `apply`/`watchdog`, and the watchdog
re-evaluates the same predicates every 1400–2300 ms (`:431`) — so a patch applied to
memory must be permanent, not a one-shot at a breakpoint. A file patch is permanent by
construction.

### 5.3 What is *not* in the way

- `bytecode_integrity` hashes the first 256 bytes of the first executable section twice
  — once through the VM, once through a C loop over the same pointer (`:127-139`). Both
  sides read the patched bytes. It cannot see a code patch at all, anywhere, even in
  principle.
- Nothing hashes the file after start. `MSIntegrity` was the only candidate and it is
  inert.
- The watchdog's refusal is one function (`refuse`, `:407`) and its message does not say
  which check fired — but the five call sites are separate branches, so in a disassembly
  each check is `call <pred>; test al,al; jne <refuse>`, and patch targets are obvious
  once `apply` is found.
- `.text` is RWX after packing, and the mapped stub's code page is RWX by design (the
  mapper's `section_prot` gives EXEC|WRITE sections RWX — audit 03 S1).
- The one thing that does bite: if the artifact is signed and the consumer checks the
  signature, a patch needs resigning — and the pfx is in the tree (§2.6).

### 5.4 Effort

Finding `apply` in a stripped, unpacked image: 30–60 minutes with FLIRT-less IDA and
the callee set as a guide. Forty lines of Python to apply the patch, five minutes to
re-sign. A full "disable every guard" patch set is an afternoon; the one-byte version is
the same afternoon minus the surgery.

---

## 6. (d) Defeat the VM check

The phrase covers two different things in this tree, and they have different costs.

### 6.1 The hypervisor test costs nothing because it is not enforced

`in_virtual_machine()` (`MSSpoof.cpp:251-264`) reads CPUID leaf `0x40000000` and matches
four vendor substrings: `VBoxVBox`, `VMwareVM`, `KVMKVMKVM`, `prl hyperv`.

`apply()` computes it into bit 8 of `reasons` (`:480`) and then tests only `reasons & 0x7`
(`:485`) and `reasons & 16` (`:490`). **Bit 8 is never read.** The watchdog
(`:428-443`) does not call it at all. `diagnose()` returns it (`:461`) and only the self
test prints that.

So the check is decoration. Should a future build act on it:

- run under Hyper-V (`"Microsoft Hv"`), AWS Nitro (`"AWS Nitro"`), or any hypervisor that
  reports nothing at leaf `0x40000000` — none of the four strings match;
- or patch `in_virtual_machine` to `31 C0 C3` (§5.2) — it has exactly one caller and no
  inlined copy.

The comment at `:248-250` explains why the CPUID hypervisor bit alone was not used
(Memory Integrity sets it on ordinary machines) — the reasoning is sound, the result is
just never consulted.

### 6.2 The bytecode check is one equality against a constant

Two things run at `apply()`:

1. `vm::run(sealed_program, 10, 0x5EED5EED5EED5EED, value)` and
   `value != kExpectedResult` → refuse (`MSSpoof.cpp:494-501`).
2. `bytecode_integrity()`: VM-compute FNV over the first 256 bytes of the first
   executable section, compare with a C loop over the same bytes (`:117-142`).

`kExpectedResult` = `mix(0x5EED5EED5EED5EED)` (`MSVirtualMachine.cpp:33-51`). Recomputed
from the table in that file:

```
kExpectedResult = 0xBF5854E65631DD53
```

The comment above the table (`:10-16`) says the final step adds `0x94D049BB133111EB`; the
table and `mix()` both add `r3 = 0xBF58476D1CE4E5B9`. The comment is stale — recomputing
the comment's version gives `0x94D057344C7E0985`, which is *not* the shipped constant. A
reader who trusts the comment looks for the wrong number; the `.rdata` value is
`0xBF5854E65631DD53`.

Cheapest defeat, in order:

1. Overwrite the 8-byte constant in `.rdata` with the value the VM actually returns
   after whatever else you patched. One search, one write, no code patch.
2. Invert the conditional jump after the compare (`:498`). Two bytes.
3. Patch `vm::run` to `mov [rdx], <expected>; mov al,1; ret` — more work for less.

`bytecode_integrity` then passes regardless, because both of its sides read the same
memory (§5.3). The only way this check could ever catch a patch is if one side read the
file — it does not, and the structure of the function makes that unambiguous: the VM's
`Load8` window and the C loop are both handed `code`, the pointer to live memory.

### 6.3 Effort

Ten minutes including the search, once the image is unpacked (A1/A2). Zero if the target
is the hypervisor half, which was never wired to anything.

---

## 7. What would actually move the cost

Ranked by effect per line changed.

| # | Change | Effect |
|---|---|---|
| 1 | Invoke `pe_guard.py` in the guard block, and locate `.text` by entry point rather than name | restores the only file↔memory anchor; one script call, one function |
| 2 | Test `reasons & 8` if the VM check is meant to exist | turns dead code into a check, or delete it and stop claiming it |
| 3 | Remove `build-signing.pfx` and the `*.key` files from the tree; rotate | a patched image can no longer be resigned with the publisher's identity |
| 4 | Stop shipping `PrismShade-LogView.exe` (or its key) beside the installer | closes the free map of stage numbers that names every failing branch |
| 5 | Do not derive the PSA1 key from data in the shipped launcher | `--extract-kit` would stop being the cheapest path |
| 6 | Rename `.pskit` after embedding, or embed before obfuscation | removes the one named landmark in the launcher |
| 7 | Do not leave `.text` RWX after the decryptor runs | removes the free write window and the clearest stub signature |

Items 1 and 3 are the two that change the *class* of the artifact: today a patched build
needs no integrity work and no key material, because neither exists in the shipped file.
Everything else is a speed bump whose cost is already documented honestly by the tool
docstrings.

---

## 8. Checked, and what was not

Checked by reading, with line references above: the six pipeline tools, the build
script's step order, `MSIntegrity`, `MSSpoof` (both `apply` and `watchdog`),
`MSVirtualMachine` (table, `mix`, `run`, `fingerprint`), the stub's slot constants and
detour installers, the mapper's vtable clone and cave thunk, `MSSeal.h`, the launcher's
PSA1 path and `--extract-kit`, and `git ls-files` for key material.

Recomputed from source, not observed: `kExpectedResult` (`0xBF5854E65631DD53`) and the
pack-stub byte layout / key offsets (67-byte EXE, 73-byte DLL).

Not done: nothing was built, signed, packed, unpacked or run; no live client was touched;
no binary was disassembled. The effort estimates are engineering judgement, not
measurements — the ordering between them is the claim, not the minutes. The client's own
anti-cheat is out of scope and is not part of this pipeline; nothing here says anything
about it.


---

## 25-effects-storage

# Audit 25 — Effect storage: mirroring, adoption, `loaded-effects.txt`, presets, library Load, duplicates

Read-only static audit. Nothing was edited, built, deployed or run. Every claim is read
from the source at HEAD `6bcf557` (2026-11-23 21:36), with `git status` clean for the files
below. No ReShade session, installer or launcher was executed.

Scope:

| File | Role |
|---|---|
| `windows/controller/MSWindowsController.cpp` | writes `ReShade.ini`; mirrors `user-effects` into the kit (`Shaders\User`, `Textures\User`) each session; parses the active preset |
| `windows/addon/MSMenu.cpp` | preset picker/step/import/save/export; **Import .fx**; effect library list and **Load**; `loaded-effects.txt` writer; duplicate scan UI |
| `windows/addon/MSEffectFiles.{h,cpp}` | search paths, `.fx` discovery, duplicate grouping, set-aside store + `moved.txt` |
| `windows/addon/MSMenuModel.{h,cpp}` | preset recognition, import naming, folder switch |
| `launcher/src-tauri/src/payload.rs` | kit unpack; `adopt_user_effects` / `harvest`; mirror-copy discard |
| `launcher/src-tauri/src/shaders.rs` | catalog install root (`user-effects`); enables installed effects in the preset |
| `tools/spoofed-installer.nsi` | upgrade staging of `reshade-shaders`; uninstall fold/copy |

Severity means: **Critical** = destroys files that the product cannot recreate;
**High** = a supported flow ends with the person's effects missing or doubled, or user
files are silently deleted; **Medium** = a supported flow silently does the wrong thing
with recoverable data or configuration; **Low** = cleanup/diagnostic/edge-case defect.

## Intended model (docs) versus what the code does

`docs/open-issues.md:136-164` says: user effects live in
`%LOCALAPPDATA%\PrismShade\user-effects`; the controller mirrors `user-effects\Shaders` to
`kit\reshade-shaders\Shaders\User`, textures to `Textures\User`, and **loose files to
`Shaders\Imported`**, once per session, hard-linked where possible.

What is actually built:

| Writer | Destination under `kit\reshade-shaders\Shaders` |
|---|---|
| controller, preset effects (`MSWindowsController.cpp:142-223`) | `User\<layout>` (walks only `user-effects\Shaders`) |
| controller, `loaded-effects.txt` (`:228-276`) | `User\<layout>` (resolves against `user-effects\Shaders`, falls back to `user-effects`) |
| addon preset switch (`MSMenu.cpp:850-920`) | `<layout>` — the search **root**, not `User` |
| addon Library **Load** (`MSMenu.cpp:4197-4257`) | `<layout>` — the search **root** |
| addon **Import .fx** (`MSMenu.cpp:1289-1367`) | copy to `user-effects\<name>`, live copy to `User\<name>` |
| controller, textures (`:357`) | `Textures\User\<layout>` |

The addon and the controller therefore write the same effect to two different places, and
**Import .fx** writes a loose file where neither mirror looks. That divergence is the root
of the most serious findings below.

## Summary

| ID | Severity | Area | Finding |
|----|----------|------|---------|
| ES-01 | Critical | controller mirror | A `loaded-effects.txt` line that resolves to `user-effects\<name>` yields mirror root `..`; `mirror_tree` then prunes the kit's whole `Shaders` tree, deleting shipped effects and the `User` mirror |
| ES-02 | High | import + controller | **Import .fx** puts loose `.fx` in `user-effects` root, but the controller mirrors only `user-effects\Shaders`; the effect disappears after a restart and preset techniques naming it never compile |
| ES-03 | High | mirror roots | Addon preset switch and **Load** copy into the search root while the controller copies into `User`; both are searched → every such effect loads twice and duplicates return after each switch |
| ES-04 | High | payload adoption | `harvest` skips a staged file when the destination exists or its **basename** matches any shipped file, then deletes `pending-effects`; skipped files are lost silently |
| ES-05 | High | installer | `stage_effects` deletes an existing `pending-effects` before staging and deletes the kit even if the move failed; two installers before the first launch destroy the first staged library |
| ES-06 | Medium | duplicate store | `Duplicate effects` and `moved.txt` live inside the disposable kit; an update destroys set-aside copies and the "Put them back" record. Record is written after the moves, so a write failure loses both |
| ES-07 | Medium | presets | **Save preset as** overwrites an existing preset with no confirmation |
| ES-08 | Medium | presets | Import preset, folder switch and typed preset change neither mirror nor save pending edits; imported presets can load with unresolved effects, and up to a second of edits is dropped |
| ES-09 | Medium | controller config | `EffectSearchPaths` is rewritten to the single kit glob every launch; user-added search paths are silently discarded |
| ES-10 | Medium | encoding | UTF-8 written (`u8string`) is read back as ANSI (`path(std::string)`); non-ASCII effect names and profile paths silently fail to mirror |
| ES-11 | Medium | pack root | The "first four path components" pack root becomes the file itself for `Community\<pack>\<file>.fx`; `mirror_tree` creates an empty directory named `x.fx` and links nothing |
| ES-12 | Medium | library Load | Library lists kit effects too; loading one can copy a file onto itself, flatten a nested file, or copy a whole pack while the UI says only one effect is loaded |
| ES-13 | Low | adoption cleanup | `discard_mirror_copies` deletes a `User` mirror when the path exists beside it, without comparing content; a newer edited copy can be removed |
| ES-14 | Low | addon mirror | In-session mirror skips any existing target, so an updated effect is not refreshed; it never prunes |
| ES-15 | Low | loaded list | Dedupe is a substring search; "AA.fx" is suppressed by "FXAA.fx"; stale lines are never pruned |
| ES-16 | Low | import | **Import .fx** silently refuses to replace an existing same-name file and drops folder structure, breaking relative includes |
| ES-17 | Low | mirror reads | Preset and loaded-list reads are unbounded |
| ES-18 | Low | uninstall | Pending library is folded into `user-effects\Shaders\From an older kit` including mirrors and shipped files; the restore note points at the wrong layout |
| ES-19 | Low | hard-link mirror | Refresh compares mtime only and removes the old target before the new link/copy exists |

---

## Critical

### ES-01 — `loaded-effects.txt` can make the controller prune the kit's entire Shaders tree

`windows/controller/MSWindowsController.cpp:243-275`, `:94-136`.

```cpp
const auto shaders = person / L"Shaders";          // :243
...
std::filesystem::path source = shaders / std::filesystem::path(line);
if (!std::filesystem::exists(source)) source = person / std::filesystem::path(line);
if (!std::filesystem::is_regular_file(source)) continue;

const std::filesystem::path relative = source.lexically_relative(shaders);
std::filesystem::path root;
if (!relative.empty() && *relative.begin() == L"Community") { ... }
else { root = relative.parent_path(); }            // :265

if (root.empty()) { ... link_file ... }
mirror_tree(shaders / root, target / root);        // :274
```

`target` is `...\reshade-shaders\Shaders\User`. For a line `name.fx` that exists only at
`%LOCALAPPDATA%\PrismShade\user-effects\name.fx`:

- `source` = `...\user-effects\name.fx`
- `relative` = `../name.fx`
- `root` = `..`
- `to` = `...\Shaders\User\..` = **`...\reshade-shaders\Shaders`**

`mirror_tree` (`:94-136`) then (a) hard-links every file under `user-effects` into the
kit's `Shaders` tree and (b) walks the **whole** `Shaders` tree and deletes every file
whose counterpart under `user-effects` does not exist:

```cpp
if (!std::filesystem::exists(from / relative, walk)) {
   std::filesystem::remove(it->path(), ignored);   // :122-125
}
```

That removes `PrismShadeColor.fx`, `PrismDepthFeed.fx`, any community pack the payload
shipped, and the freshly built `User` mirror. The payload marker still matches on the next
launch, so the kit is not re-extracted; the library stays gutted until an update or
reinstall.

**Reachable path** (all supported UI):

1. **Import .fx** a loose effect — it is written to `user-effects\<name>.fx`
   (`MSMenu.cpp:1296-1299`), not under `Shaders`.
2. Restart. The controller wipes `Shaders\User` (`:146`) and does not mirror the root
   file; ReShade no longer compiles it, so it appears under "Installed, not loaded"
   (`MSMenu.cpp:4133-4173`, which scans `user-effects` root with `scan_flat`).
3. Press **Load** on it (`MSMenu.cpp:2363-2366` → `add_library_effect` `:4197-4257`).
   `append_loaded(relative)` writes `name.fx` (`:4180-4195`).
4. Restart. `mirror_loaded_effects` takes step 2's missing file from the root, computes
   `root = ".."`, and the kit library is deleted.

Any hand-written line in `loaded-effects.txt` for a file at the root of `user-effects`
does the same. Lines containing `..` do it directly.

**Fix:** treat `loaded-effects.txt` as untrusted input.

- Reject absolute lines and any component equal to `..`; require the resolved `source` to
  be lexically inside `user-effects` (prefer inside `user-effects\Shaders`).
- Handle a root-level `name.fx` explicitly: link `user-effects\name.fx` to
  `target\name.fx` and never derive a directory root from its relative path.
- Give `mirror_tree` an explicit prune root and refuse any path outside the intended
  mirror subtree before the remove loop.

---

## High

### ES-02 — Loose imports live where the controller does not look

`MSMenu.cpp:1296-1299`:

```cpp
fs::path folder = menu.addon_directory / "reshade-shaders" / "Shaders";
if (GetEnvironmentVariableW(L"LOCALAPPDATA", profile, 32768) > 0) {
   folder = fs::path(profile) / "PrismShade" / "user-effects";
}
```

Loose `.fx` goes to `user-effects\<name>.fx`. The controller's preset mirror walks only
`person / L"Shaders"` (`MSWindowsController.cpp:186`), so the file is never mirrored, no
matter that the preset names it. The `loaded-effects.txt` mirror can see it
(`:253` fallback), but nothing writes a line for an import — only **Load** does.

The addon's own in-session backup is not correct either: with
`library = user-effects\Shaders`, `relative` for a root-level file is `../name.fx`, so
`target = search / relative` is `kit\reshade-shaders\name.fx` — **outside** the
`Shaders\**` search path (`MSMenu.cpp:897-901`).

Result: importing a loose effect and enabling it in the preset works for the session, then
the technique is unresolved on every later launch. The file is still in `user-effects`, so
the data survives, but the feature silently stops working and the effect appears "gone".

The asymmetry inside the controller is visible at `:218-222`: the root-level `.fxh` loop
mirrors headers from `user-effects` root, but the `.fx` loop never does.

**Fix:** write loose imports to `user-effects\Shaders` (matching the catalog layout), or
teach both mirrors to map `user-effects\<name>` to `target\<name>` without a `..` root.
Prefer the first — one layout, one rule.

### ES-03 — Two mirror roots: effects load twice and duplicates regenerate

Addon preset switch (`MSMenu.cpp:837`, `:938`) calls `mirror_preset_effects(file)`
(`:850-920`), which copies into `search` = `kit\reshade-shaders\Shaders` with the library's
relative layout (`:887`, `:897-901`). Library **Load** was changed to the same root
(`b9eca47`, `MSMenu.cpp:4200-4203`).

The controller mirrors the same preset effects and every `loaded-effects.txt` line into
`kit\reshade-shaders\Shaders\User\<layout>` (`MSWindowsController.cpp:353-354`).

Both are inside the one recursive search path (`ReShade.ini`, `.\reshade-shaders\Shaders\**`),
so the same file name exists at two paths. ReShade loads both; the preset token
(`Technique@file.fx`) switches both on. That is exactly the doubled-effect symptom the
duplicate scanner exists for (`windows/addon/README.md:43-58`).

It is also self-repairing in the wrong direction: after the user presses **Keep one
copy**, `set_aside` removes the root copy; the next in-session preset switch copies it back
from `user-effects`, because the addon mirror only checks `if (exists(target)) continue`
(`MSMenu.cpp:899`) and the target no longer exists. Duplicates return.

**Fix:** pick one destination. Either the controller mirrors into the search root (matching
the addon) and prunes by its own record, or the addon writes into `User`. Keep the prune
and mtime refresh in one place. Until then, the duplicate card is treating a symptom the
mirrors recreate.

### ES-04 — Adoption drops files and then deletes the staging folder

`launcher/src-tauri/src/payload.rs:379-428`:

```rust
let name = path.file_name()...to_ascii_lowercase();
if shipped.contains(&name) { continue; }          // :399-401
...
let target = keep.join(relative);
if target.exists() { continue; }                  // :417-419
...
let _ = fs::rename(&path, &target);               // :425
```

`shipped` is built from **file names only**, across the whole payload
(`:281-291`). Then `:304` removes `pending-effects` unconditionally:

```rust
let _ = fs::remove_dir_all(&pending);
```

Three silent-loss paths:

1. A user file whose basename matches any shipped file is skipped — not just shader
   names. The payload also ships `LICENSE`, font licences, `ReShade.ini`, executables and
   DLLs, so a pack's `LICENSE` or any same-named file is dropped. A self-built effect that
   deliberately replaces a shipped one is dropped the same way.
2. A user file whose relative path already exists in `user-effects` is skipped, even if
   the staged copy is newer or differs. It is then deleted with the staging folder.
3. `fs::rename` errors are discarded. A locked or permission-denied file is counted as
   handled and deleted.

None of this is logged. `harvest` also silently skips directories it cannot read
(`:381-384`).

**Fix:** skip only when the destination content is identical (size + hash); otherwise move
to a free name or keep the staging folder and report. Never `remove_dir_all(pending)`
unless every entry was moved or proven identical. Compare shipped entries by **relative
path**, not basename. Log the outcome.

### ES-05 — Installer deletes a staged library before adopting it

`tools/spoofed-installer.nsi:207-213`:

```nsis
${If} ${FileExists} "$LOCALAPPDATA\PrismShade\kit\reshade-shaders\*.*"
   RMDir /r "$LOCALAPPDATA\PrismShade\pending-effects"
   nsExec::Exec 'cmd /c move /Y "...\kit\reshade-shaders" "...\pending-effects"'
   Pop $1
${EndIf}
```

then `:238` deletes the kit regardless of the move result.

- If a previous upgrade staged `pending-effects` and the launcher has not run yet, a second
  installer run deletes that staged library without adoption. Anything the old kit held
  that was not shipped is gone.
- If the move fails, the kit is removed next, with the same loss.
- The uninstaller folds `pending-effects` into `user-effects` (`:313-318`), but only if the
  installer did not already delete it.

**Fix:** before staging, adopt or fold an existing `pending-effects` into `user-effects`
(or abort with a message). Check `$1` from `move`; only remove the kit when it succeeded.

---

## Medium

### ES-06 — The duplicate store lives in the disposable kit

`MSMenu.cpp:2179`:

```cpp
scan.store = scan.base / kDuplicateFolderName;   // "<kit>\Duplicate effects"
```

`scan.base` is ReShade's base path, i.e. the kit folder. The upgrade path stages only
`reshade-shaders` (`spoofed-installer.nsi:210`) and then removes the whole kit
(`:238`). So after an update:

- every file moved by **Keep one copy** is deleted;
- `moved.txt` is deleted, so **Put them back** has nothing to put back;
- if the kit is moved (portable copy), the absolute paths in `moved.txt` no longer resolve
  and `put_back` silently drops the lines while the files sit in the old store.

The record is also written after the moves (`MSEffectFiles.cpp:387-417`): if
`write_record` fails, the copies are already moved and there is no way back. The same is
true of `put_back` writing the kept lines (`:449-456`).

**Fix:** put the store under `%LOCALAPPDATA%\PrismShade\effects-set-aside` (outside the
kit), and write/append the record before or with each move, so no move exists without a
record.

### ES-07 — Save preset as overwrites without asking

`MSMenu.cpp:965-971`:

```cpp
const fs::path target = folder / fs::u8path(clean + ".ini");
runtime->set_current_preset_path(target.u8string().c_str());
runtime->save_current_preset();
```

No existence check. Typing the name of an existing preset (default is
`"<current> copy"`, but the field is editable) replaces that preset's contents with the
current ones. ReShade's own save-as path is not consulted.

**Fix:** if the target exists and is not the current preset, refuse or ask. Then
`set_current_preset_path` + save.

### ES-08 — Three preset-switch paths skip the mirror and pending edits

Matching paths that **do** mirror and save: `preset_picker` (`:837-840`) and `step_preset`
(`:938-941`). Paths that do not:

- `import_presets` (`:1496-1497`): sets the imported preset as current, sets
  `preset_dirty = false`; no `mirror_preset_effects`, no `save_before_reload`.
- `switch_to_preset` (`:3141-3145`), used by `change_presets_folder` (`:3202`) and the
  typed-preset path (`:3166`): same, no mirror, `preset_dirty = false`.
- `save_preset_as` (`:969-971`): switches, then saves; no mirror needed for the new file
  but any pending edits are carried into the new preset (acceptable) — the old file keeps
  its last saved state.

Consequences: an imported or typed preset whose effects live in `user-effects` loads with
unresolved techniques until the next controller start, because only the controller and the
two picker paths populate the search path. A value changed within the 1-second save
debounce (`kPresetSaveDelaySeconds`, `:65`) is dropped by `preset_dirty = false` without a
save.

**Fix:** one `load_preset(runtime, path)` helper: `save_before_reload`, `mirror_preset_effects`,
`set_current_preset_path`, reload, clear dirty. Use it from all five call sites.

### ES-09 — `EffectSearchPaths` is rewritten every launch

`MSWindowsController.cpp:323-327`, `:415`:

```cpp
const std::string wanted = MS_STR(0x020f, ".\\reshade-shaders\\Shaders\\**");
set_value("EffectSearchPaths", wanted);
```

Any path the person added through ReShade's own settings or the add-on's advanced editor
(ADR 0041 retains search-path editing) is replaced on the next controller start, together
with `SkipLoadingDisabledEffects` and `NoEffectCache`. The effects in those folders vanish
and are also invisible to the duplicate scan, which reads the same (now rewritten) value.

**Fix:** preserve extra entries somewhere the single-glob workaround can still work — copy
their `.fx` into the mirror, or park them in `PrismShade.ini` and tell the person. At
minimum, log that the value was replaced.

### ES-10 — UTF-8 written, ANSI read

`append_loaded` writes `relative.u8string()` (`MSMenu.cpp:4185`). The controller reads it
as bytes and builds `std::filesystem::path(line)` (`:252-253`), which on Windows interprets
a narrow string in the active code page. The same pattern is used for `PresetPath` from
`ReShade.ini` (`:340-346`).

Any effect name or profile path outside ASCII (`C:\Users\José\...`,
`Éclat.fx`) fails `exists` and is skipped without a notice. A non-ASCII `PresetPath`
makes the preset mirror empty, so even ASCII effects lose their mirror for that session.

**Fix:** `std::filesystem::u8path(line)` and `u8path(value)` everywhere a UTF-8 string
becomes a path; keep the decoding in one helper.

### ES-11 — The four-component pack root can be the file

`MSWindowsController.cpp:196-214` and `:256-274`:

```cpp
int parts = 0;
for (const auto &part : relative) {
   root /= part;
   if (++parts == 4) break;
}
```

The catalog layout is `Community\<vendor>\<repo>\<rev>\...` (four or more components), so
this works there. A hand-made layout `Community\<pack>\<file>.fx` has three components;
the loop appends the **file name**, `root` becomes `Community\pack\file.fx`, and
`mirror_tree(source/root, target/root)` calls `create_directories` on a directory named
`file.fx`, finds `from` is not a directory, and links nothing. The preset effect is never
mirrored; an empty directory is left in the kit.

**Fix:** take the pack root only while it is a directory; if the accumulated path ends at a
file, use its parent. Or match the known `Community\<vendor>\<repo>\<rev>` shape
explicitly and fall back to the file's own folder.

### ES-12 — Library Load can copy a file onto itself, flatten it, or copy a whole pack

`refresh_library` scans both roots (`MSMenu.cpp:4167-4173`): `user-effects\Shaders`,
`user-effects` (flat), and **the kit's own `reshade-shaders\Shaders`**. Any loaded
technique is filtered out, but a kit effect that failed to compile (or is disabled in a
way that hides its techniques) is listed as "not loaded".

`add_library_effect` (`:4197-4257`):

- Community entry: `fs::copy(entry.root / root, target / root, recursive | overwrite)`
  (`:4215-4216`) — copies the whole pack root, not the chosen effect, while the UI says
  "compiles just that effect" (`:4297-4298`).
- Non-Community, nested entry: `copy_file(entry.source, target / entry.source.filename())`
  (`:4218-4219`) — writes a flat copy in the search root, so the same name now exists at
  two depths (see ES-03).
- Non-Community, kit-root entry: source and target are the same path. The standard says
  the result of copying a file onto itself is undefined; on Windows `CopyFile` fails with a
  sharing violation. Either way **Load** cannot do what the button promises for that row.

**Fix:** list only effects outside the search path; for a chosen effect copy its own file
plus pack headers (or the pack root when the effect needs siblings), never onto itself;
make the UI text match.

---

## Low

### ES-13 — `discard_mirror_copies` compares paths, not content
`payload.rs:313-360`. A `User` mirror is removed when every file exists beside it. If the
mirror copy was edited later (the mirror is a copy in some migration paths, not a link), the
newer content is deleted. Compare size/hash, or leave the folder alone and let the duplicate
scanner handle it.

### ES-14 — Addon mirror never refreshes and never prunes
`MSMenu.cpp:899` skips any existing target; `:890-919` has no prune. Replacing an effect in
`user-effects` does not update the in-session copy, so a preset switch can compile stale
content until the next controller start (which replaces the whole `User` tree). Fix: compare
mtime (the controller's `link_file` already does) and prune per pack.

### ES-15 — `loaded-effects.txt` dedupe by substring, no pruning
`MSMenu.cpp:4186-4187`: `existing.find(line)` treats `AA.fx` as present when `FXAA.fx` is
listed, and a path that is a prefix of another. Lines are never removed when the effect is
deleted. Split lines and compare trimmed entries; prune on delete or during the controller
mirror.

### ES-16 — Import refuses replacements and loses layout
`MSMenu.cpp:1317-1324`: an existing target counts as `present` and is never replaced, so a
new version of an effect cannot be imported (message: "already in the shaders folder").
`:1317` also flattens every file into one folder, so `#include "..\Shared\X.fxh"` breaks.
Accept a folder import or at least report the clash and offer replace.

### ES-17 — Unbounded mirror reads
`MSWindowsController.cpp:153-158` and `:236-241` read a preset or `loaded-effects.txt` to
the end with no cap. The import path already has a 4 MiB bound (`MSMenuModel.cpp:350`).
A corrupted file can exhaust memory before the first frame. Reuse the same limit.

### ES-18 — Uninstaller folds the entire staged library into the user folder
`tools/spoofed-installer.nsi:313-318` copies all of `pending-effects` to
`user-effects\Shaders\From an older kit`, including the shipped library and the controller's
`User` mirror. The result is a large duplicated library, including mirror copies that
`discard_mirror_copies` does not recognise under that name (`payload.rs:313-317` only looks
at `Shaders\User` and `Textures\User`). Fold only files the payload did not ship and skip
the mirror folders, as `harvest` tries to do.

### ES-19 — Hard-link refresh is mtime-only and removes before it writes
`MSWindowsController.cpp:78-89`. `current` is decided by target mtime ≥ source mtime, so a
file replaced with an older timestamp is never refreshed. If `CreateHardLinkW` fails and
`copy_file` also fails, the old target was already removed (`:85`) and the effect disappears
for the session. Link to a temporary name and replace on success, or at least compare size
before returning "current".

### Observation — `remove_all` failure is cleared
`MSWindowsController.cpp:145-148`: the error from `remove_all(target)` is reset by the
following `create_directories(target, error)`. If the old `User` tree cannot be removed, the
mirror proceeds over stale files; the preset mirror only prunes per pack, so deleted effects
can linger. Check both results and skip the mirror on failure.

---

## What is solid

- `MSEffectFiles::search_folders` merges duplicate entries and upgrades a folder listed with
  and without `**` to recursive; NUL and comma separators are both handled and tested
  (`MSMenuModelTests.cpp:667-681`).
- Duplicate grouping matches ReShade's exact-name rule, keeps the newest copy, and prefers
  the pack's own copy when timestamps tie (`MSEffectFiles.cpp:297-351`; test `:683-737`).
- `put_back` never overwrites a file that has taken the old place; it keeps the record line
  and reports the first error (`:419-459`).
- `keep_one_copy` refuses to move anything when the store itself would be searched
  (`MSMenu.cpp:2196-2203`).
- Payload extraction is path-safe (`enclosed_name` + `safe_relative`, tests at
  `payload.rs:467-475`), the extraction marker is length + head/tail hash (`:230-246`), and
  the mirror folders are excluded from adoption (`:407-414`, test `:477-512`).
- Preset import is bounded at 4 MiB, refuses files that do not look like presets, and
  numbers a name clash instead of overwriting (`MSMenuModel.cpp:407-511`).
- User effects are stored outside the kit, and the texture mirror prunes only names
  (`MSWindowsController.cpp:357`).

## Test gaps

- No portable test for `mirror_preset_effects` / `mirror_loaded_effects` /
  `mirror_tree`: the `..` root, the root-level loose effect, the three-component
  Community path, prune behaviour and the `remove_all` failure are all untested.
- No test for `add_library_effect` layout (`User` versus root versus flat), or for a Load
  of an entry scanned from the kit.
- `payload.rs` tests cover the mirror exclusion and the unique-file keep, but not a
  shipped-basename collision, a `target.exists()` collision, or a rename failure.
- No test for `append_loaded` dedupe/pruning, Save preset as overwrite, or the preset-switch
  paths that skip the mirror.
- `MSEffectFiles` has no test for a record-write failure or an absolute/`..` path in
  `moved.txt`.

## Not checked

- No live ReShade run, no Windows execution, no build. The single-glob `EffectSearchPaths`
  behaviour is taken from `docs/open-issues.md:144-147` and the comments in
  `MSWindowsController.cpp`; whether ReShade rescans after a preset re-select is taken from
  the code comment at `MSMenu.cpp:4247-4250`.
- The encrypted payload contents were not inspected; "shipped" means what the archive
  builder writes, as read through `payload.rs`.
- The Rust unit tests were not run.
- `MSMenuShell` rendering, the launcher Effects page and the installer UI were not opened;
  only their effect-file paths and writes were read.


---

## 26-updates

# Audit 26 — Update and version path

Read-only audit of the Windows distribution's update and version semantics: what
identifies a build, how a re-run setup replaces the previous one, what survives it,
and what happens to the kit, the person's effects, DLSS and the uninstall state.

Date: 2026-11-23. No code was changed. Two evidence bases:

- static reading of `tools/spoofed-installer.nsi`, `tools/build-spoofed.ps1`,
  `launcher/src-tauri/src/{payload,kit,lib,control,dlss5,shaders,settings,offsets,processes}.rs`,
  `windows/controller/MSWindowsController.cpp`, `windows/addon/MSMenu.cpp`, and the
  git history of the payload gate;
- the shipped artefact `out/spoofed/PrismShade.exe` (24,808,448 bytes), unpacked with
  the build's own `--extract-kit` into a temp folder: 15 files plus
  `reshade-shaders/` (49 files, 9.44 MB). No `injector.exe` is present.

Where a finding's mechanism is already audited in detail by a sibling report
(`16-dlss.md`, `17-installer.md`, `25-effects-storage.md`), this report cites it and
records only the update-specific delta. Nothing here repeats a sibling finding
verbatim.

---

## Scope

| Area | Files |
|---|---|
| Build identity and packaging | `tools/build-spoofed.ps1`, `launcher/src-tauri/Cargo.toml`, `launcher/package.json`, `tauri.conf.json` |
| Payload container, stamp, extract | `launcher/src-tauri/src/payload.rs` |
| Installer / upgrade / uninstall | `tools/spoofed-installer.nsi` |
| Kit lifecycle and exit | `launcher/src-tauri/src/{lib,control,kit}.rs` |
| Effects adoption and staging | `payload.rs`, `spoofed-installer.nsi`, `shaders.rs`, `25-effects-storage.md` |
| DLSS reapply and journal | `launcher/src-tauri/src/dlss5.rs` |
| Per-user state outside the kit | `settings.rs`, `offsets.rs`, `captures.rs`, `MSWindowsController.cpp` |

Not examined: a live install, an NSIS-produced uninstaller run, multi-user
elevation, and the signed-release path (there is no signing key here). Claims that
depend on those are marked **verify**.

---

## What "update" means in this product

There is no updater. There is no update check, no manifest and no in-app repair.
An update is: the person runs a newer `PrismShade-Setup.exe` over the old install.
The kit itself is not updated in place — it is unpacked from the new executable at
each start and deleted at each exit.

```
build      kit -> zip -> PSA1 (AES-256-GCM, build id as AAD) -> .pskit section
setup      kill some names; stage old shaders -> pending-effects; RMDir kit;
           write PrismShade.exe; write HKLM uninstall entry (DisplayVersion 0.1.0)
first run  read own .pskit; authenticate; extract to %LOCALAPPDATA%\PrismShade\kit;
           write .payload; adopt pending; reapply DLSS
exit       stop_session() posts WM_CLOSE (no wait); discard() removes the kit
```

Consequences that shape every finding below:

- "installed" state that lives inside the kit is session state, not user state.
- the only durable stores are `user-effects`, `loaded-effects.txt`, `dlss5`,
  `cache`, `offsets`, `Settings.json`, `Videos\PrismShade Captures`, and Documents.
- the payload stamp is a cache marker for a folder that is deleted by design at
  the end of every run; it can only ever matter after an abnormal exit.

---

## Version surface

| Surface | Value now | Source | Consequence |
|---|---|---|---|
| Launcher package | 0.1.0 | `package.json:4`, `tauri.conf.json:4`, `Cargo.toml:3` | identical for every build |
| App info | `CARGO_PKG_VERSION` = 0.1.0 | `lib.rs:102` | the UI cannot name the build |
| Setup `DisplayVersion` | 0.1.0 | `spoofed-installer.nsi:32`, `:268` | Apps list never changes |
| `VIProductVersion` | 0.1.0.0 | `:52` | file properties frozen |
| Payload build id | `build-<yyyyMMddHHmmss>` | `build-spoofed.ps1:432` | used only as AEAD associated data (`payload.rs:61`); never parsed |
| Kit identity | length + FNV-1a over first/last 64 KB | `payload.rs:196`, `230-246` | content-shaped, not a version |
| Client build key | `<TimeDateStamp>-<SizeOfImage>` | `offsets.rs:37-39` | correct, and unrelated to app version |

The setup receives only `OUTFILE`, `SOURCE_EXE`, `ICON_FILE`, `ART_DIR` and
`ANSEL_DIR` from the build script (`build-spoofed.ps1:486-491`). No version flows
from the build to the installer, and nothing flows back from the payload to the
app.

`reports/Software protection at scale.md` recommends a signed manifest with
`{version, sha256, min_version, expires_at}`. None of that exists. The practical
effects are in U1.

---

## Survival matrix

What happens to each kind of state on each event. "Kit" means
`%LOCALAPPDATA%\PrismShade\kit`.

| State | Normal exit | Crash / kill | Upgrade, new build launched | Upgrade, never launched | Reinstall | Uninstall, Keep on | Uninstall, Keep off |
|---|---|---|---|---|---|---|---|
| Kit binaries | removed (partial if a child is slow — 17 D1) | left; re-extracted next start | replaced | still old until launch | replaced | removed | removed |
| Installed effects (`user-effects`) | kept | kept | kept, plus adopted legacy | kept; legacy sits in `pending-effects` until the next setup wipes it (17 A3 / 25 ES-05) | kept | kept | deleted after optional copy |
| Loose imports at `user-effects` root | kept | kept | kept | kept | kept | kept | deleted with the folder |
| Effects enabled from the in-game menu (`loaded-effects.txt`) | kept | kept | kept | kept | kept | **kept** | **kept** (orphan) |
| Effects enabled by the launcher Effects page | **lost** (written into the kit preset) | lost | lost | n/a | lost | lost | lost |
| Fixed look / saved presets | **lost** (kit preset and preset folder — 17 A1) | lost | lost | lost | lost | lost | lost |
| User `ReShade.ini` edits in the kit | **lost** | lost | lost | lost | lost | lost | lost |
| DLSS install (files + technique) | removed with the kit, re-applied next start | removed, re-applied next start | re-applied from cache | still old until launch | re-applied if `dlss5\state.json` survived (see U2) | **re-applied** if state survived | same |
| DLSS downloads and journal (`dlss5`) | kept | kept | kept | kept | kept | **kept** | **kept** |
| Offsets cache | kept | kept | kept (keyed by client build) | kept | kept | kept | kept |
| Captures (`Videos\PrismShade Captures`) | kept | kept | kept | kept | kept | kept | kept |
| Launcher settings (`%APPDATA%`) | kept | kept | kept, including a stale `kitDir` | kept | kept | **kept** | **kept** |
| Kit logs (`kit\logs`) | removed with the kit | left until next start | lost | n/a | lost | removed | removed |
| Fallback logs (`PrismShade\Logs`) | kept | kept | kept | kept | kept | removed | removed |

Two rows are the whole update story for a person: the look is disposable, the
effects are not. That is the intended split, but only one half of it is written
down (`docs/open-issues.md:136-164`), and the preset half has no surviving
mechanism at all (17 A1, U7).

---

## Findings

Ranked by what they cost a person during an update. U2, U3 and U5 are additions
to the sibling reports; U1 and U4 expand findings recorded there.

### U1 — Medium — no build identity, so no update can be reasoned about

Expands `17-installer.md` X5 (hard-coded version strings) into the version path.

- Setup, app and file properties all say 0.1.0 forever (table above). Windows'
  Apps list cannot tell a 2025 build from a 2026 build, and neither can a support
  conversation.
- The payload's build id is authenticated but never read after decryption
  (`payload.rs:45-66`); nothing compares the payload the exe carries with the kit
  on disk, because the kit is always regenerated.
- No manifest, no signature over a manifest, no `min_version`, no monotonic
  check, no downgrade warning. Running an older setup over a newer install simply
  replaces the exe (`spoofed-installer.nsi:246-275`); the payload stamp then
  mismatches and the older kit is extracted. That is a working downgrade with no
  notice.
- The uninstall entry carries no `DisplayVersion` that changes, so a "newer
  version installed" prompt is not possible either.

This is not a security finding on its own — there is no update channel to attack —
but it blocks every future update mechanism, and it makes "which build is this?"
unanswerable from inside the product. The fix is small: one version constant
injected into `Cargo.toml`, the NSIS defines and the payload build id, surfaced in
`AppInfo`, and a stored installed-build id under `%LOCALAPPDATA%\PrismShade\`.

**verify:** whether `build-spoofed.ps1` is ever invoked with a version argument
from CI; nothing in the tree does.

### U2 — Medium — the DLSS enabled flag is not update state, so reapply turns it back on

`state.json` records `{"installed":true,"mode":"..."}` only
(`dlss5.rs:582-587`). `set_enabled` patches the preset and writes nothing
(`:715-718`). `install` always finishes with `set_technique(kit, true)`
(`:674-677`), and `reapply_if_installed` calls `install` (`:705-713`) whenever the
kit has been extracted — which, because the payload gate never matches (U4), is
every start.

So:

1. person installs DLSS 5;
2. presses "Turn DLSS 5 off" (`Dlss.tsx:204`);
3. closes and reopens the app;
4. `reapply_if_installed` re-adds `DLSS5_Feed@DLSS5_Feed.fx` to `Techniques=`
   and the page shows it on again.

The same happens on every real update. `16-dlss.md` covers reapply failures (D9)
and the wholesale `OptiScaler.ini` rewrite (D13/D15); this is the missing piece:
the person's on/off choice has no durable record, so update recovery cannot
respect it.

Fix: add `enabled` to `state.json`, have `set_enabled` write it, and have
`install` take the desired technique state instead of assuming on.

### U3 — Medium — the DLSS journal is not scoped to a build, so an update makes old backups current

`Journal::remember` dedupes by absolute target path (`dlss5.rs:450-472`). The kit
path is constant across builds (`payload.rs:146-149`), so after an update every
target is "already journaled" and no new backup is taken. `reapply_if_installed`
then copies the new build's files over targets whose backups were taken from the
**previous** build.

Remove after an update therefore restores:

- the previous build's `PrismShadePreset.ini` — technique list and order from
  the old build, including entries the new build may not ship;
- the previous build's `ReShade.ini` — every key the controller does not own
  (`MSWindowsController.cpp:377-419` rewrites only `EffectSearchPaths`,
  `SkipLoadingDisabledEffects`, `NoEffectCache`, `IntermediateCachePath`), so
  input bindings and window state revert;
- an `OptiScaler.ini` from before the first install, which is at least intended.

`16-dlss.md` D9 records the within-one-install version of this ("a restore is a
snapshot, not a merge"). The update case is worse: the snapshot is from a
different build, and the person has no way to tell.

Fix: stamp the journal with the payload identity and either re-backup on mismatch
or drop the journal on upgrade (the kit is regenerated anyway; only the
person's own files need preserving, and they are not journal targets).

### U4 — Medium — the payload stamp gate is dead, and the marker is not an integrity check

`payload::kit()` reuses an extracted kit only when

```text
folder.join("injector.exe").is_file()
   && fs::read_to_string(&stamp) == wanted
```

(`payload.rs:197-201`)

The gate was written when the kit shipped `injector.exe` (`d42fea6`, 2026-11-22,
whose build script copied it). `df35ae8` (2026-11-23) replaced the six kit
executables with `PrismShadeRuntime.exe` and dropped it from the staging list
(`build-spoofed.ps1:213-230`). The extraction above confirms it: no
`injector.exe`.

So the marker is written at `payload.rs:211` and never honoured. A kit left by a
crash, a killed process or a failed discard is always wiped and re-extracted. Safe,
but the cache path exists in the code and has never run in the shipped shape.

Two things matter for the fix:

- the marker is `length + FNV-1a(first 64 KB + last 64 KB)` (`:230-246`). Same
  length with a different middle collides. It is a cache key, not a signature.
- it lives in a user-writable folder next to the files it validates. Right now the
  always-false gate accidentally prevents a planted kit from being executed by the
  elevated launcher; restoring the gate without an integrity check would remove
  that accident. `17-installer.md` B1 already records the general exposure of
  running the kit from `%LOCALAPPDATA%`.

Fix direction: key reuse on a file the kit actually ships, and derive the key from
the authenticated payload (or store it outside the kit). Do not treat a matching
marker as proof the folder is intact.

Cross-ref: `17-installer.md` A1 and E2 (the same stale name), `17-installer.md`
D1 (every kit delete is fire-and-forget).

### U5 — Low — session status reads the pre-update kit folder

`session_status` reads `load_settings(&app)?.kit_dir` directly (`lib.rs:188`),
while `kit_status` and `start_session` prefer the embedded payload
(`lib.rs:145`, `:61`). Upgrading a folder install to the single-file build leaves
`Settings.json`'s `kitDir` pointing at the old folder for as long as that folder
still exists: `sanitized` drops a `kitDir` only when it is absent or not a
directory (`settings.rs:128-142`), and nothing clears a path that is still valid.

On a clean single-file install the setting is `None`, so `session_status` falls
back to the name `overlay.exe` and a null dir (`lib.rs:191-199`) instead of the
kit it is actually running from.

Fix: one resolver (`kit_dir`) for every command.

### U6 — Low — extraction has no lock and no staging

`EXTRACTED` is a `OnceLock` (`payload.rs:185`): one process only. Two launcher
instances over the same folder run `remove_dir_all` + `create_dir_all` + `extract`
concurrently (`:203-209`), with one deleting while the other writes. `--extract-kit`
into the live folder has the same exposure.

ADR-0048 asked for a file lock and a staged replacement (`docs/adr/0048-...md:16-18`).
Neither exists. The crash-left kit makes a retry common enough that a double launch
is not exotic. No single-instance plugin is registered (`lib.rs:639-691`), so two
copies can run; **verify** on a live build.

### U7 — Low — effects enabled by the launcher die with the kit, but menu-enabled ones do not

`install_shaders` adds each installed technique to the kit preset
(`shaders.rs:193-209`, `259-283`). The preset is inside the disposable kit, so the
enabling is lost at exit or upgrade. The in-game menu's enable path persists to
`%LOCALAPPDATA%\PrismShade\loaded-effects.txt` (`MSMenu.cpp:4180-4195`), which the
controller mirrors every session (`MSWindowsController.cpp:233`, `349-357`).

Same product, two records, one of them disposable. `17-installer.md` A1 covers
the preset loss generally and `25-effects-storage.md` ES-06/ES-08 the store split;
the update-specific consequence is that a launcher install looks successful and
silently stops applying on the next start.

Fix: write launcher enables into `loaded-effects.txt` (or move the preset out of
the kit), not into the kit's preset.

### U8 — Info — the update path has no test

`cargo test --lib` covers `safe_relative`, `harvest`, `discard_mirror_copies` and
the "no payload" case (`payload.rs:463-541`), and the DLSS list-line editor
(`dlss5.rs:843-932`). Not covered:

- the stamp gate matching or not matching;
- extraction failure leaving no stamp;
- `adopt_pending` / `--extract-kit` idempotency;
- `reapply_if_installed` across a simulated update (new kit, same `dlss5` root);
- a failed journal backup;
- the NSIS staging, the pending fold, or the uninstall.

The only live DLSS test is `#[ignore]` and network-bound (`dlss5.rs:892-923`).
The installer has no test in `tools/`. The update path is the one part of the
product where a defect only shows up after the previous build is gone, so it is
also the most expensive place to have no simulation.

---

## Owned elsewhere

Mechanics this report depends on but does not restate. Listed so a reader of the
consolidated audit can find the detail once.

| Mechanism | Where it is audited |
|---|---|
| Installer kill list omits `PrismShadeRuntime.exe`; locked kit breaks the next launch | `17-installer.md` C1 |
| `taskkill /IM eurotrucks2.exe` kills the actual game; generic names | `17-installer.md` C2 |
| Client is never stopped before the kit delete | `17-installer.md` C3 |
| `stage_effects` deletes `pending-effects` before staging | `17-installer.md` A3, `25-effects-storage.md` ES-05 |
| Adoption matches shipped files by basename, then deletes staging | `17-installer.md` A7, `25-effects-storage.md` ES-04 |
| Portable/unregistered install is deleted without staging | `17-installer.md` A6 |
| Uninstaller folds the whole staged library into `user-effects\Shaders\From an older kit` | `25-effects-storage.md` ES-18 |
| Uninstaller kills nothing; deletes the registry anyway | `17-installer.md` C4/C5 (IDs differ between its summary and body) |
| Uninstall leaves DLSS downloads, cache, offsets, settings, WebView2 | `17-installer.md` X1 |
| Effects page counts only `*.fx` | `17-installer.md` A5 |
| Every kit delete ignores its result | `17-installer.md` D1 |
| DLSS journal fails open on backup error; restore errors ignored | `16-dlss.md` D3, D2 |
| DLSS journal is not durable during install; reapply swallows errors | `16-dlss.md` D4, D9 |
| Reapply rewrites `OptiScaler.ini`; copies the runtime set every launch | `16-dlss.md` D13, D15 |
| No serialisation for DLSS install/remove/download | `16-dlss.md` D16 |
| Presets and ReShade settings live in the kit and do not survive | `17-installer.md` A1 |
| Mirror cleanup compares names, not content | `17-installer.md` A8, `25-effects-storage.md` ES-13 |

Nothing in this audit contradicts those reports; U2, U3, U5 and U6 are additions,
U1 and U4 are expansions, and U7 is a consequence of a mechanism recorded there.
U8 is the coverage gap that would have caught the update-specific ones.

---

## What is right

- The payload is authenticated, not just obfuscated: a modified byte fails the GCM
  tag, the build id is associated data, and the plaintext is zeroed on every exit
  path (`payload.rs:45-66`, `248-266`). An update cannot smuggle files past the
  container.
- Extraction is ordered so a failed attempt is retried: files first, marker last
  (`:203-211`).
- Archive paths cannot escape the kit (`:168-180`, `:435`), with unit coverage.
- `pending-effects` is a move, not a copy (`nsi:210`), so the migration costs no
  extra disk and the launcher can finish it without the window (`payload.rs:365-374`).
- Adoption preserves the relative layout and excludes the controller's mirror
  (`:410-414`), which is the difference between a library and a duplicate tree.
- The uninstaller asks before deleting and writes the Documents copy before it
  touches the folder (`nsi:127-136`, `301-328`); a silent uninstall keeps
  everything and writes nothing.
- The offsets cache is keyed to the Roblox build and stored outside the kit
  (`offsets.rs:37-39`, `66-73`), which is exactly how update-surviving state should
  be shaped.
- DLSS journals before overwriting (`dlss5.rs:450-485`), so the rollback exists in
  principle even where the update scoping is wrong (U3).

---

## Release checklist for this path

What to run against a real build before it ships, because none of it is automated
(U8). Each line is one failure mode above.

1. `PrismShade.exe --extract-kit %TEMP%\k`; list it. Confirm every file the launcher
   gates on is present (this catches U4 class of bug).
2. Install over a live session (launcher open, overlay running). Expect a refusal
   or a clean stop — never a half kit and "Choose the kit folder first."
3. Put a legacy effect named `Bloom.fx` in the kit's `reshade-shaders`, upgrade,
   launch. It must arrive in `user-effects` at its original relative path.
4. Upgrade twice without launching between. The first upgrade's staged library must
   still be there for the second to adopt.
5. Install DLSS 5, press "Turn DLSS 5 off", close, reopen. It must still be off.
6. Install DLSS, upgrade, then Remove. No previous-build `ReShade.ini` or preset
   may be restored into the new kit.
7. Uninstall with effects. Check: `user-effects` kept, Documents copy written,
   `dlss5` gone (or state cleared), registry gone, program folder gone.
8. Reinstall after an uninstall. Nothing must reinstall itself without a click.
9. Launch two copies at once from a cold start. No interleaved extraction.
10. Record the version shown by Apps, the file properties and the launcher. They
    must be the same string, and it must be the build's.

---

## Not verified

- A live NSIS run: every staging, kill and uninstall claim is static plus the NSIS
  semantics in the script's own comments.
- The elevated install's `%LOCALAPPDATA%` when the invoking account differs from the
  administrator account (`17-installer.md` B2 covers the risk).
- Whether a running `PrismShadeRuntime.exe` actually blocks `File::create` for each
  kit file in the order extraction reaches them. The sharing behaviour is standard
  Windows image mapping; the exact set that survives a partial delete is not
  measured here.
- Whether Tauri's `RunEvent::Exit` can be delayed by a child process. `discard` runs
  in the handler; the observed timing assumption (that children may still hold
  files) is inferred from `PostMessageW` semantics, not timed.

---

## Fix order

1. U4 with U1: make the reuse key real and make the build name real. They are the
   two ends of the same "what is on disk" question.
2. U3 then U2: scope the DLSS journal to a build, then make `enabled` durable.
   Both are small and both prevent a silent state change after an update.
3. U5 and U7: one kit resolver, and one effect-enable record.
4. U6: a lock file plus extract-to-staging, as ADR-0048 already specifies.
5. U8: a scripted upgrade test from a fixture kit, run in `tools/`, covering the
   checklist above.


---

## 27-architecture

# 27 — Merged PrismShadeRuntime design review

Read-only review of `C:\Users\Kai\Windows-prism-shade`. No source was modified. One command was run
(`PrismShadeRuntime.exe` with the exact argument vector `depth.rs` builds — exit code only, no client
touched); everything else is a static read of the cited lines.

Scope: the role merge landed in `df35ae8` ("One image for every role"), its callers in
`launcher/src-tauri/src/`, the IPC between the roles, the identity checks those channels rely on,
and the kit definitions that decide what ships. Manual-map, stub and hook internals are covered by
audits 02 and 03 and are not repeated here.

Severity: **S1** the shipped path cannot work · **S2** works only under a narrow condition, or
silently selects the wrong object · **S3** latent, documentation or code-health.

---

## Verdict

The merge holds as a **source-level refactor** and does not hold as a **shipped system**.

- The role functions are cleanly separated and the single image builds: `out/windows-x64/artifacts/
  PrismShadeRuntime.exe` exists (624,640 bytes, 23 Nov 22:01), while `windows/build-msvc` was never
  re-configured for it (no `runtime.dir` in `CMakeFiles/TargetDirectories.txt`).
- Every consumer of the image — the launcher, the overlay's control channel, the packaging gates,
  the bootstrap and the docs — still speaks the six-binary language. In the kit that exists today
  (`out/launcher/target/release` has `injector.exe`, `eurotrucks2.exe`, no
  `PrismShadeRuntime.exe`), the merged design is not present at all.
- Where the launcher was updated, two role tokens are wrong and the depth supervisor cannot arm.
  Where the launcher was not updated, the control channel rejects the merged controller.

**Minimal coherent version:** one role-token table shared by C++ and Rust, one kit manifest read by
every gate, and one depth transport. Details under *Simplifications*.

---

## Summary

| # | Severity | Axis | Finding |
|---|---|---|---|
| 1 | S1 | roles | `depth.rs` runs `PrismShadeRuntime.exe host …`; the merged image only knows `--host`, so the controller takes the call and rejects the arguments (measured exit 2). |
| 2 | S1 | roles | Even with the token fixed, `mapdisguised`/`patchom` live in the **inject** role, not the host role; `--host` is the test fixture. Depth still would not arm. |
| 3 | S1 | identity / IPC | The overlay's control client accepts only a server whose image is `kit\injector.exe`. A merged controller is `PrismShadeRuntime.exe`, so the control session is refused. |
| 4 | S1 | kit | Five kit definitions (packager, verifier, bootstrap, msdev, staging) require the old six binaries and never copy the merged image. No gate can produce or accept a merged kit. |
| 5 | S1 | kit | `payload::kit()` uses `injector.exe` as its completeness marker, so a merged install deletes and re-extracts the whole kit on every launch. |
| 6 | S1 | roles | The merged image carries the controller/inject roles but is not in the `requireAdministrator` manifest list; elevation now depends on who started it. |
| 7 | S2 | identity | Every role is the same process name. Launcher state keyed on `injector.exe` never matches, and every same-named process counts as "the overlay". |
| 8 | S2 | kit | Kit completeness has no single authority: the stub is optional in the packager and absent from `kit::inspect`, but hard-required by the depth supervisor. |
| 9 | S2 | identity | `offsets.rs` still calls `prismshade-injector.exe dump`, keyed to the installed (not running) client, and reports a cached key it never read. |
| 10 | S2 | IPC | Depth has four transports and three discovery mechanisms; the declared contract (bridge page) is not the one the overlay reads first (pipe). |
| 11 | S2 | IPC | The bridge page is described by two headers; the static asserts cover one short range, so a new field is still a two-file edit. |
| 12 | S2 | identity | The control protocol has a version byte but no build identity; mixed kit versions pass the 72-byte schema. |
| 13 | S2 | build | Two targets output `PrismShadeRuntime` (`.exe` and `.dll`) into one artifacts directory; the linker PDB name collides in non-hardened builds. |
| 14 | S3 | roles | Seven executable targets still build around the one image; duplication has already drifted (`depth.rs` updated, `offsets.rs` not). |
| 15 | S3 | identity | The bridge discovery file is pid-keyed with no creation time; pid reuse can point the overlay at the wrong process. |
| 16 | S3 | kit | The merged image is in no signing list, and Smart App Control has refused unsigned images on this machine. |
| 17 | S3 | docs / tests | No ADR for the merge, the ADR index is stale, the kit test still asserts `injector.exe`, and user docs say `injector.exe`. |

---

## 1. S1 — the depth supervisor calls a role the image does not have

The merged image dispatches on the literal `--host` (`windows/runtime/MSRuntimeMain.cpp:19-29`).
The launcher passes the bare word:

```rust
// launcher/src-tauri/src/depth.rs:11
const HOST: &str = "PrismShadeRuntime.exe";
// :125
command.arg("host");
```

`MSRuntimeMain` sees `arguments[1] == L"host"`, falls through to
`prismshade_controller_main` (`:28`), and the controller's argument validator rejects
`host mapdisguised …` with `ERROR invalid launch arguments` (`windows/controller/
MSWindowsController.cpp:1228`).

Measured, not inferred: the built `out/windows-x64/artifacts/PrismShadeRuntime.exe` was started with
`host mapdisguised 1234 C:\kit\PrismShadeDepthStub.dll C:\Windows\System32\d3d9.dll` and exited
**2** with empty stdout/stderr. `supervise()` turns that into a recorded error and returns
(`depth.rs:108-112`), so the supervisor stops for that Start, and every later Start repeats it.

Fix direction: pass `--inject` (see finding 2) and keep the token in one place (see
*Simplifications*).

## 2. S1 — `--host` is the test fixture, not the depth route

The map/patch verbs are in the **inject** role:

- `patchom` / `restoreom` — `windows/loaders/MSWindowsInjector.cpp:825-842`
- `mapdisguised` — `:843-863`
- `mapsection` — `:864-884`
- fall-through to `runtime_command` — `:895`

`prismshade_host_main` contains only self-tests (`--self-test`, `--manual-self-test`, …) and writes
its fault log to a hard-coded `C:/Users/Public/ps_host_fault.log`
(`windows/tests/MSDepthHost.cpp:630-647`, `:619`). That translation unit is linked **into the
shipped merged image** (`windows/CMakeLists.txt:186`). So `--host` in production is a fixture
runner, and the route the launcher wants is `--inject mapdisguised/patchom`.

Fixing only the `--` prefix therefore still leaves depth dead. The role vocabulary, not just the
prefix, is split.

## 3. S1 — the control channel rejects a merged controller

The overlay's client side verifies the pipe server by image path:

```cpp
// windows/controller/MSControlPipe.cpp:107
!process_image_matches(server.get(), kit / L"injector.exe")
```

The controller's server side was updated to its own image
(`windows/controller/MSWindowsController.cpp:806`, `runtime_image()`), but the client side was not.
`std::filesystem::equivalent` requires the same file, so even a byte-identical copy named
`injector.exe` would not satisfy it unless it is the same file object.

The dependency is documented as a contract in the pre-merge record
(`docs/re/2026-11-20-mv-shared-depth.md:1043-1049`) and repeated in `tools/stage-test-kit.ps1:6-7`.
Consequence: the controller can identify the overlay, the overlay refuses the controller, and every
manual / attach / preview session fails at discovery. `control_request` and `control_exchange` are
now asymmetric.

Fix direction: verify a **kit identity**, not an image name — a build id exchanged in the control
packet, checked against the kit manifest. The pipe ACL (`D:P(A;;GA;;;<user SID>)`,
`MSControlPipe.cpp:79-86`) plus pid+creation already provides the security; the path check adds
"same kit", which a build id does better.

## 4. S1 — no gate produces or accepts a merged kit

The merged image is in **none** of the five kit definitions:

| Definition | What it demands | Merged exe |
|---|---|---|
| `tools/package_windows.py:32-34` | `injector.exe`, `overlay`, `PrismShadeRuntime.dll`, `prismshade-injector.exe`, `prismshade-depth.exe`, `prismshade-depth-host.exe`, … | absent |
| `tools/verify_distribution.py:12-20` | same list plus `PrismShade.exe`, loader DLLs | absent |
| `windows/bootstrap/PrismShadeBootstrap.cs:15-23` | same list | absent |
| `tools/msdev.ps1:52-60` | launcher-kit copy list | absent |
| `tools/stage-test-kit.ps1:55-67` | test kit copy list | absent |
| `tools/build-zip.sh:45-55` | `KIT_FILES` | absent |

The one image exists only as a CMake target and a build artifact. `out/launcher/target/release`
still holds the six old files (plus `eurotrucks2.exe`), so the launcher that is installed today
cannot start a merged kit and the merged kit cannot be packaged.

This is not only a copy-list problem: `windows/tests/test_windows_package.py:33-35` asserts the old
names, so the packaging test ratifies the pre-merge shape.

## 5. S1 — a merged install re-extracts the kit on every launch

`launcher/src-tauri/src/payload.rs:197-213` treats `injector.exe` as proof that the embedded payload
is already unpacked:

```rust
if folder.join("injector.exe").is_file()
   && fs::read_to_string(&stamp)…
{ return Some(folder); }
let _ = fs::remove_dir_all(&folder);
…
extract(&bytes, &folder)…
```

A merged kit has no `injector.exe`, so the fast path never matches: every launch deletes the kit
folder, re-extracts the payload, re-adopts user effects and reapplies DLSS. That is both a startup
cost and a window in which the kit is incomplete while another role may be reading it.

Fix direction: the payload marker must name the role image, or better, validate the manifest's
files rather than one sentinel.

## 6. S1 — the merged image lost the elevation guarantee

The three binaries that open a handle to the client carry
`/MANIFESTUAC:level='requireAdministrator'`:

```cmake
# windows/CMakeLists.txt:248-251
foreach(elevated_target prismshade-injector injector overlay)
   target_link_options(${elevated_target} PRIVATE "/MANIFESTUAC:level='requireAdministrator'")
endforeach()
```

`runtime` is not in that list (`:178-194`), yet it now contains the controller and inject roles that
call `OpenProcess` on a Hyperion-protected client and spawn `--inject` children. When started by the
elevated Tauri launcher the token is inherited and the gap is invisible; a double-click of
`PrismShadeRuntime.exe` produces a controller that cannot attach and a host that fails with
`ERROR_ACCESS_DENIED` several layers down. The comment above the `foreach` states the intent that is
now false for the only shipped image.

## 7. S2 — role identity is invisible to the OS

Every role is `PrismShadeRuntime.exe`, and the launcher still identifies roles by process name:

- `processes.rs:115` — `injector` is true only for `injector.exe`.
- `processes.rs:117-124` — any process named like the overlay counts as the overlay; with the merged
  name that includes the controller, `--host` fixture and `--inject` children.
- `lib.rs:197` — session reading is filtered by `running.injector`, so the UI never shows a stage.
- `lib.rs:256` — `running.injector` is false, so Start spawns a second controller each time.
- `lib.rs:273-316` — stale-overlay cleanup can `taskkill /F /T` the controller and its host children.
- `lib.rs:384` — the "is an overlay already running" guard is satisfied by any role, including an
  `--inject` child, so the launcher may skip opening the overlay.

A merged image needs a role marker the OS exposes: the command line (read it via WMI/NtQuery, not
just the image name), a window class, or a named object per role. Name equality is no longer an
identity.

## 8. S2 — there is no single kit manifest

The stub is the clearest case:

- `package_windows.py:39-41` copies `PrismShadeDepthStub.dll` only **if it exists**.
- `kit.rs:97-99` reports `injector`, `overlay`, `addon_file`, `reshade` — never the stub.
- `depth.rs:165-168` hard-fails at Start when the stub is missing.

So a kit can pass `inspect`, packaging and verification without the one file the depth route cannot
run without; the failure appears in the user's session instead of the build. `docs/open-issues.md`
already records the same class ("exactly how the depth stub went out with two exports missing") and
says `stage-test-kit.ps1` is run by hand.

One manifest — role image, stub, add-on, ReShade proxy, optional components, hashes — read by all
six gates, is the structural fix.

## 9. S2 — offsets identity is split from the merged image

`offsets.rs` still invokes the pre-merge binary and subcommand:

```rust
// :179
let host = kit_dir.join("prismshade-injector.exe");
// :111
command.arg("dump").arg(pid.to_string()).arg(entry);
```

The merged role is `--inject dump …` (`MSWindowsInjector.cpp:612`). A merged-only kit fails this
path exactly as it fails depth, with a different error message.

Two identity weaknesses are independent of the merge:

- The key is read from the **installed** client on disk (`offsets.rs:70-73`), not from the running
  process; a portable client (this repo's test clients live in `Downloads`) can be a different build
  from the installed one, and the dump is still filed under the installed key.
- `describe()` sets `cached` to the installed key whenever any route file exists
  (`offset.rs:92`), without reading the dump's own key. The UI can say "cached for this build" about a
  file written for another build. `outdated` is computed separately and correctly, so this is a
  reporting lie rather than a wrong binary, but it is the same identity surface.

The PE key itself (`TimeDateStamp-SizeOfImage`) is the right choice and matches the injector's
validation; keep it.

## 10. S2 — depth has four transports and three discovery paths

Carriers:

1. `\\.\pipe\PrismShadeDepth-<pid>` — `DepthHeader` + payload (`MSDepthPacket.h:20-40`,
   `MSOverlayFeed.cpp:75-121`).
2. Bridge page `BridgeFrame` / `BridgeSharedDepth` (`MSDepthPacket.h:45-117`), read via
   `%TEMP%\prismshade-bridge-<pid>.txt` (`MSOverlayFeed.cpp:286`).
3. Proxy named section `Local\PrismShadeProxyDepth-<pid>` (`windows/proxy/MSProxyDepth.cpp`).
4. Shared texture NT handle carried in the bridge record (GPU payload).

The build declares the bridge the only publisher — `PRISMSHADE_ALLOW_PIPE_PUBLISHER` defaults OFF
and `windows/CMakeLists.txt:384-387` says "the bridge page is the only publisher" — while the
overlay's primary read loop is the pipe, with the bridge as a stand-down-when-pipe-is-fresh fallback
(`MSOverlayFeed.cpp:270-275`). Both paths are live in the current shipped shape.

This is the largest structural weight in the subsystem: four readers, four failure modes, and the
repo's history shows each one being debugged separately (`docs/re/2026-11-20-mv-shared-depth.md
§12h.11`, `HANDOFF.md:1066-1087`).

## 11. S2 — the bridge page has two descriptions

`windows/bridge/MSBridgeLayout.h` exists because fields collided twice, and it says "every offset
lives here now" (`:1-8`). It does not: the older shared-depth/colour block is still in
`windows/transport/MSDepthPacket.h`:

- `BridgeSharedOffset = 0x380` (`MSDepthPacket.h:117`) vs `psbridge::kFaultRecord = 0x760`,
  `kSharedColorPage = 0x1DC0` (`MSBridgeLayout.h:14,97`).
- `BridgeSharedColorOffset = 0x1DC0` (`MSDepthPacket.h:118`) duplicates
  `psbridge::kSharedColorPage`.

The compile-time overlap checks only cover `0xB60..0xB88` (`MSBridgeLayout.h:48-57`). Every other
block is trusted by arithmetic. A new field still requires editing two headers, which is the
condition the header was written to end.

## 12. S2 — the control protocol has no build identity

The packet is 72 bytes with a magic and a version byte (`MSControlState.h:40-45`); decoding accepts
version 1 and validates flags/stage (`:58-79`). Nothing carries a kit build id, protocol revision
beyond that byte, or the sender's role. A launcher from one build and a kit from another will
handshake as long as the struct shape matches — and kit skew is exactly the failure the packaging
notes keep recording.

## 13. S2 — two targets, one output name

`windows/CMakeLists.txt` produces both:

- `PrismShadeRuntime.dll` — `add_library(PrismShadeRuntime SHARED …)`, `PREFIX ""` (`:388-396`).
- `PrismShadeRuntime.exe` — `add_executable(runtime WIN32 …)`, `OUTPUT_NAME "PrismShadeRuntime"`
  (`:178-187`).

Both land in `${CMAKE_BINARY_DIR}/artifacts` (`:531-538`). MSVC's linker writes
`$(OutDir)$(TargetName).pdb`, so the two Debug/Release builds contend for one `PrismShadeRuntime.pdb`;
whichever links last wins and a debugger attached to the other image loads the wrong symbols. The
hardened build suppresses PDBs (`prismshade_windows_harden`, `:117-131`), which hides it there.
Give the images distinct names; the merged image replacing the legacy runtime name is also a human
hazard (`kit.rs` looks for `PrismShadeRuntime.exe`, the controller requires
`PrismShadeRuntime.dll`).

## 14. S3 — the merge added a shape without retiring the old ones

Seven executable targets remain: `prismshade-injector`, `injector`, `prismshade-depth-host`,
`prismshade-depth`, `overlay`, `runtime`, `prismshade-render` (`CMakeLists.txt:150,196,214,226,233,
357,178`). They compile the same role mains three ways: `MSRoleEntry.cpp` (single role),
`MSRuntimeMain.cpp` (all roles), and test-only hosts. The merge was landed in the launcher and the
role dispatch but not in the build graph or the kit, and the two halves have already drifted:
`depth.rs` was changed, `offsets.rs` was not.

`runtime` also contains the fixture harness (`tests/MSDepthHost.cpp` at `:186`), which means the
shipped image carries self-test entry points and a write to `C:/Users/Public/ps_host_fault.log`
(finding 2). Role images should be built from role sources, not from the test tree.

## 15. S3 — bridge discovery has no process identity

The mapper writes `%TEMP%\prismshade-bridge-<pid>.txt` (`windows/loaders/MSManualMap.cpp:3355`,
`:6109`, `:6315`, `:6838`). The overlay reads it and opens `PROCESS_VM_READ` on that pid
(`MSOverlayFeed.cpp:286-313`). The file carries no creation time, and `bridge_is_live` in the
launcher compensates by comparing the file's mtime against the process start (`depth.rs:30-47`) —
a heuristic over two clocks. A recycled pid with a stale file points the overlay at a different
process; `ReadProcessMemory` then fails safely, but the route reports "no bridge" rather than "wrong
process". Put the target creation time in the file, as the control protocol already does.

## 16. S3 — signing identity does not include the new image

`sign-build.ps1:4-11` and `sign-fresh.ps1:14` sign `prismshade-injector.exe`, `overlay.exe`,
`PrismShadeProducer.dll` and the probe hosts. `PrismShadeRuntime.exe` is in neither list.
`HANDOFF.md:2718-2724` records Smart App Control refusing an unsigned host on this machine. If SAC
is strict, the merged image — the only entry point of the merged product — is the one file that is
not signed.

## 17. S3 — the decision and the docs were not updated

No ADR covers the role merge; the index in `docs/README.md` still stops at 0039/0049 and omits
0040-0048. `windows/TESTING.md` and `windows/README.md` instruct the user to run `injector.exe`
(`TESTING.md:7,88,212`; `README.md:46,55,85`). The Rust kit test still creates `injector.exe`
(`kit.rs:141`), so the test suite asserts the pre-merge contract. The rationale comment in
`MSRuntimeModes.h:5-14` — "that is what MV does and it is the only way to keep our own code out of a
folder" — is not supported: MV ships a separate external overlay and an in-client DLL, and the old
multi-binary kit also kept code out of the client folder. The real reason is fewer files, which is
fine; state that instead.

---

## What holds

These are worth keeping as-is; the merge did not damage them.

- **Role separation inside the image.** Each role owns its subsystem, role functions take no shared
  mutable state, and argv dispatch is the right shape for one image
  (`MSRuntimeModes.h`, `MSRuntimeMain.cpp`). Nothing in the merge mixes controller and overlay
  globals.
- **Process identity on the control channel.** pid + creation time + same account + same session,
  checked on both ends, with a user-scoped pipe ACL
  (`MSControlPipe.cpp:21-57,79-86`, `MSControlState.h:10-14`). This is stronger than the image-path
  check that sits beside it; the path check is the part that broke, not the identity model.
- **PE identity for offsets.** `TimeDateStamp-SizeOfImage` is stable across a rebuild of the client
  and matches the injector's own validation (`offsets.rs:37-64`, `:230-232`). Auto-harvest keyed to
  it is the right mechanism.
- **The bridge layout header and its compile-time asserts.** The idea is correct even though the
  coverage is incomplete (finding 11).
- **The kit boundary.** Nothing is written into the client folder; the stub is mapped from the kit;
  the ReShade proxy and add-on are loaded by name (`README.md`, `docs/re/2026-11-20-mv-shared-depth.md
  §12h.11`). This survived the merge and should not be reopened.
- **The merged image builds.** It exists in `out/windows-x64/artifacts` and links all role functions;
  the blocker is downstream of CMake.

---

## Simplifications, in dependency order

1. **One role-token table, two languages.** Define the tokens once (`controller`, `overlay`,
   `inject`, `view`; drop `host` from the image) in a small header and a generated Rust constant,
   and make every caller use it. Today `depth.rs` guesses `host`, `offsets.rs` calls a different
   binary, and `kit.rs` has a third name. This one change fixes findings 1, 2, 9 and most of 7.
2. **One kit manifest.** A `kit.json` naming the role image, stub, add-on, ReShade proxy, optional
   components and hashes; `kit.rs`, `package_windows.py`, `verify_distribution.py`, the bootstrap,
   `msdev.ps1`, `stage-test-kit.ps1`, `build-zip.sh` and `test_windows_package.py` all read it.
   Delete the five lists. This fixes 4, 5, 8, 16 (sign whatever the manifest names) and the
   "stale staging folder" class in `docs/open-issues.md`.
3. **Control identity by build id.** Put the manifest's build id in `ControlMessage` and check it
   with pid+creation; remove the `kit\injector.exe` path comparison. This fixes 3 and 12 and makes
   kit skew fail with a named error instead of "controller unavailable".
4. **One depth transport.** Keep the bridge page as the contract (the mapper owns it, the stub
   writes it, the overlay reads it), carry the shared handle inside the record, and retire the pipe
   publisher and the proxy-section fallback from the shipped read path — or make the pipe canonical
   and delete the bridge reader. Do not keep both live. This collapses 10 and reduces 11 to one
   header.
5. **One build target for every role.** Ship `PrismShadeRuntime.exe` plus `PrismShadeDepthStub.dll`,
   `PrismShade.addon`, `dxgi.dll` and ReShade's files. Build the legacy single-role targets and the
   fixture host only under `BUILD_TESTING`, and keep `MSDepthHost.cpp` out of the shipped image.
   This fixes 13, 14 and the shipped-fixture part of 2.
6. **A role marker the OS can see.** Until the launcher stops identifying roles by process name,
   give each role a window class or named object (`PrismShadeRole-controller-<pid>`), and match on
   the command line during enumeration. This fixes 7 and the `--host`-counts-as-overlay class in
   finding 15's neighbourhood.
7. **One page layout.** Move the remaining `BridgeSharedOffset`/`BridgeSharedColorOffset` constants
   into `MSBridgeLayout.h`, include it from `MSDepthPacket.h`, and add a static assert per block
   against its neighbour. This finishes 11.

---

## Not checked

- The merged image was not built here from source (`windows/build-msvc` predates it), not mapped
  into a client, and not exercised against ReShade. The only execution was the argument-vector check
  in finding 1.
- Manual-map, stub, hook and profile internals are outside this review; see
  `reports/audit/02-depth-stub.md`, `03-manual-map.md`, `23-threading.md`.
- The Tauri side was read for role and kit wiring only; the React window and installer pages were
  not reviewed.


---

## 28-style

# Audit 28 — Style: dead code, duplication, naming, function length, comments

Read-only audit of `windows/` and `launcher/`. Nothing was edited, built, or run.
Every finding names the file and line it sits on. Method: full read of the large
translation units (`MSManualMap.cpp`, `MSMenu.cpp`, `MSDepthStub.cpp`,
`MSExternalDepth.cpp`, `MSWindowsOverlay.cpp`, `MSWindowsController.cpp`,
`MSLoaderInject.cpp`, `MSWindowsInjector.cpp`, `launcher/src-tauri/src/*.rs`,
`launcher/src/*`), plus repository-wide `git grep` for every symbol a finding
claims is unused or duplicated. Build output under `windows/build-*` was ignored
(it is untracked and `.gitignore`d, correctly).

Assessment up front: the code is more disciplined than most at this size. Comments
are overwhelmingly *why* comments, naming inside `windows/` is consistent per
module (`ms_*` / snake_case in the add-on, `ps_*` in the proxy, PascalCase only on
Win32 entry points), and the launcher UI is factored into real components. The ten
items below are the exceptions worth paying for — five of them remove code outright.

---

## Ranked findings

| # | Value | Area | One line |
|---|---|---|---|
| 1 | High | `MSManualMap.cpp` | `map_internal` is 2,532 lines in one function; ten banner-delimited stages already name the split |
| 2 | High | Preset list I/O | The `Techniques=` reader/writer and library mirror exist four times, with three different behaviours |
| 3 | High | Loaders | Remote read/write/protect and module/export lookup exist in three loaders under three names |
| 4 | High | Dead code | 181 lines of functions with no caller in the repository, plus their forward declarations |
| 5 | Med | Case folding | ASCII lowercase is hand-rolled 12 times in 5 files; a helper already exists in one of them |
| 6 | Med | Entry points | Nine functions average 416 lines (`external_command` 843, `prismshade_overlay_main` 821) |
| 7 | Med | Launcher UI | Five exported components/functions are never imported; one dead local in `start_session` |
| 8 | Med | Launcher HTTP | `dlss5::fetch` and `shaders::fetch_archive` are the same function twice |
| 9 | Med | Comments | Stale `[[maybe_unused]]` on live code, one comment on the wrong function, doc comments that restate the signature |
| 10 | Low | Launcher naming | Tauri commands mix three verb schemes; three places resolve the kit folder with different rules |

---

## 1 — `map_internal` is 2,532 lines and already knows its own stages

`windows/loaders/MSManualMap.cpp:3058-5590`

Ten stages are marked with banner comments and local scopes. Their sizes:

| Stage | Lines | Span | Size |
|---|---|---|---|
| 1 read file | 3060-3118 | 59 |
| 2 create section + map | 3119-3168 | 50 |
| 3 virtual-layout shadow | 3169-3192 | 24 |
| 4 entry RVA | 3193-3215 | 23 |
| 5 relocs/imports/export erase/cookie | 3216-3249 | 34 |
| 6 completion event | 3250-3258 | 9 |
| 7 payload + entry stub | 3259-3301 | 43 |
| bridge page | 3302-3626 | 325 |
| trampoline page (holds stage 8, "start the entry" at 4200) | 3627-4561 | 935 |
| 9 wait for completion | 4562-4650 | 89 |
| 10 restore the thread (`--dump` handling inside) | 4651-5590 | 940 |

Stages 9 and 10 are inflated by diagnostic branches that only run under
`PRISMSHADE_DUMP_*`-style flags; they are the reason the tail is 940 lines rather
than 60. The file's own header comment (`:35-46`) already lists the algorithm as
nine steps — the code outgrew the comment.

Cleanup: a `MapContext` holding `process`, `pid`, `image`, `nt`, `remoteBase`,
`control`, `bridge`, `trampolineBase`, `doneSequence`, then one function per stage
returning `bool`. Target roughly: `map_image`, `build_payload`, `start_entry`,
`wait_and_restore`. No behaviour change is needed to do it; the stages already do
not fall through except by shared locals.

Risk: this is the hottest, most fragile path in the repo. Extract mechanically,
one stage per commit, with `prismshade_map_bench` in between.

---

## 2 — The preset `Techniques=` list is parsed/written four times

| Site | What it does | Divergence |
|---|---|---|
| `windows/addon/MSMenu.cpp:850-920` | reads `Techniques=`, lowercases the filename after `@`, walks `user-effects`, copies matches into the live search path | copies, checks `exists` first |
| `windows/controller/MSWindowsController.cpp:142-223` | same parse and lowercase, same walk, links instead of copies, different root | `link_file` + `mirror_tree`, duplicate of the add-on logic |
| `launcher/src-tauri/src/dlss5.rs:489-527` | `split_list` / `edit_list_line`: add or remove one token, preserve order and line endings | removes, dedupes exact match, no case handling |
| `launcher/src-tauri/src/shaders.rs:225-257` | `add_preset_token`: append only, reimplemented with `replace_range` | never removes; case-sensitive; does not dedupe differently-cased duplicates |

Both C++ copies are named `mirror_preset_effects` and do different jobs (one
per-preset mirror, one per-session mirror); one is `static` in the controller, the
other is a file-scope function in the add-on. A reader grepping the name gets two
answers.

The behavioural gap is real, not cosmetic: the launcher can write
`Techniques=MyEffect@MyEffect.fx` while the C++ side matches by lowercased
filename. That only works because Windows is case-insensitive on the filesystem;
the string comparison itself is not.

Cleanup: one C++ helper (`preset_techniques(path)` returning
`vector<string>` of lowercased filenames) used by both mirrors; one Rust helper
(`edit_technique_list(&mut String, token, present)`) used by `dlss5` and
`shaders`. `edit_list_line` is already the more complete of the two Rust copies —
delete `add_preset_token` and call it.

---

## 3 — Remote process primitives are duplicated across three loaders

| Primitive | `MSManualMap.cpp` | `MSLoaderInject.cpp` | `MSWindowsInjector.cpp` |
|---|---|---|---|
| read | `read_remote` `:165-171` (NtReadVirtualMemory) | `read_remote` `:70-77` (ReadProcessMemory) | — |
| write | `write_remote` `:152-163` (NtWriteVirtualMemory) | `write_remote` `:79-86` | — |
| protect | `protect_remote` `:184-185` | `protect_remote` `:88-95` (VirtualProtectEx) | — |
| module base | `remote_module_base(pid, wchar_t*)` `:1337-1349` | same name, same body `:97-115` | `module_base(process, wstring, exactPath, error, retries)` `:30-54` |
| export | `remote_export_address(pid, module, name, out)` `:1354+` | `remote_export(process, base, name)` `:117+` | — |

The two `remote_module_base` bodies are the same toolhelp loop written with two
handle idioms (`Handle` RAII vs raw `CloseHandle`). The two export resolvers take
different inputs and return different types, so neither can replace the other as
written, but they answer the same question. `MSWindowsInjector`'s `module_base`
is the only one with retry/backoff and exact-path matching — the other two can
return 0 on a snapshot race and do.

Cleanup: one `windows/loaders/MSRemote.h/.cpp` owning a `RemoteProcess` handle and
`base(name)`, `export(base, name)`, `read`, `write`, `protect`. Pick one memory
primitive for the shared path (the direct-syscall layer is the stated posture,
`MSNtSyscall.h:5-15`), keep the raw-Win32 variant only where the syscall stub is
not linked in.

Naming: one function called `remote_module_base` and one called `module_base`
doing the same thing is how a future reader picks the wrong one.

---

## 4 — 181 lines of dead functions, all with zero callers

Verified with `git grep -w <name>` across `windows/`, `launcher/`, `tools/`,
`docs/`: each name appears only at its definition (plus the forward declaration
where noted).

| Function | Location | Lines | Notes |
|---|---|---|---|
| `draw_library` | `MSMenu.cpp:4278-4331` | 53 | superseded by `library_rows` `:2337-2374`; forward decl at `:2330` is `[[maybe_unused]]` |
| `draw_status_foot` | `MSMenu.cpp:4015-4034` | 19 | its own banner says the foot was removed; `:4050` says "the foot went away with the rest of the old chrome" |
| `scale_output_rect` | `MSWindowsOverlay.cpp:365-398` | 33 | `requested_output_height` is used, this consumer of it is not |
| `is_readable` | `MSDepthStub.cpp:871-879` | 8 | the stub's real checks are `SEH`-guarded reads, not `IsBadReadPtr` |
| `resolve_format` | `MSDepthStub.cpp:1239-1247` | 8 | `resolves_to_r32` at `:1225` is the live path |
| `put_u64` / `get_u64` | `MSDepthCodec.cpp:92`, `:102-108` | 1 + 6 | `put_u32`/`get_u32` are used; the 64-bit pair never was |
| `find_pool_callbacks_template` | `MSTpDispatch.cpp:656-704` | 48 | `dispatch_via_direct_tp` `:706` uses a different route |

Also dead with `draw_library`: the `library_search[64]` field
(`MSMenu.cpp:269`), read only inside the dead function, and the `[[maybe_unused]]`
forward declaration at `:2330` that exists solely to silence its own warning.

None of these are called from tests either, so removal is zero-risk. `is_readable`
and `resolve_format` sit inside the stub's file-wide anonymous namespace, so no
external consumer can exist.

---

## 5 — ASCII case folding is hand-rolled 12 times in 5 files

| File | Lines |
|---|---|
| `windows/addon/MSMenu.cpp` | 876, 894, 2349, 3785, plus `ascii_lower` defined at 4094 (after all its callers) |
| `windows/addon/MSMenuModel.cpp` | 304, 335, 339, 371, 856 |
| `windows/addon/MSEffectFiles.cpp` | 23-30 (`lowercase`) |
| `windows/controller/MSWindowsController.cpp` | 177, 192 |
| `windows/hardening/MSSpoof.cpp` | 95 |

Two idioms: the `c >= 'A' && c <= 'Z'` loop and `std::tolower` with an `unsigned
char` cast. They agree on ASCII, so this is duplication rather than a bug — except
that `MSMenuModel.cpp:335` and `:371` mutate in place and `:304` compares, so the
copies are not even the same operation with different names.

`MSMenuModel` is already a static library (`CMakeLists.txt:105`) linked into the add-on at `CMakeLists.txt:464`, and owns
`same_ignoring_case`; `MSMenu::ascii_lower` belongs there as `lower_ascii`, with
`MSEffectFiles::lowercase` and the controller's inline loops calling it. MSSpoof
is a separate static library and can keep its own (one copy).

Note: `MSMenu.cpp:4094` defining the helper 700 lines after the first hand-rolled
copy at `:876` is the tell — the helper was added later and the old sites were
never revisited.

---

## 6 — Nine functions over 170 lines; three command entry points over 800

| Function | Location | Lines |
|---|---|---|
| `external_command` | `MSExternalDepth.cpp:1056-1899` | 843 |
| `prismshade_overlay_main` | `MSWindowsOverlay.cpp:648-1469` | 821 |
| `capture_start` | `MSDepthCapture.cpp:1150-1592` | 442 |
| `run_init` | `MSDepthStub.cpp:3908-4282` | 374 |
| `prismshade_controller_main` | `MSWindowsController.cpp:1147-1447` | 300 |
| `prismshade_inject_main` | `MSWindowsInjector.cpp:600-896` | 296 |
| `install_context_capture` | `MSManualMap.cpp:1050-1301` | 251 |
| `resolve_remote_hook_targets` | `MSManualMap.cpp:2384-2624` | 239 |
| `watch` | `MSWindowsController.cpp:881-1059` | 178 |

`external_command` is a linear script (parse args → attach → start server → load
ReShade → wait for swapchain → loop → dumps) with no subcommands, so the split is
by phase, not by dispatch. `prismshade_inject_main` is one long `if` chain over verbs (`dump`, `rehunt`,
`arm`, `hold`, `poolprobe`, `loadlib`, `launchsection`, `bringup`, `setmode`,
`manual`, `probe`, `runtime`, `watch`) and would read better as a
`{name, function}` table plus one function per verb — the argument parsing of
each verb is already separable. `prismshade_controller_main` is the same problem
with flags (`--watch`, `--observe`, `--attach`, `--prepare`, `--depth`, …)
instead of verbs.

`watch` is the one to do first: its 178 lines contain a process-exit branch, a
windowless watchdog, adoption of new clients, preparation, and renderer restart,
all inside one `while` and one `try`. Extracting the body of the per-session
`else` branch alone removes about 70 lines.

Do not split `prismshade_overlay_main` purely by line count — it is one window's
lifetime and the locals are shared. It already has one clean boundary: setup runs
to `:843`, the frame loop begins at `:844`. Extract the setup half into
`open_overlay_window` and leave the loop as the function's body.

---

## 7 — Launcher: five exports nobody imports, one dead local

| Symbol | Location | Lines |
|---|---|---|
| `Modal` | `launcher/src/components/Modal.tsx:15-62` | 48 | never imported; `styles.css:1524` keeps its styles alive |
| `Aurora` | `launcher/src/components/Shader.tsx:49-72` | 24 | `Backdrop` and `Panel` are used, `Aurora` is not |
| `Tip` | `launcher/src/components/controls.tsx:111-124` | 14 | no caller; `@radix-ui/react-tooltip` is imported only for it |
| `useNow` | `launcher/src/hooks/useNow.ts:3-9` | 7 | whole file unused |
| `colourOfImage` | `launcher/src/colour.ts:52-90` | 39 | `dominantColour` is used, this wrapper is not |

In `launcher/src-tauri/src/lib.rs:219-221`:

```rust
let scanning = dir.clone();
let running = tauri::async_runtime::spawn_blocking(move || {
   let _ = scanning;
```

`scanning` is cloned only to be dropped. The closure does not need `dir`, so both
lines can go.

Not dead, despite looking it: `devPreview.ts` and `DemoBar.tsx` — both are
dynamically imported behind a flag at `main.tsx:18-19`.

---

## 8 — Two Rust HTTP fetchers with the same shape

`launcher/src-tauri/src/dlss5.rs:194-214` and
`launcher/src-tauri/src/shaders.rs:304-311`.

Identical structure: `ureq::AgentBuilder::new().timeout(..).build()`, `.get(url)`,
`.set("User-Agent", ..)`, `.into_reader().take(limit + 1).read_to_end`,
length check, `Ok(bytes)`. Differences: 120 s vs 60 s timeout, different UA
strings, different error wording, and the limit is a parameter in one and the
module constant in the other.

Cleanup: `launcher/src-tauri/src/http.rs` with
`fetch(url, user_agent, limit, timeout)`. Both call sites keep their own error
prefix. This also gives the two download paths one place to add retry or proxy
handling later.

---

## 9 — Comments and attributes that now lie

The codebase passes the "why not what" test almost everywhere; these are the
places where a comment actively misleads.

1. `MSWindowsController.cpp:142` and `:228` — `[[maybe_unused]] static void
   mirror_preset_effects` / `mirror_loaded_effects`. Both are called at `:353-354`
   inside the live `apply_session_settings` path. The attribute suppresses a
   warning that cannot fire, and tells every reader these are dead. Remove the
   attribute, not the functions.
2. `MSMenu.cpp:2330` and `:4278` — the same attribute on genuinely dead
   `draw_library`. Here the fix is the opposite: delete the function (finding 4).
   Two opposite meanings for the same marker in one repo is the actual defect.
3. `launcher/src-tauri/src/lib.rs:114-117` — "The name the greeting uses. The
   Windows account name is what a person sees on their own machine…" sits directly
   above `fn roblox_targets()`. The comment for `account_name` (`:125`) is at
   `:114`; a second comment ("What can be booted…") is also at `:117`. Move the
   greeting comment down one function.
4. `MSMenu.cpp:4013-4014` — doc comment describing the pane foot, on
   `draw_status_foot`, which nothing calls. The live `draw_depth_pill` comment at
   `:4048-4050` explains the foot "went away with the rest of the old chrome",
   which contradicts the comment 34 lines above it.
5. `MSMenuShell.h:151` and `:155` — two adjacent row helpers carry the identical
   doc line "Returns true when `value` changed." `shell_combo_row` additionally
   clamps `*value` into `[0, count-1]` before drawing
   (`MSMenuShell.cpp:1080`), which the doc does not mention and a caller passing
   a stale index needs to know. Same pattern at `MSDepthProbe.h:40` ("Returns
   true when the depth is validated") and `MSNtSyscall.h:88` ("Returns the number
   written (0 on failure)") — the signature already says this; the failure mode
   is what a caller needs.

No action needed on the rest: `MSManualMap.cpp`'s 362 `log()` lines and the long
run-history comments (e.g. `:3450`, `:3790`, `:5409`) are why-comments recording
measurements, which is exactly what the house style asks for. Removing them would
cost the next debugger the most valuable thing in the file.

---

## 10 — Launcher naming drift and two kit-folder resolvers

Command names in `lib.rs` use three schemes side by side:

| Scheme | Examples |
|---|---|
| `get_`/`save_` | `get_settings` `:110`, `save_settings` `:133` |
| noun + `_status` | `kit_status` `:142`, `session_status` `:187`, `roblox_status` `:176`, `offsets_status` `:394` |
| noun + verb | `captures_list` `:449`, `capture_presets` `:454`, `capture_set_preset` `:462` |
| verb + bare | `open_overlay` `:432`, `stop_session` `:443`, `open_place` `:526` |

`captures_list` vs `capture_presets` is the sharpest: one pluralises the noun, the
other does not, and they are adjacent. The frontend mirrors both names in
`api.ts`, so any rename touches two files per command and nothing else.

Three ways to resolve the kit folder:

```rust
fn kit_dir(app: &AppHandle) -> Result<PathBuf, String>            // :60  payload first
async fn session_status(...)  let dir = load_settings(&app)?.kit_dir  // :188 payload ignored
fn dlss_kit(kit_dir: Option<String>) -> Option<PathBuf>           // :569 raw dir check
```

`start_session` uses `kit_dir` (the embedded payload wins); `session_status`
reads the stored setting directly, so on a self-contained build it can look for
logs in a folder the session is not using; `dlss5_status`, `dlss5_download` and
`dlss5_install` use whatever path the UI sent through `dlss_kit`. `session_status`
calling `kit_dir(&app)?` makes all three agree, and the DLSS commands should take
`kit_dir(app)?` rather than a UI-supplied path — one line each.

Also in the launcher: `colour.ts`/`dominantColour`/`AccentPicker`'s "Accent
colour" use British spelling, while user-facing copy (`Onboarding.tsx:99`,
"choose colors") uses American. The C++ side is uniformly `color`
(`MSColorScale`, `MSMaterialColor`). Pick one for user-visible strings; the
module name is not worth a rename on its own.

---

## Checked and clean

- No checked-in build artefacts: `windows/build-msvc/` and
  `windows/build-hardened/` are untracked and ignored (`.gitignore:7-8`).
- No duplicate selectors across `styles.css` / `theme.css` / `windows.css` /
  `effects.css` (411 selectors, none defined in more than two files).
- The launcher pages (`Settings.tsx`, `Diagnostics.tsx`, `Dlss.tsx`) use the
  shared `controls.tsx`/`Dropdown`/`WizardShell` components rather than
  re-implementing rows; no copy-paste markup of size.
- `api.ts` is a thin, consistent invoke wrapper; the only defect is the command
  naming it mirrors (finding 10).
- Per-module prefixes (`ms_`, `ps_`, `MS*`) are applied consistently; no mixed
  PascalCase/snake_case *within* a module outside the sites in finding 5.
- Tests are not audited for style here; `windows/tests/test_repository_coverage.py`
  already enforces its own coverage rules.


---

## 30-regressions

# Audit 30 — Regressions since `4cc99a6`

Read-only regression audit. No code was changed. History read: `git log 4cc99a6..HEAD`,
49 commits, 2026-11-22 22:55 to 2026-11-23 (all times UTC). Findings cross-reference
`reports/audit/AUDIT.md` (defect detail) rather than repeating it.

Line references are the tracked files at `HEAD` (`6bcf557`). The working tree was
dirty during the read; two uncommitted edits to `MSMenu.cpp` and
`MSWindowsController.cpp` are noted where they change a conclusion (§2.5).
Everything else below is about committed history.

Question asked: which features regressed **repeatedly** — depth, colour,
supersampling, UI scale, effects visibility, frame generation — and what shared
cause links them.

Short answer: none of the six regressed on their own. Every one of them sits on
top of the same four seams: the swap-chain size, the single OM detour, the
user-effects/kit-mirror split, and a settings chain with no single owner. Each
feature has been fixed several times because each fix was verified in a live
session rather than against the contract it was breaking.

---

## 1. Timeline — the churn in order

Chronological, base first. Feature tags: **D** depth, **C** colour, **S**
supersampling/output scale, **U** UI scale, **E** effects visibility, **F** frame
generation.

| Time | Commit | What happened | Tags |
|---|---|---|---|
| 22:55 | `8a1ff95` | Colour exporter moved into the stub (it had been compiled into a DLL the client never carries) | C |
| 23:02 | `3460063` | Colour published from the OM detour — Present is not hooked on this route | C |
| 23:19 | `63fad9c` | Colour moved to slot 33, "the body that actually runs" | C |
| 16:08 | `df06181` | Frame gen/output scaling never reached the overlay: `start_renderer` skipped `apply_session_settings` | F |
| 16:41 | `621cc7a` | Frame gen motion gate added (32×32 readback, skip while moving) | F |
| 16:43 | `7ae6c5e` | Motion gate reverted, two minutes later; sharpen softened | F |
| 16:45 | `a715d52` | Supersampling: swap chain renders above the window | S D |
| 17:29 | `6d1a605` | **Revert supersampling** — menu shrank to ¾, depth copy stopped matching | S U D |
| 17:37 | `9024f86` | Supersampling back with `PRISMSHADE_UI_SCALE`; "depth had been dying with the colour lane" | S U D C |
| 17:50 | `73b4dc2` | **Revert supersampling again** — depth is native-only until the effect chain can be inserted after the upscale | S D |
| 18:07 | `230d67e` | Colour lane switched off behind a bridge word: "it was destabilising depth" | C D |
| 18:32 | `8684cb8` | Supersampling back (third time), `SV_Depth` path for the size difference | S U D |
| 18:44 | `06e8953` | UI scale was published before the window had a size, so the add-on never saw it | U S |
| 19:21 | `1417ba6` | Library rows moved into the effects scroll; 400-row cap | E |
| 19:27 | `4752ff6` | 4K supersampling option + "wasted on 1080p" warnings | S |

Pre-base commits in the same loop (still the reason the window starts where it
does):

| Commit | What happened | Tags |
|---|---|---|
| `1ea33a0` | Compose larger, present at window | S |
| `19163dd` | **Revert** — it scaled the menu with the picture | S U |
| `4e4973f` | Frame gen: interpolated present at 2×, behind a switch | F |
| `d76a335` | Frame gen was never reaching the controller-started overlay | F |
| `7054f9f` | Mirror only the preset's effects (startup was compiling 665 files) | E |
| `f3e3645` | Library page lists installed-but-unloaded effects | E |
| `4cc99a6` | **Revert to full mirror** — "the selective mirror made the library invisible" | E |

---

## 2. Regression ledger, feature by feature

### 2.1 Depth — 3 losses, 1 still open

Losses in the window:

1. **`6d1a605`** — the supersampled swap chain made the depth attachment a
   different size from the client's shared surface, so the copy no longer matched
   and depth disappeared. `resize()` had already been changed to set
   `width_/height_` to the buffer size, so nothing downstream could tell the two
   sizes apart.
2. **`230d67e`** — the colour copy was killing the bind that depth rides on. The
   commit says it plainly: colour "was destabilising depth from its own detour,
   and depth matters more than a lane that has never published." Colour was
   switched off by default.
3. **`9024f86`** — the actual mechanism: the colour copy ran **before** the
   client's own `OMSetRenderTargets`, and one exception there skipped the bind
   *and* the depth capture for that frame. Moved last, behind its own guard.

Defensive work that is really regression containment: `73b4dc2` pinned the swap
chain to the window so depth could not be lost to a size mismatch; `8684cb8`
added a second depth path (`SV_Depth` sampled from the client surface when the
copy cannot match).

Current state at HEAD:

- copy path only when `source.Width == target.Width && source.Height ==
  target.Height` (`windows/overlay/MSOverlayRender.cpp:665-680`); otherwise the
  draw runs as **32 fullscreen bands** (`:748-762`) so ReShade's Generic Depth
  heuristic sees depth-using draws. That is the price of supersampling with
  depth on: 32 draws at the *render* resolution.
- shared surface, once seen, is the only source; a missed key costs a frame of
  the same surface (`:640-650`), 6 ms `AcquireSync`.
- `open-issues.md` §1 is still open: MXAO trailing ghosts, waiting on a `FRAME`
  line from an affected machine.

So depth has been lost twice by the colour lane and twice by geometry, and its
last two "fixes" were reverts of the feature that broke it.

### 2.2 Colour — 11 code commits, "has never published"

Order of attempts, each one a different theory of which code runs:

1. `8a1ff95` — exporter lived in `bridge/MSDepthCapture.cpp`, compiled into the
   runtime and the injector, **not** into the image the client carries. The record
   stayed empty.
2. `3460063` — moved to the OM detour because Present is not hooked on the
   read-only route. Added a separate frame counter because the shared frame
   number never moved.
3. `63fad9c` — the host patches slot 33
   (`OMSetRenderTargetsAndUnorderedAccessViews`), not `OMSetRenderTargets`; the
   new body was in code the client never calls.
4. `32370d5` — the OM detour returned early when the depth argument was null,
   which is the normal call in this client, so the copy never ran and wrote no
   refusal either.
5. `230d67e` — switched off behind a bridge word because it was destabilising
   depth.
6. `74df84f`, `eaeca90` — log the gate, the missing bridge and the detached
   context.
7. `58a657d` — colour branch number rides the depth record so a refusal cannot
   stay silent.
8. `df36ae9`, `569772a` — accept 10-bit/16-bit-float, record the shape of each
   bind target.

Current state at HEAD:

- enabled only while the consumer writes 1 at bridge `0x1E80`
  (`windows/stub/MSDepthStub.cpp:623-627`);
- one copy per 100 ms (`colour_due`, `:584-588`) — separate from the frame rate;
- first render target of a bind, only if its shape matches the swap chain
  (`:590-612`); falls back to the back buffer, then to the bound target
  (`:535-574`);
- refusal codes 0–13 written to `BridgeColorStatus`.

Latent bug in the same lane: the request word is written **once per host
lifetime**, not once per target process — `static bool asked` survives a pid
change in `windows/external/MSExternalDepth.cpp:498-504`. A second client in the
same host session never gets a colour request, and the lane stays off with no
error.

`open-issues.md` §"Open work: effects under the UI" is still open. Colour has been
"fixed" more times than any other feature in the window and has still never been
confirmed publishing in a live session by the record itself.

### 2.3 Supersampling / output scale — on, off, on, off, on in 107 minutes

| Commit | Direction | Reason |
|---|---|---|
| `a715d52` 16:45 | on | window was grown then clamped to the monitor, so 1440 on 1080 never upscaled |
| `6d1a605` 17:29 | off | menu at ¾ size; depth copy stopped matching |
| `9024f86` 17:37 | on | UI scale handshake + `SV_Depth` depth |
| `73b4dc2` 17:50 | off | "depth is native-only until upscaling can be inserted after the effect chain" |
| `8684cb8` 18:32 | on | same restore as `9024f86`, with more logging |
| `06e8953` 18:44 | on (fix) | UI scale was published before the window had a size |
| `4752ff6` 19:27 | on (extend) | 4K option and the wasted-on-1080p warnings |

The same block of `resize()` was added, deleted, re-added, deleted, re-added.
Diff `a715d52` against `8684cb8`: the second restore is the first one plus
`windowHeight_` and `window_height()`. Two features' worth of state was bolted
onto a function that had one job, to make the same feature work a second time.

Current state at HEAD:

- `resize(w,h,renderHeight)` scales the buffer, keeps `windowHeight_`
  (`MSOverlayRender.cpp:189-206`);
- the early-out compares the **scaled** size (`:206`), so a change of the
  requested height with an unchanged window still resizes — correct, but only
  because both values are computed at the top;
- Present downscales; the shader applies the unsharp mask at the *upscale* ratio
  and the box filter on the *downscale* path (`:121-146`);
- notes in the UI state when a 4K request is wasted on a 1080p display
  (`launcher/src/pages/Settings.tsx`);
- turning output scale on silently turns frame generation on
  (`onChange` couples them).

### 2.4 UI scale — 6 fixes, and one branch that has never run

Broken by:

1. `19163dd` (pre-base) — composing larger scaled the menu with the picture.
2. `6d1a605` — menu drawn in swap-chain pixels came out at three quarters.
3. `06e8953` — the ratio was published before the window had a size, so the
   add-on read nothing.
4. `e748158` — not scale at all: OptiScaler shipped as `winmm.dll`, the overlay
   imports winmm, so a second presenter drew on top of ours: "the doubled UI."

Current state at HEAD, and this is a live defect:

- `MSWindowsOverlay.cpp:897-904` publishes the ratio **before**
  `renderer->initialize` (`:921`), when `window_height()` is still 0. The
  condition can never be true; the `else` always runs and clears the variable.
  It is dead code that reads as the real handshake.
- The real publish is per frame at `:1299-1306`, and the add-on reads it live
  (`MSMenu.cpp:3510-3518`).
- ReShade's own pages still draw at swap-chain scale — accepted in `9024f86`
  and never fixed; the pinned-overlay note in `open-issues.md` still applies.

Two implementations of the same publish, one of them dead, with a comment
claiming it is the one that matters.

### 2.5 Effects visibility — mirror policy flipped 3×, page moved 4×

Mirror policy:

| Commit | Policy | Stated reason |
|---|---|---|
| `7054f9f` | preset-only | 665 files compiled in 95 s; `SkipLoadingDisabledEffects` ignored by ReShade 6.8 |
| `4cc99a6` | full | "the selective mirror made the library invisible" |
| `e748158` | preset-only + `loaded-effects.txt` | 3-minute startup; `DLSS5_Feed.fx` alone took 48 s |

Page placement:

| Commit | Placement |
|---|---|
| `f3e3645` | separate Library page with Add |
| `6d1a605` | "Installed, not loaded" section under the loaded list |
| `230d67e` | separate tab removed; list inside the effects page |
| `1417ba6` | rows moved into the same scroll, 400-row cap, Load per row |

Path mismatch "fixed" twice, in opposite directions: `b9eca47` moved the Load
button's destination from `Shaders\User` to the search root, on the stated
grounds that the preset mirror writes to the root. It does not: the controller's
`defaults()` has passed `shaders / L"User"` to the mirror since `7054f9f`, and a
preset effect lands at `Shaders\User\Community\…`. HEAD therefore has the same
effect copied to two different parents — `Shaders\…` from Load,
`Shaders\User\…` from the mirror — both visible under the one recursive glob,
which is a duplicate load, not a missing one. The uncommitted working tree flips
the Load target back to `User`. The two justifications cannot both be true, and
nothing in the tree can settle it except a test.

Also in this lane: `326aef4` (Load reloads but ReShade does not rescan the
search path — reselecting the preset is the full reload).

Current state at HEAD:

- `refresh_library` scans `user-effects\Shaders`, `user-effects` flat, and the
  kit's live `Shaders` tree by hand (`MSMenu.cpp:4133-4178`);
- `library_rows` renders it inside the effects scroll (`:2337-2373`);
- `draw_library` still exists with its own search box and an "Add" button and is
  `[[maybe_unused]]` — dead, but compiled and still a plausible landing site for
  the next edit;
- `add_library_effect` copies to the search root — the disagreement above — and
  reselects the preset;
- the controller mirrors `mirror_preset_effects` + `mirror_loaded_effects` (both
  called from `defaults()`), and both are marked `[[maybe_unused]]` despite being
  called, plus `mirror_tree` for textures.

The durable truth (`user-effects`) and the disposable truth (the kit mirror)
live in two directories with two lifetimes — the kit is deleted on exit
(`3abc5ba`). Every "library is empty" report is one of those two being read
while the other was meant.

Note that a tested module already exists for exactly this: `MSEffectFiles.h`
(`search_folders`, `find_effect_files`, `searched`, `duplicate_effects`) with
tests at `MSMenuModelTests.cpp:667-723`. The library scanner does **not** use
it; it re-implements a recursive walk with its own dedupe.

### 2.6 Frame generation — propagation fixed twice; heuristic lasted 2 min

1. `d76a335` (pre-base) — launcher passed the flags to an overlay the controller
   had already started. Launcher now writes `Session.ini`; controller reads it
   before creating the overlay.
2. `df06181` — same class again on the automatic path: `start_renderer` never
   called `apply_session_settings`, so `frameGeneration=1` stayed in the file.
   "The overlay log had no OUTPUT line at all, which is the tell."
3. `621cc7a` → `7ae6c5e` — a 32×32 centre readback decided whether the
   interpolated present was safe; reverted two minutes later as too coarse.
4. `402ce89` — a Statistics card, so the presented rate is measured, not
   inferred.

Current state at HEAD: two presents per captured frame whenever
`frameGeneration_ && previousColorView_` (`MSOverlayRender.cpp:727-733`); no
motion gate; the cross-fade at 0.5 is the documented limit
(`open-issues.md` §6). Propagation at HEAD has two writers — `Session.ini` for
the controller (`MSWindowsController.cpp:603-644`, called at `:660` and `:692`)
and direct env in `launcher/src-tauri/src/control.rs:60`. The renderer reads the
env once at start (`MSWindowsOverlay.cpp:687-689`), the add-on reads it once
statically (`MSMenu.cpp:3520-3527`).

---

## 3. Root causes

Six. The first four are seams; the last two are why the seams keep reopening.

### RC1 — One number serves four contracts: the swap-chain pixel size

`width_/height_` are simultaneously:

1. the effect/UI coordinate space (ReShade draws in swap-chain pixels),
2. the depth attachment size, and therefore the key that decides whether the
   client's shared surface can be copied at all,
3. the comparison key for the "nothing to do" early-out in `resize()`,
4. the space the capture is presented into.

Changing it to implement supersampling therefore silently rescales the menu and
silently breaks the depth copy. That is exactly `6d1a605` and `19163dd`, and the
reason `9024f86` and `8684cb8` had to invent two separate compensations
(`PRISMSHADE_UI_SCALE`, `SV_Depth`) in the same commit.

The fix shape is not another compensation: the buffer size and the presentation
rect are different concepts, and the depth key should be the *client surface*
size, not the attachment size.

Evidence: `a715d52`, `6d1a605`, `9024f86`, `73b4dc2`, `8684cb8`, `06e8953`,
`4752ff6`; `MSOverlayRender.cpp:189-206`, `:665-680`.

### RC2 — One detour, four jobs, no isolation

`OMSetRenderTargets*` carries: the depth sample, the colour copy, the pass-ring
record, and the relay to the client. A fault or an early return in any one job
takes the others with it. Colour was added to a body depth already depended on,
and depth paid for it twice.

Evidence: `8a1ff95` (wrong module), `3460063` (wrong hook), `63fad9c` (wrong
slot), `32370d5` (early return on a normal call), `230d67e` ("destabilising
depth"), `9024f86` ("depth had been dying with the colour lane"). Current code
still nests the jobs in one function (`MSDepthStub.cpp:1047+`), with colour
after depth and behind a bridge word — ordered correctly, not isolated.

### RC3 — Two directory truths, one of them disposable

`%LOCALAPPDATA%\PrismShade\user-effects` is the person's; `<kit>\reshade-shaders`
is the session's and is deleted on exit. Compilation reads the second; the
library list reads the first; the preset mirror and the Load button write the
second by two different rules — and have disagreed about the subdirectory twice,
in opposite directions. Any change to the mirror policy or the target
path changes what "installed" appears to mean.

Evidence: `7054f9f`, `4cc99a6`, `e748158` (policy flips), `b9eca47` (target
path), `326aef4` (no rescan), `3abc5ba` (kit removed on exit), `f3e3645`,
`230d67e`, `1417ba6` (listing moved). The tested `MSEffectFiles` module exists
and is bypassed.

### RC4 — Settings have no single owner

The same three values travel launcher settings → `Session.ini` → controller env
→ overlay env, and are read at four different times: once in the launcher, once
per session in the controller, once at overlay start, once statically in the
add-on. Miss one hop and the feature runs on defaults with no error — which is
`d76a335` (22 Nov 17:31) and `df06181` (23 Nov 16:08) in the same class,
twenty-two hours apart.

The UI scale has the same shape inside one file: published at `:897` (dead,
before initialisation) and at `:1299` (live), with the add-on reading it live.

Evidence: `d76a335`, `df06181`, `06e8953`, `9024f86`, `4752ff6`; `control.rs:60`
vs `lib.rs:342-347`; `MSWindowsOverlay.cpp:897` vs `:1299`.

### RC5 — Verification is a session log, not a contract

Every fix in this window ships with a new log line and a sentence about what a
session should show: `OUTPUT upscale=… framegen=…`, `COLOUR none reason=…`,
`FRAME client=… swap=… dpi=… monitor=…`, `COUNTERS om33=…`. Useful, and still
not a test. `open-issues.md` says it outright: "No automated test covers the
overlay frame path: it needs a GPU and a live capture."

What exists: packet codecs, colour scaler, menu model, frame pacer, window
rules. What is missing: anything that runs `resize()`, `draw()`, the mirror, or
the settings hop. So the first evidence that a fix worked is the next person's
screen, and the first evidence it broke something else is also the next
person's screen.

The churn intervals make the point: `621cc7a`→`7ae6c5e` 2 minutes;
`a715d52`→`6d1a605` 44 minutes; `6d1a605`→`9024f86` 8 minutes;
`9024f86`→`73b4dc2` 13 minutes; `73b4dc2`→`8684cb8` 42 minutes.

### RC6 — Duplicated implementations survive the pivot

Each pivot leaves the old copy behind, still compiled, still plausible:

- `library_rows` (live) and `draw_library` (dead, `[[maybe_unused]]`) — two
  library UIs, two scan triggers, two search fields;
- `mirror_tree`, `mirror_preset_effects`, `mirror_loaded_effects` — three
  mirror policies in one file, the last two marked `[[maybe_unused]]` although
  they are called;
- UI scale published in two places, one impossible;
- colour export called from both OM bodies, which is how `63fad9c` happened;
- `interface_scale` sits under a comment that still says "read once: it cannot
  change while the overlay is running" — the reader is now live.

A fix lands in the copy the author was looking at. The other copy is what the
next bug report hits.

### The link between all six

> A feature is only as reliable as the *contract* it was written against, and
> here every contract is a side effect of another feature's implementation.

Depth depends on the swap-chain size (supersampling), on the detour body
(colour), and on the settings hop (output scale on/off). Colour depends on the
same detour and on a handshake word. UI scale depends on the same size. Effects
visibility depends on a mirror that supersampling does not touch but the kit
lifetime does. Frame generation depends on the settings hop and shares the
present path with supersampling. Four of six sit on the swap chain (depth,
supersampling, UI scale, frame generation); three of six share the detour and
the present path (depth, colour, frame generation); three share the settings hop
(depth, supersampling, frame generation).

---

## 4. Tests that would have caught each

Proposed, not written. Each names the earliest commit it would fail on, so it
can be checked against history (`git checkout <commit>`, apply the test, expect
red).

### T1 — Swap-chain geometry contract
**Catches:** `a715d52`, `6d1a605`, `9024f86`, `1ea33a0`/`19163dd`,
`8684cb8`, `06e8953`, `4752ff6`.

Extract the size decision from `OverlayRender::resize` into a pure function
(window w/h, requested render height) → (buffer w/h, window h, ratio). Table
test:

- `(1920,1080,0)` → buffer 1920×1080, ratio 0;
- `(1920,1080,1440)` → buffer 2560×1440, window 1080, ratio 1.3333;
- `(1920,1080,2160)` → buffer 3840×2160, ratio 2.0;
- `(1920,1080,720)` → unchanged (never downscale by request);
- `(1920,1080,20000)` → unchanged (bound);
- same request twice → early-out true;
- window resize with unchanged request → early-out false.

Plus the ratio check: publish function returns 0 until the client height is
known, then the ratio. **The second assertion alone fails `06e8953`**, and the
early-out assertion fails `6d1a605`/`73b4dc2` because two different contracts are
being compared in one integer.

Where: `windows/tests/MSOverlayGeometryTests.cpp`, new target linked against a
small header. No GPU.

### T2 — Depth survives the size difference
**Catches:** `6d1a605`, `73b4dc2`, `8684cb8`, `9024f86`.

WARP `ID3D11Device` + hidden window + blt-model swap chain (both exist in
`MSDepthHost.cpp` already). Feed a 320×180 synthetic shared depth with a
gradient; request a 2× render height; draw; read back the depth attachment.
Assert: every pixel is in `(0,1)`, the gradient is monotonic along the axis it
was built on, and depth is not the cleared `1.0`. Second case: same size →
copy path taken (assert one draw, not 32). Third case: pointer-surfaces where
the client publishes nothing → attachment keeps the previous frame, not the
uploaded stand-in.

This is the single test that would have caught the two reverts and proved the
compensation works, instead of "depth went away" being discovered on a screen.

### T3 — Frame generation present shape
**Catches:** `621cc7a`, `7ae6c5e`, `df06181`.

Same harness as T2. Import two frames differing by a known constant. Draw with
generation on. Assert: `presented_` increases by 2 per draw; the first present's
readback is the 0.5 blend of the two frames (within 1/255); the **count is
identical whether the two frames are equal or differ** — that last assertion is
the motion gate's epitaph, and it also pins the documented behaviour so nobody
re-introduces a heuristic without deciding to.

Propagation half, in T4.

### T4 — Session settings reach the overlay
**Catches:** `d76a335`, `df06181`, `4752ff6`.

Extract the `Session.ini` parse into a pure function (it nearly is: keyword →
env). Test: given `frameGeneration=1`, `outputHeight=1440`, `captureFps=sixty`,
the resulting environment map has the three variables. Then a control-flow test
that **every** path that creates the overlay calls it: `start()` and
`start_renderer()` (or, cheaper and more honest, a repository test asserting
`CreateProcess` for the overlay is reachable from only one helper that applies
settings first). Add `p2160 → 2160` to the Rust mapping so the launcher enum
cannot drift from the Windows parser.

This is the only way the same bug cannot ship twice: `d76a335` and `df06181`
were both "one start path missed the settings."

### T5 — Mirror and library agree
**Catches:** `7054f9f`/`4cc99a6`/`e748158` (policy), `f3e3645`/`230d67e`/
`1417ba6` (visibility), `b9eca47` (path), `326aef4` (reload), `3abc5ba`
(lifetime), and the duplicate scanners.

Filesystem test in temp dirs, using `MSEffectFiles` rather than a new walker:

1. library has `A.fx`, `B.fx`; preset names `A`. Mirror contains `A` only.
   Listing contains `B` and not `A`.
2. `add(B)` → mirror contains `A` and `B` at the **same relative paths** the
   preset mirror produces — specifically, under `Shaders\User`, so one effect
   file exists at one path. This assertion fails on HEAD in both directions:
   `b9eca47` moved Load to the root while the controller still mirrors under
   `User`.
3. wipe the kit directory (simulated exit), rescan → listing still contains
   `A` and `B` from `user-effects`, nothing is reported as installed-but-not-
   loaded that is actually loaded.
4. preset switched to `B` only → `A` pruned from the mirror, still listed.
5. `B.fx` present in both `user-effects\Shaders\Pack` and
   `user-effects\Shaders` — one row, not two, matching `find_effect_files`.

Assertion 2 fails `b9eca47` and still fails on HEAD (Load writes to
`Shaders`, the mirror to `Shaders\User`). Assertion 3 fails the
full-mirror/`4cc99a6` configuration (nothing to list) and the selective one
(`e748158`) if the persisted list is empty. Assertion 5 is the tester already in
the repo, applied to the real path.

### T6 — Detour jobs are isolated
**Catches:** `8a1ff95`, `3460063`, `63fad9c`, `32370d5`, `230d67e`, `9024f86`.

Extend `prismshade_stub_self_test` (`MSStubSelfTest.cpp` already drives the stub
in-process). Call the OM body with:

- a null depth view (the client's normal call) → depth record still advances,
  colour status has a **reason**, not silence (`32370d5`);
- a render target whose `GetResource` faults → depth record and pass ring still
  advance for that call (`9024f86`);
- a bind with no targets → back-buffer fallback taken, status written;
- ask word 0 → no colour copy, depth unaffected (`230d67e`);
- ask word written → exactly one copy inside 100 ms, two binds do not copy
  twice;
- a new pid in the host → the ask word is written again (current latent bug).
- a call through each patched slot asserts the same colour status — this is the
  test that makes `63fad9c` impossible.

The harness reaches the body, so it does not need the client. Faulting views are
the hard part; a vtable thunk in the test that throws from `GetResource` is
enough for the `__try` path.

### T7 — Log contract, for the paths T2/T3 cannot reach
**Catches:** "dead on the automatic path" (`df06181`, `d76a335`), silent colour
(`32370d5`), silent UI scale (`06e8953`).

Run the overlay in `--check`/preview mode with a synthetic feed. Assert the log
contains `OUTPUT upscale=<n> framegen=<n>`, one `COLOUR` line whose reason is a
number, and one `FRAME` line with four fields. Not a substitute for T2, but it
turns "no OUTPUT line at all, which is the tell" into a failing test instead of a
post-mortem. Cheap, and it runs in the existing `prismshade_windows_*` ctest
family.

### T8 — Repository gate: no duplicate implementations
**Catches:** RC6 — and therefore a large share of everything above.

`tools/verify_repository.py` already checks CMake coverage and script modes.
Add three checks, each a handful of lines:

1. no `static` function marked `[[maybe_unused]]` that has a call site (fails
   today on `mirror_preset_effects`, `mirror_loaded_effects`, `draw_library` is
   correctly unused and must be deleted instead);
2. exactly one definition of the library scan (a name/pattern allowlist), so the
   dead `draw_library` cannot come back;
3. `SetEnvironmentVariableA("PRISMSHADE_UI_SCALE"` appears once — one publish
   site, or the test fails.

This is the one test that pays for itself immediately: it fails on HEAD, in
three places.

### Mapping summary

| Root cause | Tests | Earliest failing commit |
|---|---|---|
| RC1 swap-chain size as four contracts | T1, T2 | `a715d52` |
| RC2 shared detour | T6 | `8a1ff95` |
| RC3 two directory truths | T5 | `b9eca47` (and `4cc99a6` for policy) |
| RC4 settings with no owner | T4, T1 (ratio) | `d76a335`, `06e8953` |
| RC5 verification is a log | T2, T3, T7 | `621cc7a` |
| RC6 duplicate implementations | T8, T5.2 | `63fad9c` (colour in two bodies), `1417ba6` (two scanners) |

---

## 5. What is still broken or fragile at HEAD

Ordered by how likely it is to regenerate a report like this one.

1. **Dead UI-scale publish** at `MSWindowsOverlay.cpp:897-904` — cannot run
   (called before `initialize`), and its comment says it is the handshake.
   Delete it or move the publish after the first resize; T8.3 enforces one.
2. **Colour request is one-shot per host, not per process**
   (`MSExternalDepth.cpp:498-504`). Second client in a host session: colour
   silently off. T6 covers it.
3. **Supersampling + depth = 32 fullscreen draws at render resolution**
   (`MSOverlayRender.cpp:748-762`). Correct, expensive, and undocumented in the
   UI: the 4K option doubles that cost again. `21-performance.md` should own the
   number; nothing measures it.
4. **Two library UIs**, one dead (`MSMenu.cpp:4278`). Any future library change
   can land in the dead one.
5. **Two mirror-policy functions marked unused but called**
   (`MSWindowsController.cpp:142`, `:228`) — the attribute is a lie that hides
   which path is live.
6. **Effects page bypasses `MSEffectFiles`**, the only tested implementation of
   "which files does ReShade see." This is how `b9eca47` and the duplicate-copy
   problems came back. The Load destination is currently `Shaders\` while the
   mirror writes `Shaders\User\` — one effect, two copies, both in the glob.
7. **ReShade's own pages are still unscaled** under supersampling — accepted
   limitation, stated in `9024f86`, never listed in `open-issues.md`.
8. **Depth trails (open-issues §1)** are still open on a real machine. T2 would
   not catch a producer-timing trail; that needs the `FRAME … missed=` line the
   doc already asks for.

---

## 6. Priority

If only three tests get written:

1. **T2** (depth survives supersampling). It is the one that unblocks the
   feature that has been reverted three times, and the harness exists.
2. **T5** (mirror and library agree). It closes the longest-running loop in the
   project — three mirror flips and four page moves.
3. **T4** (settings reach the overlay). Two identical bugs, six weeks apart, both
   invisible until a log was read.

Then **T8**, because the duplicate-implementation pattern is what turns each of
these fixes into the next regression.

---

## 7. Commit index

Base: `4cc99a6`. Range audited: `4cc99a6..HEAD` (`6bcf557`), 49 commits.

Colour: `8a1ff95` `3460063` `63fad9c` `32370d5` `230d67e` `74df84f`
`eaeca90` `9024f86` `58a657d` `df36ae9` `569772a` `2dfef96`

Depth: `df36ae9` `569772a` `bb068bd` `58a657d` `73b4dc2` `6d1a605`
`8684cb8` `9024f86` `230d67e` `32370d5`

Supersampling / output scale: `a715d52` `6d1a605` `9024f86` `73b4dc2`
`8684cb8` `06e8953` `4752ff6` `326aef4`

UI scale: `6d1a605` `9024f86` `8684cb8` `06e8953` `e748158`

Effects visibility: `7054f9f` `f3e3645` `4cc99a6` `6d1a605` `230d67e`
`1417ba6` `06e8953` `e748158` `b9eca47` `326aef4`

Frame generation: `d76a335` `4e4973f` `4cc99a6` `df06181` `402ce89`
`621cc7a` `7ae6c5e`

Pre-base commits cited: `1ea33a0` `19163dd` `4e4973f` `d76a335` `7054f9f`
`f3e3645` `cfb4ccf` `bed1e68` `4f79ec8`
