# Windows PrismShade — Hardware Ray Tracing Architecture

PrismShade's Windows ray tracer is a **D3D12 DXR 1.1 Inline RayQuery** engine (`MSRayTracing`) that runs inside the overlay's D3D12 interop presenter (`MSInteropPresenter`). Because PrismShade sits outside Roblox's internal scene graph and does not receive raw game meshes, it reconstructs a **live + persistent world-space 3D triangle representation** from Roblox's colour buffer, reversed-Z depth buffer, motion vectors, and real camera matrices, then traces reflections and diffuse GI/AO on hardware RT Cores.

---

## 1. High-Level Pipeline

```mermaid
flowchart TD
    A["Roblox D3D11 Frame\n(Colour + Reversed-Z Depth + Camera Matrices)"] --> B["D3D11 <-> D3D12 Shared Interop\n(MSInteropPresenter)"]
    B --> C["1. BuildDepthMesh (320x180)\nUnproject depth -> packed float3 3D mesh\nNaN-sentinel cuts across depth silhouettes"]
    C --> D["2. Persistent 8-Slot World BLAS / TLAS Ring\nSlot 0: Live BLAS (mask 0x01, FAST_BUILD)\nSlots 1..7: Cached Keyframes (mask 0x02, FAST_TRACE)"]
    B --> E["3. 360° Octahedral Sky & Ceiling Probe (256x256)\nUpdateSkyProbe -> ComputeSkyProbeRing -> CompleteSkyProbe\n(Indoor / outdoor auto-detection)"]
    D --> F["4. TraceReflections (Full-Res, cs_6_5 RayQuery)\nStage 0: 1x1 Linear Clip-Space SSR (16+3 steps)\nStage 1: Live BLAS DXR (FORCE_OPAQUE)\nStage 2: Cached Keyframe DXR (off-screen)\nStage 3: 360° Sky / Environment Probe"]
    E --> F
    D --> G["5. TraceGiAo (Half-Res 2x2 Bayer, cs_6_5 RayQuery)\nHardware DXR AO + 1-Bounce Diffuse GI"]
    F --> H["6. DenoiseAndComposite (LDS-Cached Spatio-Temporal)\n4 specialized permutations + 8-neighbor foreground\nsilhouette fade (zero outline, zero floor holes)"]
    G --> H
    H --> I["Export to FX Engine\nRAYTRACE (SSR_RayTex) & RAYTRACE_GI\n(Consumed by qUINT_ssr.fx, BaBa_SSR, etc.)"]
```

---

## 2. Core Components & How Each Stage Works

### A. Live Depth-to-3D Mesh (`BuildDepthMesh`)
- Every frame, `BuildDepthMesh` unprojects the reversed-Z depth buffer using `invViewProj` into a **320×180 world-space triangle grid** (~115K triangles, packed `float3` vertices — 12 bytes/vertex).
- **Adaptive diagonal splitting & silhouette cutting:** For each quad, the shader checks depth discontinuities between corners and chooses the cleaner diagonal; triangles spanning a depth jump (e.g. avatar edge over distant floor/sky) are written with a quiet-NaN vertex sentinel, which DXR 1.1 treats as **inactive primitives** so they never create stretched "curtain" polygons or block rays.

### B. 8-Slot Persistent World-Space Keyframe BLAS/TLAS Ring
Screen-space reflections disappear as soon as geometry leaves the screen or you look up. PrismShade solves this by maintaining an **8-slot hardware BVH ring** in world space:
- **Slot 0 (Live Frame, mask `0x01`):** Rebuilt every frame with `PREFER_FAST_BUILD` and traced with `RAY_FLAG_FORCE_OPAQUE` (100% fixed-function RT Core hardware, zero shader callbacks).
- **Slots 1–7 (Cached World Keyframes, mask `0x02`):** Whenever the camera moves or rotates past a threshold, the current depth mesh + half-res colour snapshot (`CopyKeyframeColour`) is promoted into a persistent `PREFER_FAST_TRACE` BLAS slot.
- All active slots are combined into a single **TLAS** (`SceneBVH`) each frame, giving rays real 3D world geometry behind the camera, above the frustum, and behind occluders.

### C. 360° Octahedral Sky & Indoor-Aware Environment Probe
- `UpdateSkyProbe` accumulates observed sky pixels (positive weight) and overhead indoor ceiling pixels (negative weight) into a persistent **256×256 octahedral map**.
- `ComputeSkyProbeRing` (single 48-thread group) summarizes 4 elevation rings × 12 azimuth sectors to compute `indoorFactor` — preventing stale outdoor blue sky from bleeding onto floors after walking indoors, while requiring strong ceiling dominance (`0.55..0.85`) so looking down past trees/arches outdoors never falsely triggers indoor mode.
- `CompleteSkyProbe` fills unobserved sky directions smoothly from observed azimuth/elevation arcs so steep look-down floor reflections stay continuous without cutoffs.

### D. Hybrid 4-Stage Reflection Tracing (`TraceReflections`)
Reflections run at **full resolution** (`cs_6_5` Inline `RayQuery`) using a strict **SSR-first, DXR-second** hierarchy so on-screen silhouettes stay razor-sharp while off-screen reflections never vanish:
1. **Stage 0 — Full-Res 1×1 Linear Clip-Space SSR:** Projects the ray start and end through `viewProj` once outside the loop, marches 16 quadratic steps in clip space + 3 binary refinements. Gives exact 1×1 pixel silhouettes for all on-screen avatars, cubes, and walls with zero BLAS stair-stepping.
2. **Stage 1 — Hardware DXR Live BLAS (`0x01`, `FORCE_OPAQUE`):** Only runs if Stage 0 missed. Includes a coarse depth-mesh self-intersection skip guard.
3. **Stage 2 — Hardware DXR Cached World Keyframes (`0x02`):** Skipped completely when Stage 0 SSR already hit (~80% of floor pixels). For off-screen/behind-occluder rays, traces the 7 cached keyframe BLASes with:
   - Pure-ALU front-face & distance culling,
   - **Live-depth free-space carving** (rejects stale cached triangles where the live frame now shows empty space or closer live geometry),
   - **Moved-avatar rejection** (prevents ghost copies of your 3rd-person character from lingering in cached frames).
4. **Stage 3 — 360° Completed Sky / Environment Probe:** Seamless fallback for rays escaping into the sky or overhead ceiling.

### E. Half-Res Hardware DXR GI & AO (`TraceGiAo`)
- Runs at half resolution (`width/2 × height/2`) with a 2×2 Bayer pattern, tracing short-to-medium hemisphere rays against `SceneBVH` for hardware-accelerated ambient occlusion and 1-bounce diffuse colour bleeding.

### F. LDS-Cached Edge-Aware Denoiser & Silhouette Protection (`DenoiseAndComposite`)
- Compiled into **4 specialized DXIL permutations** (`DENOISE_MODE 0..3`: standalone composite, reflection layer export, GI/AO layer export, or both) so unused channels pay zero register/bandwidth cost.
- Loads a `10×10` tile (`8×8` + `1px` halo) into `groupshared` LDS memory for edge-aware bilateral spatial filtering, same-depth hole inpainting, and motion-vector-reprojected temporal variance clamping (`HistReflRead`/`Write`, `HistGiAoRead`/`Write`).
- **Foreground-only 8-neighbor silhouette fade:** In reversed-Z, foreground edges (avatars, cubes) have larger depth than background neighbors behind them. Fading *only* the foreground side eliminates 1px bright reflection outlines around dark avatars while keeping 100% reflection alpha on background floor pixels (zero holes).

---

## 3. FX Shader Integration (`RAYTRACE` / `RAYTRACE_GI`)

When running Under-UI effects, `MSInteropPresenter` exports the denoised reflection texture (`RAYTRACE` semantic → `SSR_RayTex`) and GI/AO texture (`RAYTRACE_GI`) directly into the D3D11 FX engine:
- **`qUINT_ssr.fx` (patched via `windows/engine/patches/qUINT_ssr.fx.patch`):**
  - Samples `SSR_RayTex` with `POINT` filtering (1-tap, zero bilinear silhouette bleed).
  - Automatically skips its own 128-step screen-space march (`trace.num_steps = 0`) whenever `SSR_RAYTRACED > 0.5` and `SSR_RAY_PRIORITY * SSR_RAY_LAYER >= 0.999`, avoiding duplicate full-res raymarching.
  - Applies a lazy foreground-only 8-neighbor silhouette + grazing-normal guard and maintains consistent floor Fresnel strength across steep downward camera angles (`SSR_STEEP_REFLECT`) without double-premultiply darkening in `PS_FilterV`.
- Other compatible shaders (e.g. `BaBa_SSR`) receive the same `RAYTRACE` / `RAYTRACE_GI` semantics via `MSEffectPatch.cpp`.

---

## 4. Requirements, Files & Rebuilding Shaders

- **Hardware Requirement:** DirectX 12 GPU supporting **DXR Tier 1.1** (`D3D12_RAYTRACING_TIER_1_1` for inline `RayQuery` in `cs_6_5` compute shaders). On unsupported GPUs, `RayTracingRenderer::initialize` cleanly reports unavailable and PrismShade falls back to normal screen-space effects with zero crashes.
- **Key Source Files:**
  - Host & D3D12 BVH/TLAS/pipeline orchestration: [MSRayTracing.h](file:///C:/Users/Kai/windows%20prismshade%20new%20engine/windows/overlay/MSRayTracing.h), [MSRayTracing.cpp](file:///C:/Users/Kai/windows%20prismshade%20new%20engine/windows/overlay/MSRayTracing.cpp)
  - All 12 SM 6.5 HLSL kernels: [MSRayTracing.hlsl](file:///C:/Users/Kai/windows%20prismshade%20new%20engine/windows/overlay/shaders/MSRayTracing.hlsl)
  - Embedded precompiled DXIL bytecode (12 kernels): [MSRayTracingDxil.h](file:///C:/Users/Kai/windows%20prismshade%20new%20engine/windows/overlay/MSRayTracingDxil.h)
  - Interop wiring & layer export: [MSInteropPresenter.cpp](file:///C:/Users/Kai/windows%20prismshade%20new%20engine/windows/overlay/MSInteropPresenter.cpp)
  - FX shader integration patch: [qUINT_ssr.fx.patch](file:///C:/Users/Kai/windows%20prismshade%20new%20engine/windows/engine/patches/qUINT_ssr.fx.patch), [MSEffectPatch.cpp](file:///C:/Users/Kai/windows%20prismshade%20new%20engine/windows/engine/MSEffectPatch.cpp)
  - Hardware & Under-UI test suites: [MSRayTracingD3D12Test.cpp](file:///C:/Users/Kai/windows%20prismshade%20new%20engine/windows/tests/MSRayTracingD3D12Test.cpp), [MSUnderUiRayTracingTest.cpp](file:///C:/Users/Kai/windows%20prismshade%20new%20engine/windows/tests/MSUnderUiRayTracingTest.cpp)
- **Recompiling DXIL after editing `MSRayTracing.hlsl`:**
  Compile all 12 kernels with `dxc.exe -T cs_6_5 -O3` using their pass defines (`COMPUTE_PREPASS=1`, `COMPUTE_SKY_RING=1`, `COMPUTE_UTILITY=1`, `TRACE_PASS=1`, `DENOISE_PASS=1` + `DENOISE_MODE=0..3`) and pack them into `MSRayTracingDxil.h` via `tools/gen_dxil_header.py --multi`.
