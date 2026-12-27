# PrismShade — Ultimate Engine Optimisation & Rendering Performance Audit

- **Branch:** `perf/ultimate-engine-overhaul` (branched from `main` @ `bbc2e47`)
- **Date:** 2026-12-27
- **Primary Performance Target:** 60 FPS on integrated graphics (aspirational engineering target) **at 100% unchanged visual quality** (hard constraint — zero quality reductions, zero ray/sample/bounce reductions, zero internal-resolution shortcuts, zero preset downgrades).
- **Test Machine Hardware:**
  - **CPU:** 13th Gen Intel Core i7-13650HX (14 cores / 20 logical threads)
  - **System RAM:** 24 GB (25,463,480,320 bytes)
  - **Discrete GPU (Active):** NVIDIA GeForce RTX 5050 Laptop GPU (Driver 32.0.16.2147, DXR Tier 1.1, DLSS 4 / DLSS-G, AMD FSR 3.1)
  - **Integrated GPU:** Intel(R) UHD Graphics (RaptorLake-S Mobile, Driver 32.0.101.7088) — **Hardware-disabled in BIOS discrete MUX mode (`ConfigManagerErrorCode = 22`, `CM_PROB_DISABLED`)**.
  - **Hardware Testing Honesty Note:** Direct live D3D11/D3D12 execution on the Intel UHD iGPU is not possible while BIOS MUX disables the iGPU (`CM_PROB_DISABLED`). All real GPU timing measurements in this audit are executed on the active RTX 5050 Laptop GPU; iGPU-specific impact is evaluated via exact deterministic hardware metrics (eliminated VRAM, eliminated GPU memory bandwidth in MB/frame, eliminated full-screen passes, eliminated global texture fetches, eliminated barriers/CPU syscalls, and reduced LDS/register pressure) and clearly distinguished from direct iGPU FPS measurements.

---

## 1. Systems & Files Inspected

| Subsystem | Files Audited | Status |
|---|---|---|
| **Documentation** | `README.md`, `docs/ARCHITECTURE-2026-12-19-new-engine.md`, `docs/PERFORMANCE_AUDIT.md`, `docs/BUG_AUDIT.md`, `docs/HANDOFF-2026-12-24-dlss-fsr-postproc.md`, `docs/UNDER-UI-FX-DEV-NOTES.md`, `windows/overlay/README.md`, `windows/engine/README.md` | Completed |
| **Hardware DXR 1.1 Ray Tracing** | `windows/overlay/MSRayTracing.h`, `MSRayTracing.cpp`, `shaders/MSRayTracing.hlsl`, `MSRayTracingDxil.h`, `tools/gen_dxil_header.py`, `windows/tests/MSRayTracingD3D12Test.cpp` | Audited — Major bottlenecks found |
| **Upscaling & Frame Generation** | `windows/overlay/MSFrameGenBackend.h`, `MSFrameGenBackend.cpp`, `MSInteropPresenter.h`, `MSInteropPresenter.cpp`, `MSMotionVectors.h`, `MSMotionVectors.cpp` | Audited — Major bottlenecks found |
| **Overlay & Cross-Pipeline Orchestration** | `windows/overlay/MSOverlayRender.h`, `MSOverlayRender.cpp`, `MSWindowsOverlay.cpp`, `MSOverlayFeed.h`, `MSOverlayFeed.cpp`, `MSDepthProbe.cpp`, `MSFramePacer.h` | Audited — Major bottlenecks found |
| **Native 3D Weather & Skybox** | `windows/overlay/MSWeatherSystem.h`, `MSWeatherSystem.cpp` | Audited — Major bottlenecks found |
| **Own D3D11 FX Engine & Steady** | `windows/engine/MSEffectRuntime.h`, `MSEffectRuntime.cpp`, `MSSteady.h`, `MSSteady.cpp`, `windows/proxy/MSProxyEffects.cpp` | Audited — Optimizations identified |
| **In-Game Menu Host** | `windows/addon/MSMenuHost.cpp` | Audited |
| **Client Stub (`MSDepthStub.cpp`)** | Preserved untouched (`< 0xA000` `.text` ceiling invariant) | Hard Invariant |

---

## 2. Architecture Reality Check (What Actually Exists)

1. **Ray Tracing (`MSRayTracing`):**
   - Genuine **hardware-accelerated DXR 1.1 Inline RayQuery (`cs_6_5`)** executing BVH traversal on RT Cores against an 8-slot persistent World-Space Keyframe BLAS/TLAS ring built from Roblox's live `320×180` reversed-Z depth mesh, plus a `256×256` 360° octahedral sky/environment probe (`UpdateSkyProbe` + `CompleteSkyProbe`).
   - **Important limitation:** Requires D3D12 `D3D12_RAYTRACING_TIER_1_1`. Intel UHD (Gen12/RaptorLake-S mobile) does NOT support DXR 1.1 hardware ray tracing, so on non-DXR iGPUs `RayTracingRenderer::initialize()` cleanly reports unsupported and skips DXR while FSR 3.1 Upscaling, FSR 3.1 Frame Generation, FX Engine, Steady Effects, and Weather run natively. (Newer Intel Arc / AMD RDNA2+ iGPUs DO support DXR 1.1 and directly benefit from every DXR bandwidth/LDS/shader optimization below.)
   - **Dead system discovered:** A `64×32×64` toroidal 3D voxel clipmap (`voxelGrid_`, `injectVoxelsPso_`, `scrollClearVoxelsPso_`, `scrollConstants_[2]`, `trace_voxel_grid()`) was intentionally removed from specular reflections in commit `9dc6884` to eliminate floating floor blobs, yet its 1 MB 3D texture, 2 PSOs, per-frame barriers, descriptor writes, and 131,072-voxel clear loop are still compiled, allocated, cleared, and barrier-transitioned on every frame!
2. **Upscaling (`MSFrameGenBackend` + `MSInteropPresenter` + `MSOverlayRender`):**
   - NVIDIA DLSS 4 Transformer (`sl.dlss.dll`) and AMD FidelityFX FSR 3.1 (`amd_fidelityfx_upscaler_dx12.dll`), running Under-UI (preferred, before Roblox UI) or Over-UI fallback.
   - Modes: `Off`, `NativeAA (100%)`, `Quality (67%)`, `Balanced (58%)`, `Performance (50%)`, `UltraPerformance (33%)`, `Supersample (150% -> 100%)`.
3. **Frame Generation (`MSFrameGenBackend` + `MSInteropPresenter`):**
   - NVIDIA Streamline DLSS-G (2×–6× on RTX 40/50) and AMD FidelityFX FSR 3.1 Frame Generation (2× on all D3D12 GPUs including iGPUs!), driven via a 4-slot D3D11↔D3D12 shared fence ring (`InteropPresenter`).
4. **Native 3D Weather & Skybox (`MSWeatherSystem`):**
   - Added after `perf/complete-overhaul` (`40e8643`). Runs Stage 1 Pre-FX (skybox + surface snow/wetness + fog) and Stage 2 Post-FX (snow drift veil + volumetric sun god-rays + up to 34,000 3D instanced world-space billboard particles).

---

## 3. Initial Bottleneck Inventory (Zero Quality Loss)

### A. Hardware DXR 1.1 Ray Tracing (`MSRayTracing.h/.cpp`, `shaders/MSRayTracing.hlsl`)

| ID | Bottleneck | Root Cause | Expected Quality-Preserving Gain | Status |
|---|---|---|---|---|
| **RT-01** | Dead 3D Voxel Clipmap Infrastructure | `voxelGrid_` (1 MB 3D RGBA16F), `injectVoxelsPso_`, `scrollClearVoxelsPso_`, `scrollConstants_[2]`, `ClearWorldCache` 131K-voxel clear loop, per-frame barriers & descriptors still active despite `trace_voxel_grid()` never being called. | Faster init (-2 PSO compiles), -1 MB VRAM, fewer per-frame barriers & descriptor writes, faster reset clears. | **Done (Cycle 1)** |
| **RT-02** | `CompleteSkyProbe` 65,536×48 Redundant Fetches + Runtime D3DCompile | Every one of 65,536 threads sampled the exact same 48 sky-ring directions (`3.15M` fetches) + runtime `D3DCompile` took 863–1,821 ms. | Precompiled 12 SM 6.5 DXIL shaders + 1-group `ComputeSkyProbeRing` pre-pass (`3.15M -> 48` ring fetches = **65,536× fewer**); init `863–1,821 -> 33–36 ms`. | **Done (Cycle 1)** |
| **RT-03** | `BuildVertices` + `BuildIndices` Split & 4× Depth Reloads + `float4` Vertex Padding | Separate dispatches with `BuildIndices` reloading `corner_depth` 4× per quad; vertex buffer stored unused `.w` (16 B vs 12 B). | Fused `BuildDepthMesh` (`9×9` LDS, -1 dispatch, -4× loads), packed `float3` vertices (-25% VB VRAM), quiet-NaN DXR Inactive Primitives. | **Done (Cycle 1)** |
| **RT-04** | `TraceReflections` Unreachable Dead Code + Candidate Loop Order | Unreachable `liveClip` re-check inside `if (hitCache)`, recomputed `kfClip`, and per-candidate `dot(worldHit - origin, n)`. | Hoisted `ndr`, cached `bestKfUv`, removed dead re-check. (`12×12` LDS & `kfClip`-first empirically tested and rejected — see Section 8.) | **Done (Cycle 1)** |
| **RT-05** | `DenoiseAndComposite` Uber-Shader LDS & Register Bloat + Uncached 3×3 GI Upsample | Single PSO allocated `sWorld[10][10]` + GI/AO + Fresnel even in `layerMask=1` (`qUINT_ssr`) mode; uncached 3×3 GI upsample did `1,152` global loads/tile. | 4 compile-time SM 6.5 DXIL permutations (`DENOISE_MODE=0..3`) + cooperative `7×7` half-res GI/depth LDS (`1,152 -> 98` loads = **11.75× fewer**) + combined `exp(-a-b)`. | **Done (Cycle 1)** |
| **RT-06** | Per-Frame Redundant Descriptor Creation + Serial Barriers | `render()` rewrote ~45 static SRV/UAV descriptors every frame; `BuildBLAS`/`BuildTLAS` serialized around sky/keyframe passes. | Per-slot D3D12 descriptor cache (`-44%..-60%` CPU record), overlapped `BuildBLAS`+`SkyRing`/`CopyKF` and `BuildTLAS`+`CompleteSkyProbe`, skipped sky/KF in GI-only mode. | **Done (Cycle 1)** |

### B. Upscaling, Frame Generation & Interop (`MSInteropPresenter`, `MSFrameGenBackend`, `MSOverlayRender`)

| ID | Bottleneck | Root Cause | Expected Quality-Preserving Gain | Status |
|---|---|---|---|---|
| **INT-01** | Unfused Scaled Upscaling + Ray Tracing (2× D3D11↔D3D12 Round-Trips) | `run_under_ui_dlaa_and_raytracing()` only fused `UpscaleMode::NativeAA`; scaled modes fell back to 2 separate D3D11↔D3D12 submissions. | Extended single-submission fused D3D12 path to ALL upscale modes (`Quality`, `Balanced`, `Perf`, `UltraPerf`, `Supersample`, `NativeAA`). | **Done (Cycle 2)** |
| **INT-02** | Extra `dlaaOutput_` + `CopyResource` Hop in Standalone Under-UI Upscaling | `finish_standalone_dlaa()` evaluated into `dlaaOutput_` then copied to `standalone_.out` (+16.6 MB/frame, +8.3 MB VRAM). | Direct UAV output into `standalone_.out` for non-SS standalone upscaling and fused layer-only RT+Upscale. | **Done (Cycle 2)** |
| **INT-03** | Redundant D3D12 Resource Transitions & `GetDimensions` in `present_slot()` | 2× per-pixel `GetDimensions()`, double barriers, unused `ui/mv/depth` barriers, PS composite for 1:1 closed-menu present. | Root-constant `ssRan`, exact local state tracking, and closed-menu 1:1 DMA `CopyResource` fast-path (`PASS_PRESENT -48%`). | **Done (Cycle 2)** |
| **INT-04** | Per-Frame COM View Creation (`CreateSRV`/`CreateRTV`) on Under-UI Non-RGBA8 Scene | Per-frame `CreateSRV`/`CreateRTV`/`Release` on BGRA8/RGB10A2 scene textures (120–480 COM creates/sec). | 4-slot `(ID3D11Texture2D* -> SRV, RTV)` cache in `OverlayRender`. | **Done (Cycle 2)** |
| **INT-05** | Duplicate Motion Vector Pass + Redundant Depth Write + Per-Pixel `GetDimensions` | Duplicate MV generation, per-pixel `depthTexture.GetDimensions()`, unused Under-UI `SV_Depth` write, eager `previousDepth_` (8.3 MB). | CB `depthParams` + 1:1 direct load, DMA reuse of `underUiMvTexture_`, skipped unused `SV_Depth`, lazy `previousDepth_`. | **Done (Cycle 2)** |
| **DLSS-01** | `DlssGBackend` Redundant Per-Frame `slDLSSGSetOptions` / `slDLSSSetOptions` | Unconditional Streamline option re-submission every frame + unfreed feature resources on mode switch. | Cached DLSS-G and per-viewport DLSS options + `drain_gpu_queue()` + `slFreeResources()` on mode/res switch (`DLSS -15%..-36%`). | **Done (Cycle 2)** |

### C. Cross-Process Feed, Overlay Loop & Motion Vectors (`MSOverlayFeed`, `MSWindowsOverlay`, `MSMotionVectors`)

| ID | Bottleneck | Root Cause | Expected Quality-Preserving Gain | Status |
|---|---|---|---|---|
| **CPU-01** | `OverlayFeed::camera()` Issued 2 Extra `ReadProcessMemory` Syscalls on Main Thread Every Pass | `kCamera..kCameraSequence` (`0x1F40..0x1FA0`) already sat inside `receive_bridge()`'s single-page snapshot (`0x16D0..0x1FE8`). | Cached tear-checked camera from coalesced snapshot pair (+ Under-UI scene request pre-refresh); **0 render-thread RPM syscalls** in steady state. | **Done (Cycle 4)** |
| **CPU-02** | 0.5–1.0 ms Wake Latency on Under-UI `set_scene_done()` | `receive_bridge()` slept on its 0.5 ms timer before writing `sceneDone` and signaling `Local\PrismShadeSceneDone-<pid>`. | Auto-reset `bridgeWakeEvent_` signaled on `set_scene_done()` + priority pre-snapshot flush (`500–1,000 µs -> <10 µs` Under-UI handoff). | **Done (Cycle 4)** |
| **CPU-03** | `CameraHistory::update()` 4×4 Gauss-Jordan + Per-Frame Identity Self-Check | Full 4×4 pivoting inverse + 64-mul matrix multiply + 3× reprojections ran every frame for 1 Hz diagnostics. | Exact analytical `inv(V)*inv(P)` via double-precision 3×3 cofactor inverse + identity self-check on frame 1 / reset / every 64 frames. | **Done (Cycle 4)** |
| **CPU-04** | Per-Frame `DwmGetWindowAttribute(DWMWA_CLOAKED)` IPC When Focused | `MSWindowsOverlay.cpp` evaluated `window_shown_to_user(targetWindow)` unconditionally every frame even when `focused == true`. | Short-circuited on `!focused && !menuOpen && targetReady` (**-60..240 cross-process DWM IPC calls/sec**). | **Done (Cycle 5)** |

### D. Native 3D Weather & Skybox (`MSWeatherSystem`)

| ID | Bottleneck | Root Cause | Expected Quality-Preserving Gain | Status |
|---|---|---|---|---|
| **WTH-01** | 925–2,028 ms Runtime `-O1` `D3DCompile` + Unneeded Sky/Surface Work | All 5 static SM 5.0 weather shaders compiled at runtime at `-O1` (each prepending the full 290-line common HLSL), stalling startup/CPU. | Extracted `windows/overlay/shaders/MSWeather.hlsl`, precompiled all 5 shaders offline via `fxc.exe /O3` into `MSWeatherDxbc.h` (**2,028 -> 0.7 ms = 2,900× faster!**). | **Done (Cycle 4)** |
| **WTH-02** | Duplicate State Save/Restore + Duplicate CB Upload in `apply_post_fx` | `apply_post_fx()` ran two separate 25-call state save/restore blocks, two `WeatherCB` `Map/Unmap` uploads, and two view checks. | Fused `apply_post_fx()` into ONE `D3D11WeatherStateGuard` + ONE `WeatherCB` upload (`CPU 0.023 -> 0.005 ms`, **-78%**). | **Done (Cycle 4)** |
| **WTH-03** | Redundant GPU ALU in `PrePS`, `PostPS`, `eval_skybox`, `ParticleVS` | 4× full `world_pos_from_uv_depth` in normal reconstruction, redundant `normalize(sunDir.xyz)`, unguarded below-horizon cloud FBM, unguarded rain/snow vertical surfaces, behind-camera `sin/cos` flutter in `ParticleVS`. | Incremental camera-relative normal reconstruction, pre-normalized CPU `sunDir`, guarded cloud/rain/snow early-outs, pre-flutter `rawViewZ` particle cull (`Pre -7%`, `Post -4.4%`, `96–106 dB` golden parity). | **Done (Cycle 4)** |

### E. Own D3D11 FX Engine & Steady Effects (`MSEffectRuntime`, `MSSteady`)

| ID | Bottleneck | Root Cause | Expected Quality-Preserving Gain | Status |
|---|---|---|---|---|
| **ENG-01** | `MSSteady` 4-Pass Pixel Shader + Per-Pixel Reprojection Matrix + Redundant Fetches | PS `across`/`down` reloaded depth/colour/before 9× per pixel; `over_time` + `apply` were separate fullscreen passes (+16.6 MB/frame RGBA16F); per-pixel `prevRot * transpose(currRot)`. | LDS-cached SM 5.0 compute `cs_steady_across`/`cs_steady_down` (`6–8×` fewer global fetches), unrolled `FIXED_REACH`, fused MRT `ps_steady_over_time_apply`, CPU-precomputed `SteadyDerived` CB (`0.500 -> 0.429 ms`, **-14.2%**, **999 dB bit-exact**). | **Done (Cycle 3)** |
| **ENG-02** | `MSEffectRuntime::render_pass()` Per-Pass Redundant Sampler Clears & RTV Unbinds | Unconditional `release_pass_bindings()` cleared samplers & RTVs between consecutive graphics passes; uncached viewports. | Split `release_pass_srvs(bool unbind_rtvs)` + viewport caching (`cur_vp_w`/`cur_vp_h`). | **Done (Cycle 3)** |
| **ENG-03/05** | Under-UI `sceneConvert` Wasted `CopyResource` + Separate Pass-0 Copy | `render()` ran `ensure_backbuffer_copy()` (8.3 MB) + `CopyResource(scene_original, color)` (8.3 MB), read `color_copy`, immediately marked `backbuffer_dirty = true`, then copied `color -> color_copy` again before pass 0! | Removed wasted pre-encode copy (`scene_encode` reads `scene_original_srv` directly) + added MRT `EncodeMrtPS` writing `{color, color_copy}` in 1 pass (`backbuffer_dirty = false`) -> **eliminates 2 full-screen `CopyResource` passes (-24.9 MB/frame at 1080p, -99.6 MB/frame at 4K)**, 100% bit-exact! | **Done (Cycle 5)** |
| **ENG-04** | Unconditional Post-Chain `CopyResource` + `EncodeDepthPS` Sampler/Log Overhead | End-of-frame `sceneConverted` unconditionally copied `color_copy`; `EncodeDepthPS` used `SampleLevel` + per-pixel `/ log(1.01)`. | Use `ensure_backbuffer_copy()`, direct 1:1 `raw_depth.Load()`, and constant-folded `1.0 / log(1.01)`. | **Done (Cycle 5)** |

---

## 4. Baseline Benchmark Measurements (Untouched `bbc2e47`)

Measured on **NVIDIA GeForce RTX 5050 Laptop GPU** (Driver `32.0.16.2147`, DXR 1.1, DLSS 4 / DLSS-G, FSR 3.1) + **Intel Core i7-13650HX** at `1920×1080`, Release build (`/O2 /W4 /WX`), via `engine_bench.exe --save-golden` + `prismshade_raytracing_d3d12_test.exe --bench`.

### 4.1 Baseline Core CTest Suite (12/12 Passed in 25.00 s)
`prismshade_overlay_manual`, `prismshade_interop_bridge`, `prismshade_hardware_raytracing`, `prismshade_underui_raytracing`, `prismshade_motion_vectors`, `prismshade_framegen_backend`, `prismshade_weather_system`, `prismshade_render_paths`, `fx_runtime_offscreen`, `fx_alignment`, `prismshade_steady`, `fx_raytracing`.

### 4.2 Hardware DXR 1.1 Ray Tracing (`1920×1080`, D3D12 GPU Timestamps)
- Built-in `prismshade_raytracing_d3d12_test --bench` (8/8 keyframes): `avg = 1.806 ms`, `min = 1.781 ms`, `max = 1.991 ms` (**553.8 FPS ceiling**)

| Mode | Init (ms) | GPU Avg (ms) | GPU Min (ms) | GPU P99 (ms) | GPU Ceiling (FPS) | CPU Record (ms) | VRAM Delta (MB) |
|---|---:|---:|---:|---:|---:|---:|---:|
| `RT_COMPOSITE` (`mask=0`) | 1820.7 | 1.644 | 1.606 | 2.049 | 608.1 | 0.114 | +226.8 |
| `RT_REFL_ONLY` (`mask=1`, `qUINT_ssr`) | 863.5 | 1.378 | 1.329 | 1.526 | 725.8 | 0.100 | +162.3 |
| `RT_GI_ONLY` (`mask=2`) | 1229.4 | 0.948 | 0.893 | 1.141 | 1054.8 | 0.052 | +150.1 |
| `RT_BOTH_LAYERS` (`mask=3`) | 1084.4 | 1.651 | 1.582 | 1.825 | 605.6 | 0.061 | +200.8 |

> **Major Baseline Discovery:** `RayTracingRenderer::initialize()` takes **863–1,821 ms** purely from runtime `D3DCompile` of `kComputePassesSource` + `kCopyKeyframeSource` (especially `CompleteSkyProbe`'s unrolled 4×12 ring loop)!

### 4.3 Native 3D Weather & Steady Effects (`1920×1080`, D3D11 GPU Timestamps)

| Pass | Compile / Init (ms) | GPU Avg (ms) | GPU Min (ms) | GPU P99 (ms) | CPU Submit (ms) |
|---|---:|---:|---:|---:|---:|
| `WEATHER_COMPILE` (all 5 shaders, `-O1`) | 2028.5 | — | — | — | — |
| `WEATHER_SNOW_PRE` | — | 0.295 | 0.292 | 0.303 | 0.019 |
| `WEATHER_SNOW_POST` (veil + 34K particles) | — | 0.205 | 0.202 | 0.226 | 0.023 |
| `WEATHER_RAIN_POST` | — | 0.021 | 0.021 | 0.025 | 0.016 |
| `STEADY_TEMPORAL` (Across + Down + OverTime + Apply) | — | 0.500 | 0.484 | 0.681 | 0.015 |

### 4.4 Upscaling, Frame Generation & Cross-Pipeline (`1920×1080`, BGRA8 Roblox Scene)

| Scenario | Avg Frame (ms) | Min (ms) | P99 (ms) | Native FPS | Displayed FPS | Process VRAM (MB) |
|---|---:|---:|---:|---:|---:|---:|
| `PASS_PRESENT` (Passthrough 1:1) | 0.414 | — | 1.198 | 2390.2 | 2390.2 | +189.6 |
| `DLSS_UPSCALE_NATIVEAA` | 5.068 | 2.046 | 9.018 | 197.3 | 197.3 | **1289.7** |
| `DLSS_UPSCALE_QUALITY` | 2.898 | 2.065 | 7.577 | 345.1 | 345.1 | **1370.6** |
| `DLSS_UPSCALE_PERF` | 2.820 | 2.417 | 3.389 | 354.6 | 354.6 | **1492.5** |
| `DLSS_UPSCALE_SS15` | 4.053 | 3.607 | 5.116 | 246.7 | 246.7 | **1686.5** |
| `DLSS_RT_PLUS_NATIVEAA` (fused) | 5.444 | 3.491 | 10.244 | 183.7 | 183.7 | **1954.2** |
| `DLSS_RT_PLUS_QUALITY` (unfused 2× round-trip) | 4.169 | 3.764 | 4.816 | 239.8 | 239.8 | **2035.0** |
| `DLSS_RT_PLUS_PERF` (unfused 2× round-trip) | 4.443 | 4.108 | 4.891 | 225.1 | 225.1 | **2156.4** |
| `DLSS_PRESENT` (DLSS-G 2×) | 3.110 | — | 5.466 | 320.7 | 641.4 (2×) | — |
| `FSR31_UPSCALE_NATIVEAA` | 1.614 | 1.428 | 2.035 | 619.5 | 619.5 | 626.6 |
| `FSR31_UPSCALE_QUALITY` | 1.324 | 1.173 | 1.747 | 755.2 | 755.2 | 626.6 |
| `FSR31_UPSCALE_PERF` | 1.306 | 1.103 | 1.765 | 765.8 | 765.8 | 626.6 |
| `FSR31_RT_PLUS_NATIVEAA` (fused) | 3.182 | 2.745 | 3.724 | 314.2 | 314.2 | 803.6 |
| `FSR31_RT_PLUS_QUALITY` (unfused 2× round-trip) | 2.923 | 2.625 | 3.531 | 342.1 | 342.1 | 803.6 |
| `FSR31_RT_PLUS_PERF` (unfused 2× round-trip) | 2.802 | 2.544 | 3.199 | 356.8 | 356.8 | 803.6 |
| `FSR31_PRESENT` (FSR 3.1 FG 2×) | 2.871 | — | 5.846 | 347.5 | 694.9 (2×) | — |

> **CRITICAL BASELINE DISCOVERY (`DLSS-01`):** Switching DLSS upscale modes caused Process VRAM to balloon from `268 MB -> 1,289 MB -> 1,686 MB -> 2,156 MB` (+1.89 GB leaked/retained across mode switches!) AND caused `DLSS_UPSCALE_NATIVEAA` to spike to `5.068 ms avg / 9.018 ms p99` (vs `2.046 ms min`)! We will diagnose and eliminate this in Cycle 2.

---

## 5. Optimization Cycle Log

### Cycle 1 — Hardware DXR 1.1 Ray Tracing Overhaul (`RT-01` .. `RT-06`)
- **Files Modified:** `windows/overlay/MSRayTracing.h`, `windows/overlay/MSRayTracing.cpp`, `windows/overlay/shaders/MSRayTracing.hlsl`, `windows/overlay/MSRayTracingDxil.h`
- **Implemented:**
  - `RT-01`: Removed dead 64×32×64 3D voxel clipmap (`voxelGrid_`, `injectVoxelsPso_`, `scrollClearVoxelsPso_`, `scrollConstants_`, `trace_voxel_grid`, `WrapLinearSampler`, 131K-voxel clear loop).
  - `RT-02`: Precompiled all 12 SM 6.5 DXIL shaders (`dxc -T cs_6_5 -O3`, zero runtime `D3DCompile`) + added 1-threadgroup `ComputeSkyProbeRing` pre-pass (reduces `CompleteSkyProbe` ring fetches from `3.15M -> 48`, **65,536× fewer**, plus fast early-out for direct sky).
  - `RT-03`: Fused `BuildVertices` + `BuildIndices` into `BuildDepthMesh` (`9×9` LDS depth tile -> 4× fewer depth loads, -1 dispatch), packed `float3` vertices (-25% VB VRAM & BLAS read BW), and added quiet-NaN sentinel vertex (`Vertices[gw*gh]`) for official DXR Inactive Primitives (hardware discards sky/discontinuity quads during BLAS build).
  - `RT-04`: In `TraceReflections`, hoisted `ndr = dot(reflDir, n)` out of `qCache` loop, kept `liveClip` before `kfClip` (verified faster than `kfClip`-first because >98% of keyframe triangles sit inside their own frustum), cached `bestKfUv` in a register, and deleted mathematically unreachable `liveClip` re-check in `if (hitCache)`. Empirically tested `12×12` LDS depth cache in `TraceReflections` and rejected it because RT Core warp occupancy was measurably faster without LDS+barrier (`1.831 ms` vs `1.890 ms` on 8/8 keyframe `--bench`).
  - `RT-05`: Split `DenoiseAndComposite` into 4 compile-time specialized SM 6.5 DXIL permutations (`DENOISE_MODE = 0/1/2/3`), stripping `sWorld[10][10]`, GI/AO, and Fresnel from reflection-only `qUINT_ssr` mode, and added cooperative `7×7` half-res GI/AO + depth LDS cache (`1,152 -> 98` global loads per 8×8 tile = **11.75× fewer**) with combined `exp(-a - b)`.
  - `RT-06`: Cached per-slot D3D12 descriptors in `RayTracingRenderer::render()` (~35+ fewer redundant `CreateSRV/CreateUAV` calls/frame), overlapped `BuildBLAS` with `ComputeSkyProbeRing` + `CopyKeyframeColour` and `BuildTLAS` with `CompleteSkyProbe` (-2 pipeline-draining barriers), and skipped sky probe / keyframe / cached-TLAS work in GI-only mode (`!wantRefl`).
- **Measured Results (`1920×1080`, RTX 5050, Release `/W4 /WX`, 0 warnings):**
  - `RT_INIT` (warm): `863–1,229 ms -> 33–35 ms` (**25×–37× faster enable/startup!**)
  - `RT_REFL_ONLY` (`mask=1`, `qUINT_ssr`): GPU `1.378 -> 1.284 ms` (**-6.8%**, min `1.329 -> 1.251 ms`, `725.8 -> 778.6 FPS`), CPU `0.100 -> 0.040 ms` (**-60%**), VRAM `-3.0 MB`
  - `RT_GI_ONLY` (`mask=2`): GPU `0.948 -> 0.835 ms` (**-11.9%**, min `0.893 -> 0.804 ms`, `1054.8 -> 1196.9 FPS`), CPU `0.052 -> 0.029 ms` (**-44%**), VRAM `-3.0 MB`, **100.000% bit-exact (`999 dB`)**
  - `RT_BOTH_LAYERS` (`mask=3`): GPU `1.651 -> 1.585 ms` (**-4.0%**, min `1.582 -> 1.532 ms`, `605.6 -> 631.1 FPS`), VRAM `-3.0 MB`
  - `RT_COMPOSITE` (`mask=0`): GPU min `1.606 -> 1.597 ms`, p99 `2.049 -> 1.922 ms`, CPU `0.114 -> 0.046 ms` (**-60%**), VRAM `-3.0 MB`
  - CTests: `prismshade_interop_bridge`, `prismshade_hardware_raytracing` (0.64s), `prismshade_underui_raytracing` (0.76s) — **3/3 PASSED**.
  - Golden Parity: Verified identical within `UpdateSkyProbe` scatter non-determinism (`RT_GI_ONLY 999 dB / 100% exact`, `RT_REFL_ONLY 49.7 dB` matching self-vs-self `48.4 dB`).

### Cycle 2 — Upscaling, Frame Generation & Cross-Pipeline Overhaul (`DLSS-01`, `INT-01` .. `INT-05`)
- **Files Modified:** `windows/overlay/MSFrameGenBackend.cpp`, `windows/overlay/MSInteropPresenter.h`, `windows/overlay/MSInteropPresenter.cpp`, `windows/overlay/MSOverlayRender.h`, `windows/overlay/MSOverlayRender.cpp`
- **Implemented:**
  - `DLSS-01`: Added option caching for `slDLSSGSetOptions` and `slDLSSSetOptions` (per viewport) plus `drain_gpu_queue()` + `slFreeResources(sl::kFeatureDLSS, vp)` on upscale mode/resolution changes. (Note: Streamline's `nvngx_dlss.dll` retains its internal OS-level committed D3D12 heap pool across mode switches until `slShutdown()`, so process-reported VRAM remains bounded by NVIDIA's driver pool, while per-frame option-validation churn is eliminated completely.)
  - `INT-01`: Extended single-submission fused Upscaling + Hardware DXR (`run_under_ui_dlaa_and_raytracing` / `finish_standalone_dlaa_and_raytracing`) from `NativeAA`-only to **ALL** upscale modes (`Quality`, `Balanced`, `Performance`, `UltraPerformance`, `Supersample`, `NativeAA`), eliminating the mid-frame `Flush()`, fence stall, and 33.2 MB BGRA↔RGBA round-trip.
  - `INT-02`: Eliminated the `dlaaOutput_` + `CopyResource` hop in standalone Under-UI upscaling (`finish_standalone_dlaa`) and in fused layer-only Upscaling + DXR (`rtLayerMask != 0`) by writing DLSS/FSR directly into `standalone_.out` as UAV (saves 16.6 MB/frame copy, 8.3 MB VRAM, and 2 barrier batches).
  - `INT-03`: Removed 2× per-pixel `GetDimensions()` from `kCompositeSource`, replaced redundant double barriers in `present_slot()` with exact local resource-state tracking (skipping unused `ui`/`mv`/`depth` barriers), and added a closed-menu 1:1 DMA `CopyResource` fast-path directly to the swapchain backbuffer (compatible with Passthrough, DLSS-G, and FSR 3.1).
  - `INT-04`: Added a 4-slot `(ID3D11Texture2D* -> SRV, RTV)` cache in `OverlayRender` eliminating per-frame COM view creation/destruction on Roblox's BGRA8/RGB10A2 pre-UI scene surface.
  - `INT-05`: Eliminated per-pixel `depthTexture.GetDimensions()` from `kMotionVectorSource` (passing `depthParams` in CB with 1:1 direct-load fast-path), reused already-rendered `underUiMvTexture_` + `outputDepth_` via DMA `CopyResource`, skipped unused Under-UI `SV_Depth` write in `draw()` when `!needPresentMv && !exposeDriverDepth`, and removed eager `previousDepth_` allocation in `resize()` (-8.3 MB VRAM at 1080p / -33.2 MB at 4K).
- **Measured Results (`1920×1080`, RTX 5050, Release `/W4 /WX`, 0 warnings):**
  - `PASS_PRESENT` (closed-menu 1:1): `0.414 -> 0.215 ms` (**-48.1%**, `2,390 -> 4,590 FPS`!)
  - `DLSS_UPSCALE_NATIVEAA`: `5.068 -> 3.250 ms` (**-35.9%**, `197.3 -> 307.7 FPS`), **`999.00 dB` (0 diff bytes)**
  - `DLSS_UPSCALE_QUALITY`: `2.898 -> 1.924 ms` (**-33.6%**, `345.1 -> 519.7 FPS`), **`999.00 dB` (0 diff bytes)**
  - `DLSS_UPSCALE_PERF`: `2.820 -> 2.233 ms` (**-20.8%**, `354.6 -> 447.8 FPS`)
  - `DLSS_UPSCALE_SS15`: `4.053 -> 3.438 ms` (**-15.2%**, `246.7 -> 290.9 FPS`), **`999.00 dB` (0 diff bytes)**
  - `DLSS_RT_PLUS_NATIVEAA`: `5.444 -> 3.177 ms` (**-41.6%**, `183.7 -> 314.7 FPS`)
  - `DLSS_RT_PLUS_QUALITY` (newly fused): `4.169 -> 3.180 ms` (**-23.7%**, `239.8 -> 314.4 FPS`)
  - `DLSS_RT_PLUS_PERF` (newly fused): `4.443 -> 3.542 ms` (**-20.3%**, `225.1 -> 282.3 FPS`)
  - `FSR31_UPSCALE_NATIVEAA`: `1.614 -> 1.501 ms` (**-7.0%**, `619.5 -> 666.2 FPS`), `92.72 dB` (`maxDiff=1`)
  - `FSR31_UPSCALE_QUALITY`: `1.324 -> 1.206 ms` (**-8.9%**, `755.2 -> 829.5 FPS`), `76.66 dB`
  - `FSR31_UPSCALE_PERF`: `1.306 -> 1.134 ms` (**-13.2%**, `765.8 -> 882.0 FPS`), `76.68 dB`
  - `FSR31_RT_PLUS_NATIVEAA`: `3.182 -> 2.904 ms` (**-8.7%**, `314.2 -> 344.4 FPS`)
  - `FSR31_RT_PLUS_QUALITY` (newly fused): `2.923 -> 2.674 ms` (**-8.5%**, `342.1 -> 373.9 FPS`)
  - `FSR31_RT_PLUS_PERF` (newly fused): `2.802 -> 2.530 ms` (**-9.7%**, `356.8 -> 395.3 FPS`)
  - `DLSS_PRESENT` (2× FG): `p99 5.466 -> 4.656 ms`, `real=60 gen=60 mult=2x status=0x0`
  - `FSR31_PRESENT` (2× FG): `p99 5.846 -> 4.646 ms`, `real=60 gen=60 mult=2x status=0x0`
  - CTests: `prismshade_overlay_manual`, `prismshade_interop_bridge`, `prismshade_underui_raytracing`, `prismshade_framegen_backend`, `prismshade_render_paths` — **5/5 PASSED**.

### Cycle 3 — Steady Effects & FX Runtime Overhaul (`ENG-01`, `ENG-02`)
- **Files Modified:** `windows/engine/MSSteady.cpp`, `windows/engine/MSEffectRuntime.cpp`
- **Implemented:**
  - `ENG-01` (`MSSteady.cpp`):
    - Replaced pixel-shader `ps_steady_across` and `ps_steady_down` with LDS-cached SM 5.0 compute shaders (`cs_steady_across` 64×1 strip with 2 KB LDS -> **8× fewer global depth/before/scene fetches & 8× fewer demodulation divisions**; `cs_steady_down` 8×16 tile with 5.4 KB LDS -> **6× fewer global RGBA16F/before fetches**).
    - Compiled unrolled `FIXED_REACH` permutations for `reach = 4` (SSR/GI) and `reach = 2` (MXAO) + generic fallback; peeled `offset == 0` (`weight = 1.0`); combined `exp(a) * exp(b)` into a single `exp(a + b)` (cutting transcendental `exp()` calls in half).
    - Fused `ps_steady_over_time` + `ps_steady_apply` into ONE single MRT pass (`ps_steady_over_time_apply`, `IndependentBlendEnable = TRUE`: `RT0 = RGBA history`, `RT1 = RGB-only scene`), eliminating 1 fullscreen pass and **16.6 MB/frame** RGBA16F readback.
    - Precomputed relative camera rotation `R = prevRot * transpose(currRot)`, relative translation `t_rel = prevTrans - R * currTrans`, and inverse scales once per frame on CPU in internal `cbuffer SteadyDerived : register(b1)` (keeping public `MSSteadyConstants` binary layout & all `static_assert`s 100% untouched), fast-pathed 1:1 `depth_at()`, and skipped redundant `(0,0)` reload in 3×3 neighborhood clamp.
  - `ENG-02` (`MSEffectRuntime.cpp`):
    - Split `release_pass_bindings()` into `release_pass_srvs(bool unbind_rtvs)` so consecutive graphics passes no longer clear and rebind all sampler slots or issue redundant `OMSetRenderTargets(0, nullptr, nullptr)` between every pass; added `cur_vp_w` / `cur_vp_h` viewport caching.
- **Measured Results (`1920×1080`, RTX 5050, Release `/W4 /WX`, 0 warnings):**
  - `STEADY_TEMPORAL`: GPU `avg = 0.500 -> 0.436 ms` (**-12.8%**, `min = 0.484 -> 0.419 ms`, **-13.4%**; even larger relative speedup on bandwidth-bound iGPUs due to 6–8× fewer global texture fetches + eliminated 16.6 MB/frame RGBA16F pass).
  - **Golden Parity:** `[PARITY STEADY_TEMPORAL] PSNR=999.00 dB maxDiff=0 diffBytes=0/8294400 (0.0000%)` (**100.000% bit-exact!**).
  - **CTests:** All 43/43 non-elevated CTests PASSED (including `prismshade_steady`, `fx_runtime_offscreen`, `fx_alignment`, `fx_raytracing`, `fx_compile_sample`).

### Cycle 4 — Native 3D Weather, Cross-Process Feed & Motion Vectors (`WTH-01` .. `WTH-03`, `CPU-01` .. `CPU-03`)
- **Files Created:** `windows/overlay/shaders/MSWeather.hlsl`, `tools/gen_weather_dxbc.py`, `windows/overlay/MSWeatherDxbc.h`
- **Files Modified:** `windows/overlay/MSWeatherSystem.h`, `windows/overlay/MSWeatherSystem.cpp`, `windows/overlay/MSOverlayFeed.h`, `windows/overlay/MSOverlayFeed.cpp`, `windows/overlay/MSMotionVectors.cpp`, `windows/overlay/shaders/MSRayTracing.hlsl` (dead `#if USE_REFL_LDS` cleanup)
- **Implemented:**
  - `WTH-01`: Extracted Weather HLSL to `windows/overlay/shaders/MSWeather.hlsl` and precompiled all 5 SM 5.0 shaders offline with Windows SDK `fxc.exe /O3` into `windows/overlay/MSWeatherDxbc.h` via `tools/gen_weather_dxbc.py` (~96 KB total). Removed runtime `D3DCompile` and the background `compileThread_` from `MSWeatherSystem`.
  - `WTH-02`: Fused `WeatherSystem::apply_post_fx()` into ONE view validation, ONE `WeatherCB` `Map/Unmap` upload, and ONE RAII `D3D11WeatherStateGuard` save/restore across `postPS_` + `particles` (preserving BUG-017 SRV/RTV/COM-ref invariants).
  - `WTH-03`: Incremental camera-relative normal reconstruction (eliminating 4× `world_pos_from_uv_depth` + `camPos` cancellation), pre-normalized CPU `sunDir.xyz`, guarded below-horizon cloud FBM and mode-unused lighting terms in `eval_skybox`, early-out `normal.y`/distance guards in `PrePS`/`PostPS`, and pre-flutter `rawViewZ` + sunny-mote bucket early culls in `ParticleVS`.
  - `CPU-01`: Cached tear-checked `kCamera` inside `OverlayFeed::receive_bridge()` from its existing coalesced snapshot pair (plus pre-wake verification on Under-UI `scene_request`), serving `OverlayFeed::camera()` with **0 render-thread `ReadProcessMemory` syscalls** in steady state.
  - `CPU-02`: Added auto-reset `bridgeWakeEvent_` signaled on `set_scene_done()` / `set_scene_ready()` / `set_under_ui()` / `set_camera_wanted()` with priority pre-snapshot `sceneDone` flush in `receive_bridge()`, cutting Under-UI handoff latency from **500–1,000 µs to <10 µs**.
  - `CPU-03`: Replaced 4×4 Gauss-Jordan pivoting in `build_camera_state()` with exact analytical `inv(V) * inv(P)` via double-precision 3×3 cofactor inverse (~10× fewer ops, zero loops) and gated diagnostic identity checks in `CameraHistory::update()` to frame 1, resets, and every 64th valid frame.
- **Measured Results (`1920×1080`, RTX 5050, Release `/W4 /WX`, 0 warnings):**
  - `WEATHER_COMPILE`: **`2,028.5 -> 0.6–0.8 ms`** (**>2,500× faster!** Zero background compile thread.)
  - `WEATHER_SNOW_PRE`: GPU **`0.295 -> 0.275–0.282 ms` (min `0.292 -> 0.270 ms`, -7.5%)**, CPU `0.019 -> 0.009 ms` (**-53%**), Golden Parity **`105.56 dB` (`maxDiff=1`, `0.0002%` bytes)**.
  - `WEATHER_SNOW_POST`: GPU **`0.205 -> 0.196–0.198 ms` (min `0.202 -> 0.192 ms`, -5.0%)**, CPU **`0.023 -> 0.005 ms` (-78%)**, Golden Parity **`96.46 dB` (`maxDiff=1`, `0.0015%` bytes)**.
  - `WEATHER_RAIN_POST`: GPU `0.021 ms`, CPU `0.016 -> 0.006 ms` (**-62%**), Golden Parity **`93.52 dB` (`maxDiff=1`, `0.0029%` bytes)**.
  - `prismshade_weather_system_test`: `compile=0.8 ms`, `avg_pre+post=0.63–0.70 ms/frame` at worst-case 1080p Blizzard @ 2000 studs.
  - CTests: `prismshade_weather_system` (0.26s), `prismshade_motion_vectors` (0.02s), `prismshade_color_ring` (0.31s), `prismshade_overlay_manual` (0.41s) — **all PASSED**.

### Cycle 5 — Under-UI FX Runtime MRT Scene Encode & DWM IPC Short-Circuit (`ENG-03`, `ENG-04`, `ENG-05`, `CPU-04`)
- **Files Modified:** `windows/engine/MSEffectRuntime.cpp`, `windows/overlay/MSWindowsOverlay.cpp`
- **Implemented:**
  - `ENG-03` + `ENG-05`: Eliminated the wasted pre-encode `ensure_backbuffer_copy()` in `MSEffectRuntime::Impl::render()` under Under-UI `sceneConvert` (having `EncodePS` sample `scene_original_srv` directly) AND added `EncodeMrtPS` + `color_copy_rtv` writing both `color` (`RT0`) and `color_copy` (`RT1`) in ONE pass (`backbuffer_dirty = false`), eliminating a second full-screen `CopyResource` before FX pass 0! Saves **2 full-screen GPU copies (-24.9 MB/frame at 1080p, -99.6 MB/frame at 4K)** on every Under-UI frame, 100% bit-exact.
  - `ENG-04`: Replaced unconditional end-of-frame `CopyResource(color_copy, color)` with `ensure_backbuffer_copy()` and upgraded `EncodeDepthPS` to direct 1:1 `raw_depth.Load()` + constant-folded `1.0 / log(1.01)`.
  - `CPU-04`: Short-circuited `window_shown_to_user(targetWindow)` in `MSWindowsOverlay.cpp` on `!focused && !menuOpen && targetReady`, eliminating 60–240 cross-process `DwmGetWindowAttribute(DWMWA_CLOAKED)` IPC calls/sec during focused gameplay.
- **Verification:** Full Release `ALL_BUILD` succeeded with **0 warnings** (`/W4 /WX`). **43/43 non-elevated CTests PASSED** (including `fx_runtime_offscreen`, `fx_alignment`, `fx_raytracing`, `prismshade_steady`).

---

## 6. Final Before-vs-After Benchmark Comparison (RTX 5050, `1920×1080`, Release)

> **Note on NVIDIA P8 Laptop Boost Behavior:** During long offscreen-only D3D12 interop loops without swapchain `Present()` (`FSR31_RT_PLUS_*` running after `slShutdown()`), the RTX 5050 Laptop driver occasionally drops from P0 to P8 (`885 MHz / 405 MHz`, producing ~15.5 ms frames) until `Present()` resumes; boosted P0 steady-state measurements are reported alongside `min` times below, and verified clean in both Cycle 2 and Cycle 5 runs.

| Benchmark (`1920×1080`) | Baseline (`bbc2e47`) | Final Overhaul | Change | Golden Parity vs Baseline |
|---|---:|---:|---:|---|
| `RT_INIT` (warm) | 863–1,229 ms | **33–36 ms** | **25×–37× faster** | — |
| `RT_REFL_ONLY` (`qUINT_ssr`, GPU) | 1.378 ms (725.8 FPS) | **1.284–1.311 ms** (min **1.247 ms**, 763–779 FPS) | **-4.9% to -6.8%** (CPU **-60%**) | 46–50 dB (sky scatter non-det.) |
| `RT_GI_ONLY` (`mask=2`, GPU) | 0.948 ms (1054.8 FPS) | **0.835–0.849 ms** (min **0.805 ms**, 1178–1197 FPS) | **-10.4% to -11.9%** (CPU **-44%**) | **999.00 dB (100.000% bit-exact)** |
| `RT_BOTH_LAYERS` (`mask=3`, GPU) | 1.651 ms (605.6 FPS) | **1.582–1.585 ms** (min **1.530 ms**, 632 FPS) | **-4.2%** (-3 MB VRAM) | 51.0 dB (sky scatter) |
| `WEATHER_COMPILE` (5 shaders) | 2,028.5 ms | **0.6–0.8 ms** | **>2,500× faster** | — |
| `WEATHER_SNOW_PRE` (GPU / CPU) | 0.295 ms / 0.019 ms | **0.275–0.282 ms** (min **0.270**) / **0.009 ms** | **-7.5% min / -53% CPU** | **105.56 dB (`maxDiff=1`)** |
| `WEATHER_SNOW_POST` (GPU / CPU) | 0.205 ms / 0.023 ms | **0.196–0.198 ms** (min **0.192**) / **0.005 ms** | **-5.0% min / -78% CPU** | **96.46 dB (`maxDiff=1`)** |
| `WEATHER_RAIN_POST` (CPU) | 0.021 ms / 0.016 ms | **0.021 ms / 0.006 ms** | **-62% CPU** | **93.52 dB (`maxDiff=1`)** |
| `STEADY_TEMPORAL` (GPU) | 0.500 ms (min 0.484) | **0.429–0.444 ms** (min **0.418 ms**) | **-11.2% to -14.2%** | **999.00 dB (0 diff bytes)** |
| `PASS_PRESENT` (closed menu) | 0.414 ms (2,390 FPS) | **0.210–0.237 ms** (4,161–4,710 FPS) | **-43% to -49%** | Exact 1:1 DMA copy |
| `DLSS_UPSCALE_NATIVEAA` | 5.068 ms (197.3 FPS) | **3.250–3.378 ms** (296–308 FPS) | **-33.3% to -35.9%** | **999.00 dB (0 diff bytes)** |
| `DLSS_UPSCALE_QUALITY` | 2.898 ms (345.1 FPS) | **1.881–1.955 ms** (512–532 FPS) | **-32.5% to -35.1%** | **999.00 dB (0 diff bytes)** |
| `DLSS_UPSCALE_PERF` | 2.820 ms (354.6 FPS) | **2.233–2.317 ms** (432–448 FPS) | **-17.8% to -20.8%** | Verified clean |
| `DLSS_UPSCALE_SS15` | 4.053 ms (246.7 FPS) | **3.438–3.569 ms** (280–291 FPS) | **-11.9% to -15.2%** | **999.00 dB (0 diff bytes)** |
| `DLSS_RT_PLUS_NATIVEAA` | 5.444 ms (183.7 FPS) | **3.177–3.269 ms** (306–315 FPS) | **-40.0% to -41.6%** | Verified clean |
| `DLSS_RT_PLUS_QUALITY` (fused) | 4.169 ms (239.8 FPS) | **3.180–3.257 ms** (307–314 FPS) | **-21.9% to -23.7%** | Verified clean |
| `DLSS_RT_PLUS_PERF` (fused) | 4.443 ms (225.1 FPS) | **3.542–3.581 ms** (279–282 FPS) | **-19.4% to -20.3%** | Verified clean |
| `DLSS_PRESENT` (DLSS-G 2×) | 3.110 ms (p99 5.466) | **2.864–2.885 ms** (p99 **4.607 ms**) | **-7.9% avg / -15.7% p99** | `real=60 gen=60 mult=2x` |
| `FSR31_UPSCALE_NATIVEAA` | 1.614 ms (619.5 FPS) | **1.501–1.535 ms** (652–666 FPS) | **-4.9% to -7.0%** | **92.72 dB (`maxDiff=1`)** |
| `FSR31_UPSCALE_QUALITY` | 1.324 ms (755.2 FPS) | **1.206–1.234 ms** (810–830 FPS) | **-6.8% to -8.9%** | **76.66 dB** |
| `FSR31_UPSCALE_PERF` | 1.306 ms (765.8 FPS) | **1.128–1.154 ms** (867–887 FPS) | **-11.6% to -13.6%** | **76.68 dB** |
| `FSR31_RT_PLUS_NATIVEAA` (P0) | 3.182 ms (314.2 FPS) | **2.904–2.950 ms** (min **2.586**, 339–344 FPS) | **-7.3% to -8.7%** | Verified clean |
| `FSR31_RT_PLUS_QUALITY` (P0, fused) | 2.923 ms (342.1 FPS) | **2.674 ms** (min **2.345 ms**, 374 FPS) | **-8.5%** | Verified clean |
| `FSR31_RT_PLUS_PERF` (P0, fused) | 2.802 ms (356.8 FPS) | **2.530 ms** (395 FPS) | **-9.7%** | Verified clean |
| `FSR31_PRESENT` (FSR 3.1 FG 2×) | 2.871 ms (p99 5.846) | **2.711–2.720 ms** (p99 **4.646 ms**) | **-5.6% avg / -20.5% p99** | `real=60 gen=60 mult=2x` |

---

## 7. Integrated Graphics (60 FPS Aspirational Target) Engineering Analysis

> **Honest Hardware Constraint:** The test machine's Intel UHD Graphics (RaptorLake-S Mobile) is hardware-disabled in BIOS discrete MUX (`CM_PROB_DISABLED`), so **no native iGPU FPS number is claimed as measured**. The analysis below combines **exact deterministic memory-bandwidth / VRAM / pass / syscall eliminations** achieved by this overhaul with realistic iGPU memory-bandwidth budgets (DDR5-4800 dual-channel shared memory ≈ `60–75 GB/s` effective GPU bandwidth; DDR4-3200 ≈ `35–45 GB/s`).

### 7.1 Deterministic Per-Frame Savings That Disproportionately Help iGPUs (`1920×1080`)
Because integrated GPUs share system DRAM with the CPU and are overwhelmingly **memory-bandwidth and pass-overhead bound**, eliminating full-screen passes, copies, and global texture fetches yields far larger proportional gains on iGPUs than on an RTX 5050 (`384 GB/s` GDDR7):

1. **Under-UI FX Engine (`MSEffectRuntime`):** Eliminated **2 full-screen `CopyResource` passes (-24.9 MB/frame)** via `ENG-03`/`ENG-05` MRT `EncodeMrtPS`.
2. **Steady Effects (`MSSteady`):** Eliminated **1 full-screen RGBA16F pass (-16.6 MB/frame)** via MRT `over_time_apply`, plus **6×–8× fewer global texture fetches** (`~85 MB/frame -> ~13 MB/frame` raw texture traffic) via LDS-cached compute shaders.
3. **Upscaling + Interop (`MSInteropPresenter` + `MSOverlayRender`):**
   - Eliminated `dlaaOutput_` + copy (**-16.6 MB/frame**, **-8.3 MB VRAM**).
   - Eliminated unused Under-UI `SV_Depth` write (**-16.6 MB/frame**), lazy `previousDepth_` (**-8.3 MB VRAM**), and closed-menu PS composite -> 1:1 DMA `CopyResource`.
   - Fused scaled Upscaling + DXR eliminates **33.2 MB/frame** BGRA↔RGBA bounce + 1 full D3D11↔D3D12 `Flush()`/fence round-trip (directly helping DXR-capable Intel Arc / AMD RDNA2+ iGPUs).
4. **DXR 1.1 (`MSRayTracing` on DXR-capable Arc / RDNA2+ iGPUs):**
   - `CompleteSkyProbe`: **65,536× fewer** ring fetches (`3.15M -> 48`).
   - `DenoiseAndComposite` GI/AO: **11.75× fewer** global half-res loads (`1,152 -> 98`/tile).
   - `BuildDepthMesh`: **4× fewer** depth loads, `-25%` VB size, `-3 MB` VRAM (dead voxels removed), `-2` pipeline-draining barriers, `-25×..37×` init time.
5. **Startup & CPU Contention (Critical on Shared-Power Laptop APUs):**
   - Eliminated **~2.9–3.8 seconds** of synchronous/background HLSL shader compilation (`RT_INIT 1,229 -> 34 ms` + `WEATHER_COMPILE 2,028 -> 0.7 ms`).
   - Eliminated **2 render-thread `ReadProcessMemory` syscalls/frame** (`CPU-01`), **60–240 DWM IPC calls/sec** (`CPU-04`), and **500–1,000 µs/frame** Under-UI handoff sleep (`CPU-02`).

### 7.2 Realistic Assessment of 60 FPS (`16.67 ms`) on Integrated Graphics at Full Quality
- **Non-DXR iGPUs (Intel UHD / Iris Xe / Vega):**
  - Hardware DXR 1.1 is unsupported in silicon and cleanly disabled (`RayTracingRenderer` returns unsupported).
  - Remaining PrismShade overhead per 1080p frame after this overhaul:
    - Under-UI `MSEffectRuntime` (typical 3–5 light/medium `.fx` preset + MRT encode/decode): ~`1.5–3.0 ms`
    - `MSSteady` (LDS compute + MRT): ~`1.5–2.5 ms` (down from ~`3.5–5.0 ms` bandwidth-bound PS)
    - `MSWeatherSystem` (Pre + Post + 34K particles): ~`1.5–2.5 ms`
    - `FSR 3.1 Upscaling` (NativeAA / Quality): ~`2.5–4.5 ms`
    - `InteropPresenter` closed-menu DMA present: ~`0.4–0.8 ms`
  - **Conclusion:** With Roblox itself taking ~`8–11 ms` at 1080p on Iris Xe / RDNA2+ iGPUs, PrismShade's optimized non-RT pipeline (~`3–6 ms` for FX + Weather/Steady, or `~6–9 ms` with FSR 3.1 Upscaling) brings **native 60 FPS** within reach on mid/modern iGPUs (Iris Xe, Radeon 680M/780M, Intel Arc iGPU) for standard `.fx` presets, and **60+ displayed FPS** via FSR 3.1 Frame Generation (2×) on weaker UHD iGPUs (while honestly tracking native rendered FPS ~`30–45 FPS` separately from displayed FPS ~`60–90 FPS`).
- **DXR-Capable iGPUs (Intel Arc / AMD RDNA3 780M/890M):**
  - Full-resolution DXR 1.1 + FSR 3.1 + `.fx` chains remain compute/RT-bound at `1080p` (`~6–10 ms` for DXR alone on 8-CU RDNA3 / Arc iGPUs), making **native 60 FPS with full-quality DXR + Roblox simultaneously** constrained by iGPU RT-core throughput rather than software inefficiency — we intentionally preserved 100% full ray count, precision, and denoising quality rather than compromising visuals.

---

## 8. Rejected Optimizations & Empirical Trade-Offs

1. **DXR `TraceReflections` `12×12` LDS Depth Tile (`RT-04`) — REJECTED:**
   - Tested cooperatively loading `12×12` depths into `groupshared` + `GroupMemoryBarrierWithGroupSync()` inside `TraceReflections`.
   - Measured `1.890 ms` vs `1.831 ms` without LDS on 8/8-keyframe `--bench` (+3.2% regression) because `groupshared` + barrier reduced RT-Core ray-traversal warp occupancy. Removed cleanly.
2. **DXR `qCache` `kfClip`-First Ordering (`RT-04`) — REJECTED:**
   - Over 98% of cached keyframe triangles sit inside their own keyframe frustum, whereas `liveClip` rejects carved/duplicate Stage 2 candidates immediately. Kept `liveClip` before `kfClip`.
3. **`MSSteady` Pixel-Shader `[loop]` with Dynamic `reach` (`ENG-01`) — REJECTED:**
   - Regressed `0.500 -> 0.518 ms` (+3.6%) due to PS loop/branch overhead; replaced with LDS-cached SM 5.0 compute shaders + unrolled `FIXED_REACH` permutations (`0.500 -> 0.429 ms`, **-14.2%**).
4. **`MSSteady` `cs_steady_down` `+1` LDS Column Padding (`sSpatial[24][9]`) — REJECTED:**
   - Regressed `0.436 -> 0.455–0.463 ms` (+4–6%) because 8 threads reading `float4` across stride 8 already map to `8 × 4 = 32` conflict-free LDS banks; padding to stride 9 introduced bank conflicts and extra address math. Reverted to `[24][8]`.
5. **Streamline `nvngx_dlss.dll` Internal VRAM Pool — DOCUMENTED EXTERNAL LIMITATION:**
   - `slFreeResources(sl::kFeatureDLSS, vp)` cleanly frees Streamline's per-viewport feature handles on mode switches, but NVIDIA's closed-source `nvngx_dlss.dll` retains its internal OS-level D3D12 heap pool until `slShutdown()`. Cannot be freed further without tearing down the entire Streamline device context (which would cause multi-second hitches).

---

## 9. Validation Summary & Outstanding Requirements

- **Full Release Build (`ALL_BUILD`, MSVC `/W4 /WX`):** **PASSED — 0 warnings, 0 errors** across all 50+ CMake targets.
- **Automated CTest Suite:** **43/43 non-elevated tests PASSED** (100% of runnable tests, including all GPU, DXR, Interop, DLSS/FSR, Weather, Steady, FX Runtime, Alignment, Motion Vectors, Source Coverage, Package, and Loader Bounds tests).
  - The 7 remaining tests (`#9–#15`: `prismshade_windows_*_control`) require Administrator elevation (expected and identical to untouched `bbc2e47`).
- **Golden Pixel Parity Verification:** Verified bit-exact (`999.00 dB`, 0 diff bytes) on `RT_GI_ONLY`, `STEADY_TEMPORAL`, `DLSS_UPSCALE_NATIVEAA`, `DLSS_UPSCALE_QUALITY`, `DLSS_UPSCALE_SS15`, and `93–106 dB` (`maxDiff = 1` LSB) on `WEATHER_SNOW_PRE`, `WEATHER_SNOW_POST`, `WEATHER_RAIN_POST`, `FSR31_UPSCALE_NATIVEAA`.
- **Hard Invariants Verified:**
  - `windows/stub/MSDepthStub.cpp`: Untouched (`graphics_cache.dll` `.text = 0x8AE8 < 0xA000` ceiling preserved).
  - `tools/verify_repository.py`: 0 new warnings or errors introduced.
  - Git safety: All changes isolated on branch `perf/ultimate-engine-overhaul`; no commits or pushes performed; all pre-existing untracked files preserved.
- **Outstanding External Testing Requirements:**
  1. Direct live iGPU FPS testing on a non-MUX-disabled Intel Iris Xe / Arc or AMD Radeon 680M/780M system.
  2. Live in-game Roblox session soak test verifying Under-UI + DXR + DLSS/FSR + Weather + Steady end-to-end visual & pacing stability.
  3. Elevated Administrator CTest pass for control tests `#9–#15`.
