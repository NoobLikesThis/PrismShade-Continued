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
