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
