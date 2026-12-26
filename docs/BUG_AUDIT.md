# PrismShade — Master Bug Audit & Stability Log

- **Branch:** `bugfix/master-bug-audit` (branched from `main` @ `66f944f`; preserves pre-existing uncommitted Native 3D Weather & Custom Skybox changes and `Cargo.lock` in the working tree)
- **Date:** 2026-12-26
- **Baseline Test Status (Before Any Fixes):**
  - CTest (`out/windows-x64`, Release, 43 non-elevated of 50 total): **43/43 PASSED** (53.81s)
  - Rust Launcher (`cargo test` in `launcher/src-tauri`): **182 passed, 0 failed, 3 ignored**
  - Launcher Frontend (`npm run typecheck` + `npm test` in `launcher`): **`tsc --noEmit` 0 errors; 40/40 Vitest passed** across 6 test files
- **Final Post-Fix Test Status:**
  - C++ Release Build (`cmake --build out/windows-x64 --config Release --parallel`, MSVC `/W4 /WX`): **0 errors, 0 warnings**
  - CTest (`out/windows-x64`, Release, 43 non-elevated of 50 total): **43/43 PASSED** (29.61s), including expanded regression tests in `fx_runtime_offscreen`, `prismshade_steady`, `prismshade_weather_system`, `prismshade_render_paths`, `prismshade_menu_model`, and `menu_host_offscreen`
  - Rust Launcher (`cargo test` in `launcher/src-tauri`): **184 passed, 0 failed, 3 ignored**, **0 compiler warnings** (+2 new regression tests: `concurrent_saves_never_collide_or_corrupt_or_leak_tmp` and `active_kit_dir_updates_dynamically`)
  - Launcher Frontend (`npm run typecheck` + `npm test` + `npm run build` in `launcher`): **`tsc --noEmit` 0 errors; 41/41 Vitest passed** (+1 new test suite in `Diagnostics.test.ts`), Vite production bundle built cleanly

---

## 1. Investigation Tracker

| Component / Subsystem | Files Inspected | Status |
|---|---|---|
| **Documentation & Build** | `README.md`, `docs/README.md`, `docs/ARCHITECTURE-2026-12-19-new-engine.md`, `docs/UNDER-UI-FX-DEV-NOTES.md`, `docs/PERFORMANCE_AUDIT.md`, `docs/UI_UX_AUDIT.md`, `docs/HANDOFF-2026-12-24-dlss-fsr-postproc.md`, `docs/audits/2026-12-20-synthesis-fix-plan.md`, `windows/engine/README.md`, `windows/TESTING.md`, `windows/CMakeLists.txt`, `windows/platform/MSWindowsHost.h.in`, `windows/bridge/MSBridgeLayout.h` | Completed |
| **FX Engine (`windows/engine/`)** | `MSEffectCompiler.h/.cpp`, `MSEffectIni.h/.cpp`, `MSEffectPatch.cpp`, `MSImage.cpp`, `MSSteady.h/.cpp`, `MSEffectRuntime.h/.cpp`, `third_party/reshadefx/effect_module.hpp`, `tests/MSRuntimeTest.cpp`, `tests/MSSteadyTest.cpp` | Completed |
| **Hardware DXR 1.1 (`windows/overlay/MSRayTracing*`)** | `MSRayTracing.h`, `MSRayTracing.cpp`, `shaders/MSRayTracing.hlsl` | Completed |
| **Proxy / Engine Module (`windows/proxy/`)** | `MSProxyEffects.cpp`, `MSDxgiProxy.cpp`, `MSProxyDepth.cpp` | Completed |
| **Client Stub (`windows/stub/`)** | `MSDepthStub.cpp` (intentionally preserved untouched for Hyperion `.text` budget `< 0xA000`; protocol verified via `MSBridgeLayout.h` and `MSOverlayFeed.cpp`) | Scoped / Preserved |
| **Overlay Render, Interop, FrameGen, Motion Vectors** | `MSOverlayRender.h/.cpp`, `MSInteropPresenter.h/.cpp`, `MSFrameGenBackend.h/.cpp`, `MSMotionVectors.h/.cpp` | Completed |
| **Overlay Host, Feed, Window, Capture, Input, Pacing** | `MSWindowsOverlay.cpp`, `MSOverlayFeed.h/.cpp`, `MSOverlayWindow.h/.cpp`, `MSOverlayCapture.h/.cpp`, `MSWindowCapture.h/.cpp`, `MSDesktopCapture.h/.cpp`, `MSInputShortcut.h`, `MSFramePacer.h` | Completed |
| **Weather & Custom Skybox (`MSWeatherSystem`)** | `MSWeatherSystem.h`, `MSWeatherSystem.cpp`, `windows/tests/MSWeatherSystemTest.cpp` | Completed |
| **Recorder & Offline Renderer** | `MSRecorder.h/.cpp`, `windows/render/MSRendererMain.cpp`, `MSOfflineInterp.h/.cpp`, `MSColorScale.cpp`, `windows/tests/MSRenderPathTests.cpp` | Completed |
| **In-Game Menu & Add-on (`windows/addon/`)** | `MSMenuHost.h/.cpp`, `MSCompat.h/.cpp`, `MSMenu.h/.cpp`, `MSMenuPrefs.h/.cpp`, `MSMenuModel.h/.cpp`, `MSMenuShell.cpp`, `MSWidgets.cpp`, `MSEffectFiles.h/.cpp`, `MSSystemStats.h/.cpp`, `tests/MSMenuHostTest.cpp`, `windows/tests/MSMenuModelTests.cpp` | Completed |
| **Controller, Transport, Loaders & Hardening** | `MSWindowsController.cpp`, `MSControlPipe.cpp`, `MSWindowsPipe.cpp`, `MSDepthCodec.cpp`, `MSRecording.cpp`, `MSLogCrypto.h/.cpp`, `MSManualMap.cpp`, `MSWindowsInjector.cpp`, `MSSpoof.cpp`, `MSIntegrity.cpp` | Completed |
| **Launcher (Rust Tauri + React/TS)** | `launcher/src-tauri/src/{lib,payload,depth,control,captures,settings,dlss5,shaders,offsets,processes,kit,logs,depth_diag,customization,roblox,roblox_played,roblox_account,games,elevation}.rs`, `launcher/src/{App,api,appearance,snow,games,status,effects,packs}.*`, `launcher/src/pages/*.tsx`, `launcher/src/components/{Shader,Dropdown,CustomAssets}.tsx` | Completed |

---

## 2. Confirmed Findings (37 Total — 36 Fixed, 1 Intentionally Left Unchanged)

### Summary by Severity
- **CRITICAL (2):** BUG-010, BUG-011 — **2/2 Fixed**
- **HIGH (13):** BUG-001, BUG-012, BUG-013, BUG-014, BUG-015, BUG-016, BUG-017, BUG-018, BUG-021, BUG-022, BUG-025, BUG-026, BUG-027 — **13/13 Fixed**
- **MEDIUM (16):** BUG-002, BUG-003, BUG-004, BUG-005, BUG-007, BUG-008, BUG-019, BUG-023, BUG-024, BUG-028, BUG-029, BUG-031, BUG-033, BUG-034, BUG-035, BUG-036 — **16/16 Fixed**
- **LOW / LOW-MEDIUM (6):** BUG-006, BUG-009, BUG-020, BUG-030, BUG-032, BUG-037 — **5/6 Fixed; 1 (`BUG-032`) documented & intentionally left unchanged**

---

### A. FX Engine & Proxy (`windows/engine/`, `windows/proxy/`)

#### BUG-001 [HIGH] — Non-ASCII Unicode Paths Corrupt INI Resolution and Throw `std::system_error` Across Engine, FrameGen & Add-on
- **Affected Files:** `windows/engine/MSEffectRuntime.cpp`, `windows/engine/MSEffectIni.cpp`, `windows/engine/MSEffectCompiler.cpp`, `windows/overlay/MSFrameGenBackend.cpp`, `windows/addon/MSMenuHost.cpp`, `windows/addon/MSCompat.cpp`, `windows/addon/MSMenu.cpp`, `windows/addon/MSMenuModel.cpp`
- **Description:** On Windows, `std::filesystem::path(std::string)` decodes UTF-8 strings using `CP_ACP`, corrupting non-ASCII paths (Cyrillic, CJK, accented Windows usernames or shader/preset/skybox filenames). `fs::path::string()` converts UTF-16 back to `CP_ACP` and throws uncaught `std::system_error` on characters outside the active ANSI code page.
- **Root Cause:** Direct `fs::path(std::string)` and `.string()` instead of `fs::u8path(...)` and `.u8string()`.
- **Status:** **Fixed & Verified** (regression tests in `fx_runtime_offscreen`, `prismshade_menu_model`, and `menu_host_offscreen` using Cyrillic/Japanese/accented paths).

#### BUG-002 [MEDIUM] — `Special::date` Writes Raw `int32` Bytes Into `float4` Uniforms
- **Affected Files:** `windows/engine/MSEffectRuntime.cpp` (`update_specials`)
- **Description:** Standard ReShade FX shaders declare `uniform float4 date < source = "date"; >;`. `update_specials()` unconditionally wrote raw `int[4]` bytes (`2026` -> IEEE-754 denormal `~2.84e-42f`).
- **Root Cause:** `write_bytes` ignored `uniform.info.type.is_floating_point()` and component bounds.
- **Status:** **Fixed & Verified** (regression test in `fx_runtime_offscreen` verifying `float4 date` year/month/day/seconds).

#### BUG-003 [MEDIUM] — Switching Presets (`load_preset`) Leaks Uniform Values From Previous Preset
- **Affected Files:** `windows/engine/MSEffectRuntime.cpp` (`apply_preset`, `write_uniform_default`)
- **Description:** `apply_preset()` reset techniques to disabled before applying the new preset, but never reset uniforms to compiled defaults (`write_defaults(effect)`). Uniforms customized in Preset A and omitted in Preset B leaked into Preset B.
- **Root Cause:** Missing `write_defaults(effect)` loop at the start of `apply_preset()`, and non-initialized uniforms not zeroed in `write_uniform_default()`.
- **Status:** **Fixed & Verified** (regression test in `fx_runtime_offscreen` switching Preset A -> Preset B for both initialized and uninitialized uniforms).

#### BUG-004 [MEDIUM] — `MSEffectIni::save()` Can Permanently Delete Existing File on Rename Failure & Races on Fixed `.tmp`
- **Affected Files:** `windows/engine/MSEffectIni.cpp` (`save`)
- **Description:** Wrote to fixed `path + ".tmp"` and on rename error called `fs::remove(path)` before retrying rename — risking permanent preset/INI deletion on Windows sharing violations and concurrent save races.
- **Root Cause:** Fixed `.tmp` filename and destructive pre-remove before rename fallback.
- **Status:** **Fixed & Verified** (unique `.tmp.<pid>.<seq>` + `MoveFileExW(MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)` with sharing-violation retry and cleanup; regression-tested in `fx_runtime_offscreen`).

#### BUG-005 [MEDIUM] — Multisampled Depth Skips Stencil Target Creation in `ensure_frame_targets()`
- **Affected Files:** `windows/engine/MSEffectRuntime.cpp` (`ensure_frame_targets`)
- **Description:** `if (depth_desc.SampleDesc.Count != 1) { ... return true; }` returned early before allocating `stencil_texture`/`stencil_view` when `any_stencil_pass` was true.
- **Root Cause:** Early `return true;` bypassed stencil target allocation at the end of `ensure_frame_targets()`.
- **Status:** **Fixed & Build/Test Verified** (`else` branch preserves fallthrough to stencil allocation; `fx_alignment` passes).

#### BUG-006 [LOW-MEDIUM] — `encode_depth()` & `draw_scene_colour()` Clobber Host Compute Shader When `has_compute_pass == false`
- **Affected Files:** `windows/engine/MSEffectRuntime.cpp` (`draw_scene_colour`, `encode_depth`)
- **Description:** `capture_state()`/`restore_state()` skip saving/restoring CS when `!has_compute_pass`, yet `draw_scene_colour()` and `encode_depth()` unconditionally called `CSSetShader(nullptr, nullptr, 0)`.
- **Root Cause:** Unconditional CS unbind in graphics-only draw helpers.
- **Status:** **Fixed & Build/Test Verified** (guarded under `if (has_compute_pass)`; `fx_runtime_offscreen` & `fx_alignment` pass).

#### BUG-007 [MEDIUM] — `MSSteady::release_scene_references()` Leaks Cached `run.depth_view` COM Reference
- **Affected Files:** `windows/engine/MSSteady.cpp` (`release_scene_references`)
- **Description:** Released `run.scene*` but left `run.depth` and `run.depth_view` holding a strong COM ref across resize (also risking pointer-reuse aliasing).
- **Root Cause:** Depth cache members omitted from `release_scene_references()`.
- **Status:** **Fixed & Verified** (regression test in `prismshade_steady` verifying `depth` COM refcount drops to 1 after `release_scene_references()`).

#### BUG-008 [MEDIUM] — Shader Binary Disk Cache Omits `include_paths` From Request Hash
- **Affected Files:** `windows/engine/MSEffectCompiler.cpp` (`compute_request_hash`)
- **Description:** Adding an overriding `.fxh` header in an earlier include search path served a stale cached `.psfx` binary because `request.include_paths` was not hashed.
- **Root Cause:** `include_paths` omitted from `compute_request_hash()`.
- **Status:** **Fixed & Verified** (normalized `include_paths` hashed + `kCacheEngineEpoch` bumped; regression test in `fx_runtime_offscreen` verifies overriding include path invalidates cache).

#### BUG-009 [LOW] — Shared Texture Pool Merging Ignores Higher `levels` Across Multiple Effects
- **Affected Files:** `windows/engine/MSEffectRuntime.cpp` (`load_effects`)
- **Description:** Merging shared texture specs merged `render_target` and `storage_access`, but kept only the first effect's `levels` instead of taking `std::max(merged.levels, info.levels)`.
- **Root Cause:** Missing `levels` max-merge.
- **Status:** **Fixed & Build/Test Verified** (`fx_alignment` shared-texture tests pass).

#### BUG-010 [CRITICAL] — Use-After-Free & Crash When `proxy_effects_shutdown()` Detaches Active Effect-Compile Thread
- **Affected Files:** `windows/proxy/MSProxyEffects.cpp`, `windows/engine/MSEffectRuntime.h/.cpp`
- **Description:** `proxy_effects_shutdown()` detached a running `host().loader` thread and immediately destroyed `host().runtime` without waiting/cancelling, leaving the worker accessing freed runtime/D3D11 memory or unmapped DLL code. `MSProxyEffects.cpp:198` also called `fs::is_directory(path)` without `std::error_code`.
- **Root Cause:** Detaching an active compile worker referencing non-owning runtime/device state.
- **Status:** **Fixed & Build/Test Verified** (added cooperative `cancel_load()` checked across worker pool, texture creation, and commit; `proxy_effects_shutdown()` cancels, joins `host().loader`, and calls `runtime->shutdown()` before resetting; `proxy_effects_offscreen` & `proxy_host_offscreen` pass).

#### BUG-011 [CRITICAL] — D3D11 Immediate Context Data Race During Background Effect Compilation
- **Affected Files:** `windows/engine/MSEffectRuntime.h/.cpp` (`create_texture`, `render`)
- **Description:** `load_effects()` executes on background thread `host().loader` while the render thread draws on the same `ID3D11DeviceContext`. For mipmapped/3D source textures, `create_texture()` called `context->UpdateSubresource(...)` directly from the worker thread — violating D3D11's single-threaded immediate-context rule.
- **Root Cause:** Off-thread `ID3D11DeviceContext::UpdateSubresource` call.
- **Status:** **Fixed & Verified** (replaced with `PendingTextureUpload` queue flushed once on the render thread in `render()`, with `GenerateMips` when `mip_autogen`; regression test in `fx_runtime_offscreen` verifies deferred mipmapped source texture upload).

#### BUG-012 [HIGH] — `MSProxyDepth.cpp` Security Descriptor Sets `SE_SELF_RELATIVE` on Absolute SD (NULL DACL / Everyone Full Control) + MSAA Quality & Init-Order Bugs
- **Affected Files:** `windows/proxy/MSProxyDepth.cpp`
- **Description:** (1) Setting `SE_SELF_RELATIVE | SE_DACL_PRESENT` on an absolute `SECURITY_DESCRIPTOR` left relative offset `Dacl == 0` -> NULL DACL granting Everyone full control over the depth shared-memory mapping. (2) `ensure_ms_copy` omitted `SampleDesc.Quality`. (3) `run_resolve` assigned `gResolvePass.device = device` before creating shaders/states, permanently blocking retries on partial init failure.
- **Root Cause:** Incorrect `SE_SELF_RELATIVE` flag, missing MSAA quality check, and premature `device` assignment.
- **Status:** **Fixed & Build/Test Verified** (`sd->Control = SE_DACL_PRESENT;`, quality comparison added, `gResolvePass.device` committed only after full success; `prismshade_proxy_self` & `proxy_host_offscreen` pass).

---

### B. Hardware DXR 1.1, Overlay Render, Interop, FrameGen, Weather, Recorder & Offline Renderer

#### BUG-013 [HIGH] — `MSRayTracing` Lazy Reflection / GI-AO Allocation Reads Uninitialized VRAM History + Permanent Disable on Transient Resize Failure
- **Affected Files:** `windows/overlay/MSRayTracing.cpp`
- **Description:** Lazily allocating `historyRefl_[2]` / `historyGiAo_[2]` mid-session when `firstFrame_` was already `false` blended uninitialized VRAM into the new layer. Any transient `ensure_size()` failure permanently set `available_ = false`.
- **Root Cause:** Missing `firstFrame_ = true` on fresh history allocation and permanent `available_ = false` latch in `ensure_size()`.
- **Status:** **Fixed & Build/Test Verified** (`prismshade_hardware_raytracing` & `prismshade_underui_raytracing` pass).

#### BUG-014 [HIGH] — `OverlayRender::uiSlotClean_[3]` Out of Sync With `InteropPresenter::kSlots = 4`
- **Affected Files:** `windows/overlay/MSOverlayRender.h/.cpp`
- **Description:** `InteropPresenter::kSlots` is `4`, while `uiSlotClean_[3]` and `slot < 3` only tracked 3 slots, leaving slot 3 untracked on every 4th frame.
- **Root Cause:** Hardcoded `3` not updated when `kSlots` increased to `4`.
- **Status:** **Fixed & Build/Test Verified** (`kUiSlotCapacity = 4` + `static_assert(kUiSlotCapacity >= InteropPresenter::kSlots)` + dynamic `InteropPresenter::kSlots` bounds; `prismshade_interop_bridge` passes).

#### BUG-015 [HIGH] — `OverlayRender::resize()` Destroys Live Render Targets Before Checking `if (interopPending_)`
- **Affected Files:** `windows/overlay/MSOverlayRender.cpp` (`resize`)
- **Description:** `resize()` unconditionally released live targets and called `releaseTargets_()` before checking `if (interopPending_) return false;`.
- **Root Cause:** Guard check placed after target release.
- **Status:** **Fixed & Build/Test Verified** (guard moved before releasing any target; `prismshade_interop_bridge` & `prismshade_overlay_manual` pass).

#### BUG-016 [HIGH] — `OverlayRender::read_frame_from()` & `read_texture()` Corrupt 10-Bit `R10G10B10A2_UNORM` & RGBA8 Captures
- **Affected Files:** `windows/overlay/MSOverlayRender.cpp` (`read_frame_from`, `read_texture`)
- **Description:** `read_frame_from()` copied `R10G10B10A2_UNORM` bytes directly into an 8-bit BGRA buffer without unpacking 10-bit channels; `read_texture()` lacked both RGBA->BGRA swizzle and 10-bit unpacking.
- **Root Cause:** Missing pixel-format conversions for 10-bit and RGBA8 formats.
- **Status:** **Fixed & Build/Test Verified** (explicit 10-bit unpack and RGBA->BGRA conversion in both paths; `prismshade_render_paths` passes).

#### BUG-017 [HIGH] — `MSWeatherSystem` Raw-Pointer RTV Cache Leaks Client Shared Scene Texture & Risks Pointer-Reuse Aliasing + Incomplete D3D11 State Restore
- **Affected Files:** `windows/overlay/MSWeatherSystem.h/.cpp`, `windows/overlay/MSOverlayRender.h/.cpp`, `windows/overlay/MSWindowsOverlay.cpp`
- **Description:** (1) `cachedColourRtv_` retained a strong COM ref to Roblox's Under-UI shared scene texture keyed by raw pointer without invalidation on `release_scene_textures()` / `reopenColour`. (2) `run_pass()` zeroed PS SRVs 0..2 instead of saving/restoring them, omitted GS/HS/DS save/clear/restore, omitted `R10G10B10A2_TYPELESS`/`R16G16B16A16_TYPELESS` colour and `R16_TYPELESS`/`D16_UNORM` depth formats, read `custom_skybox_path` without `strnlen`, and permanently cached failed skybox loads.
- **Root Cause:** Missing `invalidate_external_views()` lifecycle hook and incomplete D3D11 state/format handling.
- **Status:** **Fixed & Verified** (regression test in `prismshade_weather_system` verifies PS SRV preservation and `invalidate_external_views()` dropping colour/depth COM refcounts to 1).

#### BUG-018 [HIGH] — `Fsr31Backend` Cross-Thread Data Races & Unsafe Live `ffxDestroyContext` Without GPU Drain
- **Affected Files:** `windows/overlay/MSFrameGenBackend.cpp`
- **Description:** `frame_gen_dispatch_callback` accessed non-atomic `generatedFrames_`, `lastStatus_`, and `lastReset_` from FidelityFX's background present thread; `create_upscale_context()` destroyed an active FidelityFX upscale context mid-session without draining the D3D12 queue and without checking `maxRenderSize`.
- **Root Cause:** Non-atomic cross-thread members and missing GPU queue drain before live `ffxDestroyContext`.
- **Status:** **Fixed & Build/Test Verified** (atomic members, `upscaleMaxRenderW_`/`H_` validation, `drain_gpu_queue()` before live destroy; `prismshade_framegen_backend` passes).

#### BUG-019 [MEDIUM] — `MSInteropPresenter::ensure_ss_output()` Resets `ssOutput_` & Overwrites SRV Heap Without GPU Drain
- **Affected Files:** `windows/overlay/MSInteropPresenter.cpp`
- **Description:** Recreating `ssOutput_` released the live D3D12 resource and overwrote its SRV descriptor while in-flight GPU work could still read it.
- **Root Cause:** Missing `drain()` before `ssOutput_.Reset()`.
- **Status:** **Fixed & Build/Test Verified** (`if (ssOutput_) drain();`; `prismshade_interop_bridge` passes).

#### BUG-020 [LOW-MEDIUM] — Paired Depth SRV Format Mapping Only Handles `R32_TYPELESS` / `D32_FLOAT`
- **Affected Files:** `windows/overlay/MSOverlayRender.cpp`, `windows/overlay/MSWindowsOverlay.cpp`
- **Description:** Depth SRV format switch missed `R24G8_TYPELESS`, `R32G8X24_TYPELESS`, `R16_TYPELESS`, and `D32_FLOAT` (Under-UI path).
- **Root Cause:** Incomplete format switch.
- **Status:** **Fixed & Build/Test Verified** (all standard D3D11 depth/typeless formats mapped cleanly).

#### BUG-021 [HIGH] — `MSWindowsOverlay.cpp` Static `Recorder` Never Stopped Before Process Exit
- **Affected Files:** `windows/overlay/MSWindowsOverlay.cpp`
- **Description:** `static Recorder recorder;` was destroyed during CRT static destructors if Roblox exited or the controller stopped while recording, risking `std::thread::join()` / `MFShutdown()` deadlocks or corrupt unfinalized `color.mp4`.
- **Root Cause:** Missing explicit `if (recorder.active()) recorder.stop();` before `wWinMain` returns.
- **Status:** **Fixed & Build/Test Verified** (explicit stop prior to exit).

#### BUG-022 [HIGH] — `Recorder` Fails on Odd Window Dimensions, Silently Freezes Video on Mid-Recording Resize & Non-Atomic `bytes_`
- **Affected Files:** `windows/overlay/MSRecorder.h/.cpp`
- **Description:** H.264 MFT fails on odd width/height; mid-recording resize silently dropped all subsequent video frames while `depth.bin` kept recording; `bytes_` had a cross-thread data race.
- **Root Cause:** No even-dimension rounding, strict drop-on-mismatch without resampling, and non-atomic `bytes_`.
- **Status:** **Fixed & Verified** (atomic `bytes_`, even-dimension rounding min 2, nearest-neighbor resample into locked encoder dimensions on resize; regression test in `prismshade_render_paths` records `321x181` then resizes mid-take to `340x190`).

#### BUG-023 [MEDIUM] — `MSOverlayFeed.cpp` Function-Local `static` State Leaks File Handle & Underflows Counters Across Feed Restarts
- **Affected Files:** `windows/overlay/MSOverlayFeed.h/.cpp`
- **Description:** `drain_pass_ring()` leaked a function-local `static FILE *file` never closed on `stop()`; sync-log counters persisted as `static` across restarts, causing `uint64_t` underflow on PID change.
- **Root Cause:** Function-local `static` variables instead of instance members / thread-local reset state.
- **Status:** **Fixed & Build/Test Verified** (converted to instance members closed in `stop()`; `prismshade_color_packet` & `prismshade_color_ring` pass).

#### BUG-024 [MEDIUM] — `MSWindowsOverlay.cpp` Shadowed `static bool hideLogged` & Unchecked `g_crashLog` Null Deref
- **Affected Files:** `windows/overlay/MSWindowsOverlay.cpp`
- **Description:** Shadowed block-local `static bool hideLogged` prevented `HIDE` from ever logging more than once; `g_crashLog` was dereferenced without null checks in crash handler lines.
- **Root Cause:** Shadowed declaration and missing null guards.
- **Status:** **Fixed & Build/Test Verified** (shadow removed, dead local cleaned, null guards added).

#### BUG-025 [HIGH] — `MSRendererMain.cpp` Media Foundation `Decoder` Leaks `MFStartup`, Mishandles `CURRENTMEDIATYPECHANGED`, Fails Odd Height, JSON Unescaping & Unbound CS
- **Affected Files:** `windows/render/MSRendererMain.cpp`, `windows/render/MSOfflineInterp.cpp`
- **Description:** Unbalanced `MFStartup`/`MFShutdown`, `CURRENTMEDIATYPECHANGED` checked after `sample == nullptr` without refreshing dimensions/stride, odd target height not rounded to even, `read_take_text` lacked JSON unescaping, and `OfflineInterpolator::interpolate()` left `csWarp_` bound on the shared context.
- **Root Cause:** Incomplete MF RAII/flag handling, missing even-height rounding, naive string parse, and missing CS unbind.
- **Status:** **Fixed & Verified** (RAII `mfStarted_`, proper `CURRENTMEDIATYPECHANGED` handling, even `targetHeight`, JSON unescape, full CS state unbind; regression test in `prismshade_render_paths` invokes `prismshade-render.exe --height 181` end-to-end).

---

### C. In-Game Add-on Menu (`windows/addon/`)

#### BUG-026 [HIGH] — `MSMenu.cpp` `is_game_overlay()` Fails When `PRISMSHADE_BRIDGE_LAYERED=0`
- **Affected Files:** `windows/addon/MSMenu.cpp` (`is_game_overlay`)
- **Description:** Checking only `WS_EX_LAYERED` returned `false` in non-layered D3D12 bridge mode (`WS_POPUP | WS_EX_TOOLWINDOW`), silently disabling Weather, FrameGen, Ray Tracing, Recording, FPS counters, Depth status, Pacing, and Keybinds.
- **Root Cause:** Testing `WS_EX_LAYERED` alone instead of `WS_EX_TOOLWINDOW | WS_EX_LAYERED` (setup preview is `WS_OVERLAPPEDWINDOW` with `ex_style == 0`).
- **Status:** **Fixed & Build/Test Verified** (`menu_host_offscreen` passes).

#### BUG-027 [HIGH] — `MSMenu.cpp` Re-Init Leaves Stale `MenuState`, Uncancelled `effect_picker_thread`, and Permanently Stopped `MSSystemStats`
- **Affected Files:** `windows/addon/MSMenu.cpp`, `windows/addon/MSSystemStats.cpp`
- **Description:** Transient `MenuState` flags were not reset on shutdown; `effect_picker_thread` never tracked `thread_id` for shutdown cancellation; `stop_system_stats()` left `started = true` and `stop = true` permanently, preventing restart on re-init.
- **Root Cause:** Incomplete shutdown cleanup and one-shot `started`/`stop` atomics in `MSSystemStats`.
- **Status:** **Fixed & Verified** (tracked & cancelled `effect_import_thread_id`, reset transient `MenuState` on `shutdown()`, SRW-locked restartable `MSSystemStats` thread lifecycle; regression test in `menu_host_offscreen` performs full `init -> render -> shutdown -> re-init -> render -> shutdown`).

#### BUG-028 [MEDIUM] — `MSMenuHost.cpp` `PrismShadeMenuShutdown()` Destroys ImGui Context Without `g_imgui_mutex`
- **Affected Files:** `windows/addon/MSMenuHost.cpp` (`menu_window_proc`, `PrismShadeMenuShutdown`, `PrismShadeMenuRender`)
- **Description:** `PrismShadeMenuShutdown()` tore down ImGui without acquiring `g_imgui_mutex`, while `menu_window_proc` and `PrismShadeMenuRender` checked `g_initialized` before locking — creating a TOCTOU UAF race on teardown.
- **Root Cause:** Missing lock on shutdown and check-before-lock race.
- **Status:** **Fixed & Verified** (`g_imgui_mutex` acquired around teardown, `g_initialized && g_imgui_ready` re-checked inside lock in `menu_window_proc` and `PrismShadeMenuRender`; verified via `menu_host_offscreen` re-init cycle).

#### BUG-029 [MEDIUM] — `MSMenuModel.cpp` `preset_files()` Case-Sensitive `.ini` Check & Non-ASCII `.string()` Throw
- **Affected Files:** `windows/addon/MSMenuModel.cpp` (`preset_files`)
- **Description:** Missed uppercase `.INI` files on Windows, reused loop `error_code` on per-entry `is_regular_file`, and threw `std::system_error` via `.filename().string()` on non-ASCII filenames.
- **Root Cause:** Case-sensitive extension compare, shared `error_code`, and ANSI `.string()`.
- **Status:** **Fixed & Verified** (regression test in `prismshade_menu_model` covers `Upper.INI` and `café-тест.INI`).

#### BUG-030 [LOW-MEDIUM] — `MSCompat.cpp` `tell_overlay_driver_depth()` Uses Global `FindWindowW` Instead of `host().window`
- **Affected Files:** `windows/addon/MSCompat.cpp`
- **Description:** Used `FindWindowW(RendererWindowClass, nullptr)` instead of `host().window`, risking cross-instance message misdelivery.
- **Root Cause:** Global window lookup instead of stored host HWND.
- **Status:** **Fixed & Build/Test Verified** (uses `host().window` with `IsWindow` check and fallback to `FindWindowW` only if null).

---

### D. Platform, Hardening & Launcher (`windows/platform/`, `windows/hardening/`, `launcher/`)

#### BUG-031 [MEDIUM] — Non-Atomic / Fixed-Temp File Saves in Launcher (`settings.rs`, `roblox_account.rs`, `games.rs`, `customization.rs`)
- **Affected Files:** `launcher/src-tauri/src/{settings,roblox_account,games,customization}.rs`
- **Description:** `Settings::save` and `AccountStore::store_profile` raced on fixed `.json.tmp` filenames under concurrent saves; `games.rs:write_disk_cache` and `customization.rs:write_meta` wrote directly with `fs::write`.
- **Root Cause:** Fixed temp path / non-atomic direct overwrite.
- **Status:** **Fixed & Verified** (shared `settings::write_atomic()` using PID + `AtomicU64` sibling temp file + retry on transient Windows sharing violations + cleanup on failure; regression test `concurrent_saves_never_collide_or_corrupt_or_leak_tmp` runs 8 threads × 15 concurrent saves = 120 saves with 0 corruption and 0 leftover `.tmp` files).

#### BUG-032 [LOW] — `MSSpoof.cpp:apply()` Checks Dead Bit `reasons & 16` Without Calling `reverser_running()`
- **Affected Files:** `windows/hardening/MSSpoof.cpp` (527-542)
- **Description:** `apply()` tests `if ((reasons & 16) != 0)` at line 542, but unlike `diagnose()` and `watchdog()` never populates bit 16 via `reverser_running()`.
- **Root Cause:** Omitted startup check (note `watchdog()` checks `reverser_running()` every 1.4–2.3s after startup).
- **Status:** **Confirmed — Intentionally Left Unchanged** (anti-analysis startup policy only compiled under `PRISMSHADE_SPOOF`; adding a startup process scan could trigger immediate `ExitProcess(1)` false positives on developer machines running diagnostic tools and cannot be safely executed in-process in standard test builds).

#### BUG-033 [MEDIUM] — Launcher `snow.js` Never Pauses on Window Blur (Runs Full-Rate RAF Behind Roblox While Gaming)
- **Affected Files:** `launcher/src/snow.js`, `launcher/src/App.tsx`
- **Description:** Declared `let focused = true;` and updated it on `focus`, but never cleared it on `blur` and never checked `focused` in `shouldRun`/`step`/`scheduleScan`/`scheduleResize`; also lacked a `destroy()` cleanup hook for global listeners and `MutationObserver`.
- **Root Cause:** Unused `focused` flag and missing `destroy()`.
- **Status:** **Fixed & Build/Test Verified** (`focused = document.hasFocus()`, cleared on `blur`, checked in `shouldRun`/`step`/schedulers, `destroy()` wired to `App.tsx` unmount & canvas rebind; `tsc --noEmit`, Vitest, and Vite build pass).

#### BUG-034 [MEDIUM] — Rapid Settings Changes Overwrite Newer Edits via Unsequenced `SETTINGS_CHANGED` Event
- **Affected Files:** `launcher/src/api.ts`, `launcher/src/App.tsx`
- **Description:** `api.ts:saveSettings()` emitted `SETTINGS_CHANGED` unconditionally for every completed IPC, bypassing `App.tsx`'s `saveSeq` guard and reverting rapid toggles to earlier responses while leaving `settingsRef.current` stale.
- **Root Cause:** Unsequenced global event dispatch.
- **Status:** **Fixed & Build/Test Verified** (monotonic `saveSettingsSeq` in `api.ts` + `pendingSaves` guard and `settingsRef.current` sync in `App.tsx`; `tsc --noEmit`, Vitest, and Vite build pass).

#### BUG-035 [MEDIUM] — `set_kit_dir` Never Starts or Updates the Depth Supervisor
- **Affected Files:** `launcher/src-tauri/src/lib.rs`, `launcher/src-tauri/src/depth.rs`
- **Description:** `set_kit_dir` saved `settings.kit_dir` without calling `depth::start(folder)`; furthermore, `depth::start` returned early when `SUPERVISOR` was already running without updating the thread's `kit_dir`.
- **Root Cause:** Missing `depth::start` call and immutable `kit_dir` captured once by supervisor thread.
- **Status:** **Fixed & Verified** (`depth::start` updates mutex-backed `ACTIVE_KIT_DIR` read each supervisor poll iteration, and `set_kit_dir` invokes `depth::start(folder.clone())`; regression test `active_kit_dir_updates_dynamically` passes).

#### BUG-036 [MEDIUM] — `Diagnostics.tsx` `parseInjectorLine()` Maps Wrong Exit Code (`3221225688` = `0xC00000D8`) as "illegal instruction (0xC0000096)" & Missing Unmount Guard in `Onboarding.tsx`
- **Affected Files:** `launcher/src/pages/Diagnostics.tsx`, `launcher/src/pages/Onboarding.tsx`
- **Description:** (1) `Diagnostics.tsx` matched decimal `3221225688` (`0xC00000D8`) as `"illegal instruction (0xC0000096)"`, missing both real `0xC000001D` (`3221225501`) and `0xC0000096` (`3221225622`), and formatted negative signed exit codes improperly without `>>> 0`. (2) `Onboarding.tsx` did not guard `listen("shader-install-progress")` against component unmount.
- **Root Cause:** Miscalculated decimal NTSTATUS literal and missing unmount/cancellation ref.
- **Status:** **Fixed & Verified** (unsigned 32-bit `>>> 0` NTSTATUS decoding + `mounted`/`unlistenRef` lifecycle guard; regression tests in `Diagnostics.test.ts` pass).

#### BUG-037 [LOW-MEDIUM] — `MSLogCrypto.cpp:encrypt_previous()` Aborts Entire Directory Walk on Single File Error
- **Affected Files:** `windows/platform/MSLogCrypto.cpp`
- **Description:** Reused loop error variable `walk` in `it->is_regular_file(walk)`, causing any single inaccessible entry to abort encryption of all remaining `.log` files.
- **Root Cause:** Shared `std::error_code` between directory iterator and entry stat check.
- **Status:** **Fixed & Build/Test Verified** (separate `std::error_code entryError`; `prismshade_logcrypt` passes).

---

### Disproven Hypotheses (Verified Safe — No Changes Made)
- **`WindowCapture::stop()` locking `poolLock` around `Close()`:** Locking could deadlock with an in-flight WinRT `FrameArrived` callback; `drain_pool` already handles `RO_E_CLOSED`.
- **`OverlayRender::draw_menu_to_ui()` skipping `PrismShadeMenuRender` when menu closed:** Verified (`MSOverlayRender.cpp:605-630`) that only `ClearRenderTargetView` is skipped when `alreadyClean`; `drawMenu_` still runs every frame.
- **`MSManualMap.cpp` security descriptor:** Verified (`MSManualMap.cpp:215`) already omits `SE_SELF_RELATIVE` (unlike `MSProxyDepth.cpp:447`).

---

## 3. Fixes Implemented & Regression Tests Summary

| Batch | Bugs Fixed | Regression Tests Added / Extended | Verification Result |
|---|---|---|---|
| **Batch A — FX Engine & Proxy** | BUG-001 (engine), BUG-002, BUG-003, BUG-004, BUG-005, BUG-006, BUG-007, BUG-008, BUG-009, BUG-010, BUG-011, BUG-012 | `windows/engine/tests/MSRuntimeTest.cpp` (Unicode paths, atomic INI save, `float4 date`, preset uniform reset, deferred mipmapped texture upload, `include_paths` disk cache invalidation); `windows/engine/tests/MSSteadyTest.cpp` (`release_scene_references` depth COM refcount drop) | `fx_runtime_offscreen`, `fx_alignment`, `prismshade_steady`, `fx_raytracing`, `proxy_effects_offscreen`, `proxy_host_offscreen`, `prismshade_proxy_self`: **100% PASSED** |
| **Batch B — Overlay, DXR 1.1, Interop, FrameGen, Weather, Feed, Recorder, Offline Renderer, LogCrypto** | BUG-001 (FrameGen), BUG-013, BUG-014, BUG-015, BUG-016, BUG-017, BUG-018, BUG-019, BUG-020, BUG-021, BUG-022, BUG-023, BUG-024, BUG-025, BUG-037 | `windows/tests/MSWeatherSystemTest.cpp` (PS SRV slot 0 preservation + `invalidate_external_views()` COM refcount drop); `windows/tests/MSRenderPathTests.cpp` (odd `321x181` recording + mid-recording resize to `340x190` + `prismshade-render.exe --height 181`) | `prismshade_weather_system`, `prismshade_render_paths`, `prismshade_hardware_raytracing`, `prismshade_underui_raytracing`, `prismshade_interop_bridge`, `prismshade_framegen_backend`, `prismshade_color_packet`, `prismshade_color_ring`, `prismshade_logcrypt`: **100% PASSED** |
| **Batch C — In-Game Add-on Menu, Launcher Rust & React/TS** | BUG-001 (addon), BUG-026, BUG-027, BUG-028, BUG-029, BUG-030, BUG-031, BUG-033, BUG-034, BUG-035, BUG-036 | `windows/tests/MSMenuModelTests.cpp` (`.INI` uppercase + non-ASCII `café-тест.INI`); `windows/addon/tests/MSMenuHostTest.cpp` (shutdown state reset + full re-init lifecycle under non-ASCII directory); `launcher/src-tauri/src/settings.rs` (120 concurrent saves); `launcher/src-tauri/src/depth.rs` (dynamic `active_kit_dir` update); `launcher/src/pages/Diagnostics.test.ts` (NTSTATUS overlay exit code decoding) | `prismshade_menu_model`, `menu_host_offscreen`, 43/43 non-elevated CTests, 184/184 Rust tests (0 warnings), 41/41 Vitest tests, `tsc --noEmit` (0 errors), `vite build`: **100% PASSED** |

---

## 4. Outstanding Items & Environmental Limitations

- **Unresolved / Intentionally Deferred Defect:**
  - `BUG-032` (`windows/hardening/MSSpoof.cpp:527-542`): `apply()` dead check `(reasons & 16) != 0` left intentionally unchanged to avoid introducing startup false positives in spoofed builds where `watchdog()` already enforces `reverser_running()`.
- **Pre-existing Repository Verifier Warnings/Errors (Unrelated to This Audit):**
  - `py -3 tools/verify_repository.py --root .` reports pre-existing tracked frame-generation vendor DLLs under `prismshade-framegen/`, tracked signing/hardening key material (`build-signing.pfx`, `tools/harden/keys/runtime.key`, `dist/harden/runtime.key`), and non-executable Python script bits (`tools/gen_dxil_header.py`, `tools/gen_effect_patch_header.py`). Zero new issues were introduced by this audit.
- **Environmental Limitations (Not Directly Executed in This Sandbox):**
  - **7 UAC-elevated CTest control suites** (`prismshade_windows_gpu_control`, `prismshade_windows_automatic_control`, `prismshade_windows_observation_control`, `prismshade_windows_manual_control`, `prismshade_windows_loader_control`, `prismshade_windows_restricted_loader_control`, `prismshade_windows_window_capture_control`) require an elevated administrator shell (`Win32 error 740` unelevated).
  - **Live Roblox 3D Gameplay Session:** End-to-end live testing against a running Roblox client (including Streamline DLSS-G / FSR 3.1 live frame generation, non-layered `PRISMSHADE_BRIDGE_LAYERED=0` mode, `MSProxyDepth` real-client shared depth, and live Under-UI DXR/Weather sessions) could not be executed in this headless/non-game environment; fixes in those paths were verified via compilation, offscreen GPU tests, and code-level invariant checks.
  - **3 Ignored Rust Network Tests:** `dlss5::tests::live_download_install_and_remove_round_trip`, `dlss5::tests::live_runtime_download_matches_its_pins`, and one live network test are marked `#[ignore]` in the Rust suite.
  - **Browser Runtime Verification of `snow.js` / `App.tsx` / `Onboarding.tsx`:** Verified via TypeScript typecheck, Vitest, Vite bundle build, and static execution-path review; interactive Tauri WebView2 blur/focus and rapid settings click testing should be confirmed interactively when launching the app.
