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
