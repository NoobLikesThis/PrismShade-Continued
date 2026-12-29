# PrismShade Direct3D 11 effect engine

The Windows engine that replaces the PrismShade runtime with our own. It compiles
PrismShade FX files, keeps PrismShade's reflection and preset values, builds them into
Direct3D 11 resources, and runs the enabled techniques on the frame the host
supplies. The injector, the overlay and the launcher are out of scope here. The engine
is a static library (`prismfx`) plus its test hosts; it is linked into the
`PrismShadeDxgiProxy` target, staged as `PrismShadeEngine.dll`, and hosted by the
overlay through `windows/proxy/MSProxyEffects.cpp`. The older direct-client
`client\` payload is retained for tests/reference only.

## What works today

```text
.fx
  -> prismfx preprocessor (includes, macros, BUFFER_*/RESHADE_* constants)
  -> prismfx parser and reflection module (uniforms, textures, samplers, passes)
  -> PrismShade's own DXBC code generator (HLSL + D3DCompile, shader model 5.0)
  -> one DXBC blob per entry point
  -> device resources: textures, samplers, constant buffers, blend/stencil state
  -> presets: enabled techniques, technique order, uniform values
  -> techniques run on the presented colour and the game's depth
```

| Check | Result |
|---|---|
| `sample.fx` compile: include, uniforms, render target, two passes | passes |
| `PrismDepthFeed.fx` compile and run | passes |
| PrismShade standard shaders in `refs/sandbox2` | 25 of 25 compile |
| Ansel effect corpus, 241 files | 237 compile |
| Offscreen runtime: colour copy -> render target -> present | passes |
| Offscreen runtime: preset uniform changes the result | passes |
| Offscreen runtime: PPM texture from the search path | passes |
| Offscreen runtime: game depth as the DEPTH semantic | passes |
| Alignment probes: typeless colour + direct R32 depth, copy path, chained techniques, alternating post-FX targets, stencil per technique, sRGB views, format macros, shared textures | passes |
| Offscreen runtime: client `PrismShadeEngine.ini` and preset | passes |
| Offscreen runtime: preset save and reload | passes |
| Offscreen runtime: effects disabled draws nothing | passes |
| Offscreen runtime: game viewport and render target restored | passes |
| Offscreen menu: PrismShade.addon draws without PrismShade | passes |
| Offscreen menu: client `PrismDepthFeed.fx` listed and drawn | passes |
| DXGI proxy: starts engine + addon, presents and opens the menu | passes |
| DXGI proxy effects: preset scales the presented frame | passes |

The four corpus failures are limits PrismShade on Windows shares, not porting
gaps: a self-sampled render target (`X3020`), an out-of-range texel offset
(`X4566`), a genuinely ambiguous overload, and an effect whose include chain
does not provide `AspectRatio`.

## Build and test

```powershell
cmake -S windows/engine -B out/engine-build -G "Visual Studio 18 2026" -A x64
cmake --build out/engine-build --config Release
ctest --test-dir out/engine-build -C Release --output-on-failure
```

Compile any effect by hand:

```powershell
out/engine-build/Release/prismfx-compile.exe path\to\effect.fx --out out\fx
```

The offscreen host takes an effects folder and an optional shipped-effects
folder:

```powershell
out/engine-build/Release/prismfx-runtime-test.exe windows\engine\tests\effects client\prismshade-shaders\Shaders
```

## Host API

Current integration (see
[`docs/ARCHITECTURE-2026-12-19-new-engine.md`](../../docs/ARCHITECTURE-2026-12-19-new-engine.md)):
the launcher maps the client stub (`graphics_cache.dll`, target `PrismShadeDepthStub`)
into Roblox; the stub publishes client colour and paired depth over the bridge page. The
overlay imports that pair and loads the engine module from `PrismShadeEngine.dll` (or the
kit's `dxgi.dll`, which exports the same `PrismShade*` entry points). Neither
`PrismShadeEngine.dll` nor the addon is installed beside `RobloxPlayerBeta.exe` by the
current launcher. `windows/proxy/MSProxyEffects.cpp` creates the `MSEffectRuntime`, loads
`PrismShadeEngine.ini` beside the overlay (fallback `%LOCALAPPDATA%\PrismShade\...`), adds
`%LOCALAPPDATA%\PrismShade\user-effects\{Shaders,Textures}` when present, and loads
`PrismShade.addon` from the same folder so it draws the menu into the same back buffer.
The overlay calls `PrismShadeDrawFrame` (single pass, engine renders into the swapchain
and draws the menu) or `PrismShadeDrawFrameTo` (manual post-FX frame-generation path:
render into an overlay-owned processed target, no menu).

```cpp
MSEffectRuntime runtime;
runtime.initialize(device, context);
runtime.load_settings_ini(L"%LOCALAPPDATA%\\PrismShade\\PrismShadeEngine.ini"); // optional
runtime.load_preset(L"%LOCALAPPDATA%\\PrismShade\\presets\\default.ini"); // optional
runtime.load_effects(width, height); // required before render for this width/height
// once per presented frame, after the frame is drawn:
runtime.render(color_texture, depth_texture, seconds_since_start, delta_seconds, frame_index);
```

`load_effects` is **not** called lazily by `render`: `render` returns early when effects
are not loaded or the colour texture's size differs from the loaded size. The host must
call `load_effects(width, height)` (the proxy does this on its compile worker; the menu's
reload/preset/resize paths request a reload). `render` copies the presented texture once
(and again after a pass writes the back buffer), so every pass samples the pre-effect
image as PrismShade does. For `R32_TYPELESS`/`D32_FLOAT` depth the runtime binds an
`R32_FLOAT` SRV directly on the supplied texture; other single-sample formats are copied
to a typeless staging texture, and multisampled depth is not copied.

`load_settings_ini` reads these keys:

| Key | Effect |
|---|---|
| `[GENERAL] EffectSearchPaths` | folders scanned for `.fx`, `**` accepted |
| `[GENERAL] TextureSearchPaths` | folders searched for texture sources |
| `[GENERAL] PresetPath` | preset loaded before the first frame |
| `[GENERAL] IntermediateCachePath` | directory for versioned binary `.psfx` compiled shader cache (8×+ faster warm reloads) |
| `[GENERAL] PreprocessorDefinitions` | macros handed to every effect |
| `[GENERAL] PerformanceMode` | initialised uniforms become constants |
| `[GENERAL] SkipLoadingDisabledEffects` | compile only effects named by the preset; load the rest on demand |

Presets use PrismShade's format: `Techniques=Name@File.fx,...`,
`TechniqueSorting=...`, and one section per effect with its uniform values.

## Layout

| Path | Role |
|---|---|
| `MSEffectCompiler.h/.cpp` | preprocess, parse, reflect, generate DXBC |
| `MSEffectRuntime.h/.cpp` | device resources, uniforms, passes, presets, techniques |
| `MSEffectIni.h/.cpp` | PrismShadeEngine.ini and preset reader/writer |
| `MSSteady.h/.cpp` | Steady-effects frame cache and reprojection |
| `MSImage.h/.cpp` | stb_image decode to RGBA8 for texture sources |
| `tools/MSFxCompile.cpp` | host-free compiler and report tool |
| `tests/MSRuntimeTest.cpp` | offscreen runtime positive control |
| `tests/MSAlignmentTest.cpp` | colour/depth pairing, sRGB, macros, stencil and shared-texture probes |
| `tests/MSSteadyTest.cpp` | steady-effects cache, resize and reprojection control |
| `tests/effects/` | test effects, include and PPM texture |
| `tests/alignment/` | effects used by the alignment probes |
| `../../third_party/reshadefx/` | vendored PrismShade FX front end plus the DXBC generator |
| `../../third_party/stb/` | vendored image decoder |

## Pass execution

- Render targets come from the module's pass target names; an empty slot 0 is
  the presented texture.
- Viewport is the pass's declared size or the target's size.
- Blend state is built from all eight per-target entries; write masks are kept.
- Stencil passes share one D24S8 texture for the frame.
- Compute passes use the declared `DispatchSizeX/Y/Z` group counts and bind
  storage textures as UAVs at their declared level.
- `GenerateMips` runs after a pass that renders to a texture with a full mip
  chain and asks for it.
- Samplers are built from PrismShade's filter, address, LOD bias and LOD clamp
  values; textures bind at the `entry_point_binding` registers the DXBC uses.
- The colour copy and the depth copy are single-sample textures, so effects see
  stable data even when the game's target is multisampled (colour is resolved;
  a multisampled depth buffer is not resolved by the engine and is not handed to
  effects; on the current client path the stub resolves MSAA depth into the shared
  depth ring first).
- The context state the engine touches is captured before the first technique
  and restored after the last, trimmed via `D3DReflect` stage/slot watermarks to
  the exact VS/PS/CS SRV, sampler, constant buffer, UAV, and RTV ranges actually
  used by loaded effects. Per-pass targets, texture bindings, sampler arrays,
  `reads_backbuffer`, and mip-autogen flags are pre-resolved at `build_effect()`,
  consecutive graphics passes skip redundant sampler/RTV clears and unchanged
  viewports, backbuffer `CopyResource` is deferred until a pass actually reads
  `COLOR`, Under-UI linear-to-sRGB `EncodeMrtPS` writes both `color` and
  `color_copy` in one pass (eliminating two full-screen `CopyResource` blits per
  frame), unchanged constant buffers skip `Map`/`Unmap`, and `uses_depth()` /
  `uses_motion()` / `uses_raytrace_mask()` read a lock-free atomic bitmask.
- Compiled shader blobs are cached on disk under `IntermediateCachePath` (keyed
  by 128-bit request hash plus per-dependency `(path, size, mtime)` validation for
  the `.fx` and all `#include`s), checked before spawning the 64 MiB parser
  thread; intermediate `entry_points` bytecode/assembly is dropped immediately
  after D3D11 shader creation.
- Steady effects (`MSSteady`) run LDS-cached SM 5.0 compute shaders
  (`cs_steady_across` 64×1, `cs_steady_down` 8×16, unrolled `FIXED_REACH`
  permutations) plus a single fused MRT `ps_steady_over_time_apply` pass with
  CPU-precomputed relative camera reprojection (`cbuffer SteadyDerived`), share
  a single pair of spatial scratch targets across runs, and release all Steady
  VRAM immediately via `trim(0)` when disabled. The measured FOV expires after
  500 ms without a fresh camera. Real Distances converts depth to metric
  distance via direct 1:1 `raw_depth.Load()`, while MXAO and Zeal_RimLight keep
  raw depth on purpose: metric depth rescales their AO radius and normals by
  5-8x.

## Special uniforms

`frametime`, `framecount`, `timer`, `random`, `pingpong`, `date`,
`overlay_open`, `overlay_active`, `overlay_hovered`, `screenshot` and
`bufready_depth` are refreshed each frame. `key`, `mousepoint`, `mousedelta`,
`mousebutton` and `mousewheel` are accepted but stay at their preset values
until the host supplies input.

## Values carried over from the macOS engine

- `__RESHADE__` is 60800 and `__RENDERER__` is `0xb000` (Direct3D 11, feature
  level 11_0), the value Windows PrismShade reports.
- `MS_FX_RENDERER_ID` overrides `__RENDERER__` for a launch.
- `BUFFER_WIDTH`, `BUFFER_HEIGHT`, reciprocal macros, colour space, format and
  bit depth are defined before the effect is read.
- `RESHADE_DEPTH_*` macros the effect consults are folded with the effect's own
  preprocessor and returned in `depth_constants`.
- Performance Mode turns initialised uniforms into compile-time constants.
- A pass that samples a texture it renders to is reported as reading zero, as
  Direct3D 11 reads it.
- An untrusted effect never throws: every failure is a line in `errors`, and
  parsing runs on a dedicated 64 MiB stack.

## Host integration and legacy client folder

The current launcher ships the kit and runs the overlay; `PrismShadeEngine.dll`, the
kit's `dxgi.dll`, `PrismShade.addon`, `PrismShadeEngine.ini` and the shaders stay in the
kit beside `overlay.exe` (or `eurotrucks2.exe`). The launcher does **not** copy the
older `client\` folder beside `RobloxPlayerBeta.exe`. On the current path the client
receives only the mapped stub (`graphics_cache.dll`) that publishes colour and paired
depth; the overlay hosts the engine and menu. `Home` (or the key in
`PrismShadeEngine.ini`) opens the menu in the overlay.

`client\` is an older prebuilt direct-client folder kept for tests and reference
(`client\dxgi.dll`, `client\PrismShade.addon`, `client\PrismShadeEngine.ini`,
`client\PrismClientPreset.ini`, `client\prismshade-shaders\...`, `client\fonts\...`).
Copying it beside `RobloxPlayerBeta.exe` describes the earlier direct-client route,
not the current own-engine launcher/stub integration.

## Known limits

- The overlay menu uses the limited `prism::` compatibility layer
  (`windows/addon/MSCompat.cpp`): texture-variable enumeration/bindings, screenshots and
  the external PrismShade advanced overlay are not implemented; no ReShade add-on host
  or installed PrismShade is used.
- Manual post-FX frame generation with the own engine (`PrismShadeDrawFrameTo`) is covered
  by `prismshade_overlay_manual` offscreen; no live measurement of that 2026-12-19 path is
  recorded in this repository. It remains a 50/50 cross-fade capped at 2x, not motion
  compensation.
- Output scaling is sharpen-only at the game window's native size; the overlay swapchain
  is not grown.
- A texture source is decoded to RGBA8. Files that need RGBA16F/R32F precision
  sample the same eight-bit values.
- A multisampled depth buffer passed directly to the engine is not resolved; effects that
  read depth see the last non-multisampled source (the current client stub resolves MSAA
  depth into the shared ring before the overlay).
- Effects with a `[DEPTH]` replacement strategy rely on the host handing the engine a depth
  texture it can copy.
- Input-driven special uniforms are not wired to the input system yet; `save_screenshot`
  is a no-op in the compatibility layer.
- The engine settings report the default BGRA8/sRGB/8-bit macros to effects; the runtime
  does not switch `color_format`/`color_space`/`color_bit_depth` from an R10G10B10A2
  client target.

## Provenance

`third_party/reshadefx` is PrismShade's BSD-3-Clause front end (upstream `crosire/reshade`
revision `7bf9de8b33bc`), with the local hardening recorded in its `PATCHES.md`.
`effect_codegen_hlsl.cpp`, `effect_codegen_dxbc.cpp` and `com_ptr.hpp` come from the same
revision; the macOS build did not need them. The Windows edit to the vendored tree is the
lexer's float conversion, which uses `std::from_chars` on Windows because Visual C++ has no
`xlocale.h`; the non-Windows branch uses `strtof_l` in the C locale, as recorded in
`third_party/reshadefx/PATCHES.md`.

`third_party/stb` carries `stb_image.h` unchanged from `nothings/stb`
`28d546d5eb77`, with its licence and patch notes.
