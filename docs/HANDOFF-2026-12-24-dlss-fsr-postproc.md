# PrismShade Windows — Engineering Handoff (2026-12-24)

**Repository:** `C:\Users\Kai\windows prismshade new engine`  
**Branch:** `main` (HEAD at `68ce417`, all work below is currently in the working tree, built & verified in `out/windows-x64-spoof`, not yet committed)  
**Test Hardware:** Windows 11 Build 26300, NVIDIA GeForce RTX 5050 Laptop GPU, 1920×1080 @ 165 Hz  
**Hard Invariant — DO NOT REGRESS:** `windows/stub/MSDepthStub.cpp` was **NOT modified**. All Under-UI contract rules from commit `466455d` (`docs/UNDER-UI-FX-DEV-NOTES.md`) remain intact and verified by `prismshade_stub_self`.

---

## 1. Executive Summary of Everything Implemented Since `68ce417`

1. **NVIDIA DLSS 4 Transformer (`sl.dlss.dll`) + AMD FSR 3.1 (`amd_fidelityfx_upscaler_dx12.dll`) Super Resolution, Native AA, and 1.5× Supersampling:**
   - Full mode selector (`Off`, `DLAA / FSR Native AA (100%)`, `Quality (67%)`, `Balanced (58%)`, `Performance (50%)`, `Ultra Performance (33%)`, `Supersampling (1.5x)`).
   - **Always runs Under-UI** on Roblox's pre-UI 3D scene (`sceneColourTexture`) + 0-lag resampled depth **before** `renderSceneFn` and **before** Roblox draws its HUD, so Roblox UI text is never blurred or smeared by temporal reprojection. Falls back to Over-UI presenter pass automatically when Over-UI mode is active.
   - Automatically swaps the UI label and backend between **NVIDIA DLSS** (Preset K / M / L Transformer) and **AMD FSR 3.1** (cross-GPU: AMD, Intel, NVIDIA) depending on which backend is active.
2. **AFK Stuttering Fix:**
   - Diagnosed from `overlay-*.log`: after ~15s idle, `PRESENT ms` spiked from `0.69ms` → `25–37ms` (`180fps` → `~105fps`), snapping back to `0.90ms` on mouse move.
   - Fixed via **NVIDIA Reflex `eLowLatencyWithBoost`** (prevents laptop GPU P-state downclocking while idle) + opting `eurotrucks2.exe` out of **Windows 11 EcoQoS background power & timer throttling** (`PROCESS_POWER_THROTTLING_EXECUTION_SPEED | PROCESS_POWER_THROTTLING_IGNORE_TIMER_RESOLUTION`) + `SetThreadExecutionState(ES_CONTINUOUS | ES_DISPLAY_REQUIRED)`.
3. **Distribution & Multi-PC Auto-Detection Fix (RTX 5070 Ti / other PCs):**
   - Root cause of DLSS/FSR failing on other PCs: signed NVIDIA Streamline & AMD FidelityFX DLLs were only staged locally in `%LOCALAPPDATA%\PrismShade\prismshade-framegen\` and never bundled into `PrismShade.exe`.
   - Fixed `tools/build-spoofed.ps1` to copy all signed `*.dll` from `%LOCALAPPDATA%\PrismShade\prismshade-framegen\` into `<kit>\prismshade-framegen\` **after** PE scrubbing/obfuscation/guard (preserving vendor Authenticode signatures 100% intact).
   - Fixed `launcher/src-tauri/src/control.rs` to only use `%LOCALAPPDATA%\PrismShade\prismshade-framegen\` if it actually contains `sl.interposer.dll` or `amd_fidelityfx_loader_dx12.dll`, otherwise falling back to `<kit>\prismshade-framegen\`.
4. **Settings Persistence Across Reboots & Updates:**
   - Fixed `same_prefs()` in `windows/addon/MSMenuPrefs.cpp` which previously omitted `framegen_enabled`, `framegen_multiplier`, `framegen_under_ui`, and `upscale_mode` (preventing `save_prefs_if_changed()` from writing them to `PrismShade.ini`).
   - Updated `launcher/src-tauri/src/payload.rs` to back up and restore `kit\PrismShade.ini` across kit re-extractions / updates.
5. **Offline Post-Processor (`prismshade-render.exe`), Captures UI, and Live Recorder Overhaul:**
   - Wired headless D3D11 + `prismfx` (`MSEffectRuntime`) in `windows/render/MSRendererMain.cpp` so offline **Render** actually compiles and applies `.ini` presets + `depth.bin` sidecars (auto-including `%LOCALAPPDATA%\PrismShade\user-effects\{Shaders,Textures}` and `%LOCALAPPDATA%\PrismShade\presets\`, failing loudly if 0 techniques compile).
   - Added built-in 4-level D3D11 compute pyramidal optical-flow + bidirectional occlusion-aware warp (`windows/render/MSOfflineInterp.{h,cpp}`) for offline **2x / 3x / 4x** frame interpolation (`--interp 1..4`) exposed in `Captures.tsx`.
   - Overhauled `MSRecorder.{h,cpp}` + `MSOverlayRender.{h,cpp}` + `MSWindowsOverlay.cpp`:
     - Removed 2–5 frame delayed WGC self-capture (`recordWindow`); Under-UI recording captures raw pre-UI `sceneColourTexture` + 0-lag resampled `engineDepth` directly before `renderSceneFn`.
     - Switched to NVENC hardware H.264 (`MF_READWRITE_ENABLE_HARDWARE_TRANSFORMS`), true CBR (`35–150 Mbps`), High Profile, **B-frames disabled** (`CODECAPI_AVEncMPVDefaultBPictureCount = 0`, eliminating 1–2 frame `ctts` shift).
     - Upgraded depth recording to **full 1:1 resolution** on a dedicated **4-slot background encoding thread** (drops on live capture if full; applies backpressure on offline render).
     - **Real-time timestamping fix:** Live capture timestamps each frame from wall-clock elapsed time snapped to the target FPS grid (written identically into both `color.mp4` and `depth.bin`), and `MSRendererMain.cpp` preserves `relVideoPts` (and interpolates intermediate PTS for 2x–4x) so rendered clips play back at **exact 1.0x real-time** even if live frames were dropped.
     - **Auto-pause Frame Generation during recording:** `liveFrameGenEnabled && !recorder.active()` in `MSWindowsOverlay.cpp`.
6. **In-Game Widget Polish:**
   - `windows/addon/MSWidgets.cpp`: Double-clicking any shader slider/drag numeric value opens an inline `ImGui::InputScalar` to type an exact number directly.

---

## 2. Detailed File-by-File Inventory

### A. D3D12 Interop Bridge, DLSS 4, FSR 3.1, and Under-UI Upscaling

| File | Key Changes |
|---|---|
| `windows/overlay/MSFrameGenBackend.h` | Added `UpscaleMode` enum (`Off=0`, `NativeAA=1`, `Quality=2`, `Balanced=3`, `Performance=4`, `UltraPerformance=5`, `Supersample=6`) and `compute_upscale_dimensions()`. Extended `FrameGenFrameInput` with `renderWidth`, `renderHeight`, `outputWidth`, `outputHeight`, `dlaaEnabled`, `upscaleMode`. Extended `FrameGenTelemetry` with `dlaaSupported`, `dlaaActiveThisFrame`. Added `dlaa_supported()`, `evaluate_dlaa()`, and `evaluate_dlaa_standalone()` virtual methods to `IFrameGenBackend`. |
| `windows/overlay/MSFrameGenBackend.cpp` | **Streamline (`DlssGBackend`):** Includes `<sl_dlss.h>`, resolves `slEvaluateFeature` + optional `slDLSSSetOptions`/`slDLSSGetState` (non-fatal if `sl.dlss.dll` missing). Loads `sl::kFeatureDLSS` alongside `DLSS_G`/`Reflex`/`PCL`. Switched Reflex to **`sl::ReflexMode::eLowLatencyWithBoost`** (AFK stutter fix). Maintains separate `sl::ViewportHandle dlaaViewport_{1}` for standalone Under-UI evaluation so it never collides with `viewport_{0}` used by DLSS-G. Maps `UpscaleMode` → `sl::DLSSMode` (`eDLAA` Preset K, `eMaxQuality` Preset K, `eBalanced` Preset K, `eMaxPerformance` Preset M, `eUltraPerformance` Preset L, `Supersample` = `eMaxQuality` at 1.5× output). Restores DLSS-G `eValidUntilPresent` tags after inline `evaluate_dlaa()`. **FidelityFX (`Fsr31Backend`):** Includes `<ffx_upscale.h>`, detects `amd_fidelityfx_upscaler_dx12.dll`, lazily creates/recreates `upscaleContext_` sized for `outputW × outputH`, dispatches `ffxDispatchDescUpscale` for all `UpscaleMode`s in both `evaluate_dlaa()` and `evaluate_dlaa_standalone()`. *(Note: AMD's signed `amd_fidelityfx_framegeneration_dx12.dll` hardcodes `desc.numGeneratedFrames = 1` in `FrameInterpolationSwapchainDX12.cpp:1929`, so FSR FG stays capped at 2x.)* |
| `windows/overlay/MSInteropPresenter.h` | Added `upscaleMode`, `renderWidth`, `renderHeight`, `dlaaEnabled` to `PresentParams`. Added `dlaa_supported()`, `StandaloneDlaaView`, `begin_standalone_dlaa()`, `finish_standalone_dlaa()`. Added `dlaaOutput_`, lazy `ssOutput_` (1.5× UAV target), `standaloneRtvHeap_`, and `StandaloneDlaaSlot` (`colour`, `mv`, `depth`, `out` shared D3D11↔D3D12 textures + shared `d11Done`/`d12Done` fences). |
| `windows/overlay/MSInteropPresenter.cpp` | Grew `srvHeap_` to `kSlots * 12` (`0..kSlots-1`: `slot.colour`; `kSlots..2*kSlots-1`: `dlaaOutput_`; `2*kSlots..3*kSlots-1`: `ssOutput_`). Added static linear sampler `s0` to root signature and updated `kCompositeSource` to support both automatic linear downsampling when `scene` size != `ui` size and pure scene-only downsample when `flags.x < -0.5f`. Implemented `ensure_ss_output()`, `ensure_standalone_dlaa_slot()`, `begin_standalone_dlaa()`, `finish_standalone_dlaa()`. **Critical D3D12 interop rule:** `standalone_.out` uses `D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | ALLOW_SIMULTANEOUS_ACCESS` (NOT `ALLOW_UNORDERED_ACCESS`, which fails shared-handle creation on D3D11/D3D12 interop); DLSS/FSR writes to private `dlaaOutput_` or `ssOutput_` UAV, then GPU-copies (`CopyResource` for 1:1) or linear-downsamples (`pipeline_` with `flags.x = -1.0f` for 1.5× Supersampling) into `standalone_.out` before signaling `d12Done`. |
| `windows/overlay/MSOverlayRender.h` / `.cpp` | Updated `kMotionVectorSource` to scale `depthTexture.Load()` coordinates via `depthTexture.GetDimensions(dw, dh)` so MV generation works at any reduced `renderW × renderH` sub-rect. Implemented `run_under_ui_dlaa(ID3D11Texture2D *sceneColour, std::uint64_t frame)`: downsamples `sceneColour` to `renderW × renderH` (or 1:1 copy for NativeAA/Supersample), runs 0-lag MV pass using `outputDepthSrv_` + dedicated `underUiCameraHistory_`, calls `presenter_->finish_standalone_dlaa()`, and copies the upscaled/antialiased `width_ × height_` result back into `sceneColour`. In `present_interop()`, skips post-UI upscaling when `underUi && underUiDlaaActive_`. |
| `windows/overlay/MSWindowsOverlay.cpp` | In `wWinMain`: disables Windows 11 EcoQoS background throttling via `SetProcessInformation(ProcessPowerThrottling)` + `SetThreadExecutionState(ES_CONTINUOUS | ES_DISPLAY_REQUIRED)`. Unpacks `liveUpscaleMode` from `OverlayFrameGenConfig` bits `16..19` (with bit 2 fallback). Calls `renderer->run_under_ui_dlaa(sceneColourTexture.Get(), request.frame)` right before `renderSceneFn` in Under-UI service block whenever `liveUpscaleMode != UpscaleMode::Off`. Auto-pauses live Frame Generation whenever `recorder.active()` is true. Publishes `framegen_dlaa_supported` / `framegen_dlaa_active` into `OverlayFrameCounters` and logs `dlaa=%u/%u` on the 1 Hz `FG` line. |
| `windows/platform/MSWindowsHost.h.in` | Documented `OverlayFrameGenConfig` bit layout (`bit 0`: FG enabled, `bit 1`: allow Under-UI, `bit 2`: legacy AA flag, `bits 8..15`: `numFramesToGenerate`, `bits 16..19`: `UpscaleMode 0..6`). Added `framegen_dlaa_supported` and `framegen_dlaa_active` to `OverlayFrameCounters`. |
| `windows/CMakeLists.txt` | Added `third_party/fidelityfx/upscalers/include` to `prismshade_overlay_render` include dirs; wired `prismfx`, `d3d11`, `d3dcompiler`, and `MSOfflineInterp.{h,cpp}` into `prismshade-render`. |
| `third_party/fidelityfx/upscalers/include/ffx_upscale.h` | Added MIT-licensed AMD FidelityFX SDK 2.4.0 upscaler header. |

### B. In-Game Menu & Persistence

| File | Key Changes |
|---|---|
| `windows/addon/MSMenuPrefs.h` / `.cpp` | Replaced `dlaa_enabled` with `int upscale_mode = 0;` (migrates legacy `dlaa_enabled=1` → `upscale_mode=1`). Fixed `same_prefs()` to compare `framegen_enabled`, `framegen_multiplier`, `framegen_under_ui`, and `upscale_mode` so changes actually persist to `PrismShade.ini`. |
| `windows/addon/MSMenu.cpp` | Packs `upscale_mode` into bits `16..19` (+ bit 2) of `OverlayFrameGenConfig`. Replaced single toggle in `frame_gen_card()` with dynamic 7-mode dropdown labeled **NVIDIA DLSS** (when `backend == 1`) or **AMD FSR 3.1** (when `backend == 2`). |
| `windows/addon/MSWidgets.cpp` | Added double-click-to-type numeric editing via `ImGui::InputScalar` on shader slider/drag controls. |
| `launcher/src-tauri/src/payload.rs` | Preserves `kit\PrismShade.ini` across kit wipe & re-extraction (restored right after `kit_matches_payload` passes). |

### C. Packaging, Launcher & Offline Post-Processor

| File | Key Changes |
|---|---|
| `tools/build-spoofed.ps1` | Copies signed `*.dll` from `%LOCALAPPDATA%\PrismShade\prismshade-framegen\` into `$staging\prismshade-framegen\` **after** `pe_scrub`, `pe_obfuscate`, signing, and `pe_guard` so NVIDIA/AMD Authenticode signatures remain intact and travel inside `PrismShade.exe`. |
| `launcher/src-tauri/src/control.rs` | Only sets `PRISMSHADE_FRAMEGEN_DIR` to `%LOCALAPPDATA%\PrismShade\prismshade-framegen\` if `sl.interposer.dll` or `amd_fidelityfx_loader_dx12.dll` is present there; otherwise uses `kit_dir.join("prismshade-framegen")`. |
| `windows/overlay/MSRecorder.h` / `.cpp` | NVENC hardware H.264 (`MF_READWRITE_ENABLE_HARDWARE_TRANSFORMS`), CBR `35–150 Mbps`, High Profile, B-frames disabled (`CODECAPI_AVEncMPVDefaultBPictureCount = 0`), full 1:1 depth resolution, 4-slot background worker thread (`dropIfFull=true` for live capture, backpressure for offline render), real wall-clock PTS snapped to FPS grid (`firstFrameMicroseconds_`, `lastPtsTick_`). |
| `windows/render/MSRendererMain.cpp` | Headless D3D11 + `prismfx` (`MSEffectRuntime`) shader execution with `%LOCALAPPDATA%\PrismShade\user-effects` + `presets` search paths, edge-aware bilinear `expand_depth`, timestamp-aligned `DepthTimeline`, preserves real-time `relVideoPts` (and interpolates intermediate PTS for `--interp 2..4`), fails loudly if 0 techniques load. |
| `windows/render/MSOfflineInterp.h` / `.cpp` | 4-level D3D11 compute shader pyramidal optical-flow + bidirectional occlusion-aware frame interpolator (`--interp 1..4`). |
| `launcher/src-tauri/src/captures.rs`, `lib.rs`, `launcher/src/api.ts`, `devPreview.ts`, `Captures.tsx` | Strips `\\?\` prefix, exposes `renderedPath`, green **Rendered** badge, **Open rendered** button, completion banner, and **Frame gen** (`Off (1x)` / `2x` / `3x` / `4x`) selector. |

---

## 3. Staged Proprietary Runtime DLLs (NEVER Commit to Git)

Location: `C:\Users\Kai\AppData\Local\PrismShade\prismshade-framegen\` (10 signed DLLs, ~100 MB total):
- **NVIDIA Streamline v2.14.16 + DLSS 4:** `sl.interposer.dll`, `sl.common.dll`, `sl.dlss.dll`, `sl.dlss_g.dll`, `sl.reflex.dll`, `sl.pcl.dll`, `nvngx_dlss.dll` (58.9 MB), `nvngx_dlssg.dll` (7.5 MB).
- **AMD FidelityFX SDK 2.4.0:** `amd_fidelityfx_loader_dx12.dll`, `amd_fidelityfx_framegeneration_dx12.dll` (29.7 MB), `amd_fidelityfx_upscaler_dx12.dll` (57.7 MB).

---

## 4. Verification Status

- **C++ Release build (`out/windows-x64-spoof`, `/W4 /WX /permissive-`):** Clean on `overlay`, `PrismShadeAddon`, `prismshade-render`, `prismshade_framegen_backend_test`.
- **Rust launcher (`launcher/src-tauri`):** `cargo check` clean (0 warnings, 0 errors).
- **CTest suite (`ctest --test-dir out/windows-x64-spoof -C Release -R "prismshade_(stub_self|overlay_manual|interop_bridge|framegen_backend|bridge_layout|motion_vectors)" --output-on-failure`):** **6/6 PASSED** (8.59s), including live GPU verification on RTX 5050 of:
  - Streamline DLSS-G (2x–6x) + DLAA + standalone Under-UI **DLSS Quality** + standalone Under-UI **DLSS 1.5x Supersampling** (`status=0x0`).
  - FidelityFX FSR 3.1 Frame Gen (2x) + **FSR Native AA** + standalone Under-UI **FSR Native AA** (`status=0x0`).
  - Under-UI stub self-test (`prismshade_stub_self`).

---

## 5. Pending User / Next-Agent Steps

1. **Repackage `PrismShade.exe`:** User should close PrismShade and run:
   ```powershell
   cd "C:\Users\Kai\windows prismshade new engine"
   .\tools\build-spoofed.ps1 -SkipWindows
   ```
   *(Uses `-SkipWindows` without `-SkipLauncher` so `control.rs` + `payload.rs` are rebuilt into the launcher and `prismshade-framegen\*.dll` are bundled into `PrismShade.exe`.)*
2. **Live Verification Checklist After Repack:**
   - Confirm `PrismShade.exe` unpacks `<kit>\prismshade-framegen\` with all signed DLLs intact (test on friend's RTX 5070 Ti; verify Windows HAGS is ON if DLSS-G still doesn't activate).
   - Confirm **Home → Performance** saves `framegen_multiplier`, `framegen_enabled`, `framegen_under_ui`, and `upscale_mode` across reboots and updates.
   - Test **NVIDIA DLSS** (`DLAA`, `Quality`, `Balanced`, `Performance`, `Supersampling (1.5x)`) and **AMD FSR 3.1** in Under-UI mode — verify Roblox UI stays crisp and zero AFK stuttering occurs after >20s idle.
   - Record a short Under-UI take (confirm Frame Gen auto-pauses while recording and resumes on stop) and render it in **Captures** — verify 1.0x real-time playback speed, 0-frame depth alignment, and high bitrate.
3. **Git Cleanup / Commit:** Note there are untracked scratch `.ini` files and `PRISMSHADE_ENGINE_AUDIT_REPORT.md` in repo root from earlier sessions — review `git status` carefully before committing so only intended source files (`launcher/`, `windows/`, `tools/build-spoofed.ps1`, `third_party/fidelityfx/upscalers/include/ffx_upscale.h`, `docs/`) are committed. Never commit proprietary DLLs.
