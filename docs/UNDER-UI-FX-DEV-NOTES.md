# Under-UI FX — developer notes

How Under-UI grading works and what to check when depth-reading effects such as MXAO, SSR,
rim light or depth of field misbehave.

## What Under-UI does

- Effects grade the **pre-UI composite** after Roblox's post chain, before the UI pass.
  Roblox UI stays ungraded.
- Under-UI is the default mode. The menu's **Over UI** switch (`over_ui=1`) runs the
  full-frame path instead.
- Grading is asynchronous: the client publishes a colour/depth pair, the overlay's engine
  grades it, and the client copies the cached graded composite back before drawing UI. A
  missed round trip keeps the previous graded frame.

## Pipeline

1. **Stub** (`windows/stub/MSDepthStub.cpp`)
   - `underui_om` records the scene depth at the scene bind (`underui_record_scene`) and the
     full-size display-format bind after the scene pass as the composite candidate
     (`underui_record_composite`).
   - `underui_ps_boundary` runs from `DxCachePsHook` (context slot 9, patched by `patchom`).
     The first `PSSetShader` after the composite bind is the composite pass; the second is
     the first UI shader. Grade/copy back happens there.
   - `underui_publish_frame` publishes shared colour + depth handles, composite
     width/height/format and the scene depth viewport rect (`kSceneViewport`), then
     increments the request.
   - `underui_collect_graded` copies the finished grade into the private cache; the ack is
     sticky. `underui_copy_back` copies the cached grade over the current pre-UI composite
     so UI draws on top.
2. **Overlay** (`windows/overlay/MSWindowsOverlay.cpp`, `MSOverlayFeed.cpp`,
   `MSOverlayRender.cpp`)
   - The scene worker reads the request and `kSceneViewport` rect, opens the shared
     colour/depth and creates SRVs.
   - `OverlayRender::resample_scene_depth` resamples the shared depth to the full composite
     size using the rect (the same remap the Over-UI raw pass uses).
   - Calls `PrismShadeRenderScene(colour, resampledDepth, frame)`.
3. **Engine** (`windows/engine/MSEffectRuntime.cpp`)
   - Binds the depth SRV and detects depth linearization from the effect source or the
     `prismshade_depth` annotation.
   - Roblox depth is reversed-Z: `RESHADE_DEPTH_INPUT_IS_REVERSED=1`.
   - FOV-dependent effects (`SSR_FIELD_OF_VIEW`, `VERTICAL_FOV`) are patched from the
     measured game camera (`PrismShadeSetFrameCamera`).

## Why MXAO / SSR can break under Under-UI

- **Depth smaller than colour** (lower graphics quality / dynamic resolution): the raw
  shared depth is smaller or a sub-rect of the composite. The stub must publish the scene
  viewport rect and the overlay must resample depth to full composite size before the
  engine samples it. Check `kSceneViewport` and `resample_scene_depth`.
- **No depth under Under-UI**: overlay log shows `depth-sampled=0`. Ensure the stub writes
  paired depth under Under-UI and the overlay resamples it.
- **Effect not detected as depth-linearizing**: source must contain `GetLinearizedDepth`,
  `linear_depth` or `RESHADE_DEPTH_LINEARIZATION_FAR_PLANE`, or declare
  `prismshade_depth = "linear"` / `"raw"` on the depth texture.
- **MXAO / rim light with Real Distances on**: these keep raw depth
  (`keeps_raw_depth_effect`). QINT SSR uses linear depth.
- **SSR bends as the camera moves**: FOV following is stale. Check the camera block
  (`valid=1`, `wanted=1`), `visual_engine_rva` in `offsets.json`, the bridge word
  `kVisualEngineRva`, and the stub's one-time VisualEngine scan fallback.

## Debug checklist

- `PrismShade.ini`: `over_ui=0` (Under-UI), `real_depth`, `steady_effects`,
  `follow_game_camera`.
- Overlay log: `UNDERUI mode=on requested=1 ack=1`, `UNDERUI scene ready=1`,
  `FRAME ... paired=1 depth-sampled=1`.
- Bridge page: `kSceneViewport` rect, `kCameraValid=1`, `kCameraWanted=1`,
  `kVisualEngineRva`.
- Offsets: `prismshade-injector dump <pid>` writes `visual_engine_rva` and
  `visual_engine_view_matrix` into `offsets.json` / `offsets.h`.
- Effect source: depth semantic, linearization, `prismshade_depth` annotation.

## Adding or fixing a depth effect

1. Use `texture DepthBufferTex : DEPTH;` or include `ReShade.fxh` / `qUINT_common.fxh`.
2. If the effect linearizes depth itself, include
   `RESHADE_DEPTH_LINEARIZATION_FAR_PLANE` and `RESHADE_DEPTH_INPUT_IS_REVERSED` (default
   1 for Roblox).
3. If it needs raw reversed-Z depth, annotate the depth texture with
   `prismshade_depth = "raw"`; if it linearizes, use `"linear"`.
4. Test Under-UI at graphics quality 1–10 and with dynamic resolution; verify depth/colour
   alignment with `tools/diag/pair-align`.
5. For FOV-dependent effects (SSR), expose a scalar float uniform named
   `SSR_FIELD_OF_VIEW` or `VERTICAL_FOV`; the engine patches it from the measured camera.
