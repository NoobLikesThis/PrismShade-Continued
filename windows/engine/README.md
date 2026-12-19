# PrismShade Direct3D 11 effect engine

The Windows engine that replaces the PrismShade runtime with our own. It compiles
PrismShade FX files, keeps PrismShade's reflection and preset values, builds them into
Direct3D 11 resources, and runs the enabled techniques on the frame the host
supplies. The injector, the overlay and the launcher are out of scope here: the
engine is a static library plus two test hosts until the present path is wired
to it.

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

The client delivery is `dxgi.dll` (the proxy) plus `PrismShade.addon` (the menu).
The proxy hooks the game's swap chain, runs the engine on the presented frame,
then lets the addon draw its ImGui menu into the same back buffer. Neither file
imports PrismShade.

```cpp
MSEffectRuntime runtime;
runtime.initialize(device, context);
runtime.load_settings_ini(L"%LOCALAPPDATA%\\PrismShade\\PrismShadeEngine.ini"); // optional
runtime.load_preset(L"%LOCALAPPDATA%\\PrismShade\\presets\\default.ini"); // optional
runtime.load_effects(width, height);
// once per present, after the frame is drawn:
runtime.render(color_texture, depth_texture, seconds_since_start, delta_seconds, frame_index);
```

`load_effects` is called lazily by `render` when the size changes, so a host
that never calls it still gets the current frame size. `render` copies the
presented texture once, so every pass samples the pre-effect image as PrismShade
does.

`load_settings_ini` reads the PrismShade keys the client already writes:

| Key | Effect |
|---|---|
| `[GENERAL] EffectSearchPaths` | folders scanned for `.fx`, `**` accepted |
| `[GENERAL] TextureSearchPaths` | folders searched for texture sources |
| `[GENERAL] PresetPath` | preset loaded before the first frame |
| `[GENERAL] PreprocessorDefinitions` | macros handed to every effect |
| `[GENERAL] PerformanceMode` | initialised uniforms become constants |

Presets use PrismShade's format: `Techniques=Name@File.fx,...`,
`TechniqueSorting=...`, and one section per effect with its uniform values.

## Layout

| Path | Role |
|---|---|
| `MSEffectCompiler.h/.cpp` | preprocess, parse, reflect, generate DXBC |
| `MSEffectRuntime.h/.cpp` | device resources, uniforms, passes, presets, techniques |
| `MSEffectIni.h/.cpp` | PrismShadeEngine.ini and preset reader/writer |
| `MSImage.h/.cpp` | stb_image decode to RGBA8 for texture sources |
| `tools/MSFxCompile.cpp` | host-free compiler and report tool |
| `tests/MSRuntimeTest.cpp` | offscreen runtime positive control |
| `tests/MSAlignmentTest.cpp` | colour/depth pairing, sRGB, macros, stencil and shared-texture probes |
| `tests/effects/` | test effects, include and PPM texture |
| `tests/alignment/` | effects used by the alignment probes |
| `../../third_party/prismfx/` | vendored PrismShade FX front end plus the DXBC generator |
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
  a multisampled depth buffer is not handed to effects).
- The context state the engine touches is captured before the first technique
  and restored after the last: render targets, depth view, viewports, scissor
  rects, blend and depth-stencil state, rasterizer, input layout, topology,
  shaders, constant buffers, shader resources, samplers and compute UAVs.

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

## Client install

Copy the contents of `client\` beside `RobloxPlayerBeta.exe` in the Roblox
version folder:

```
dxgi.dll                 the proxy, engine and present hook
PrismShade.addon         the menu DLL
PrismShadeEngine.ini              engine configuration (search paths, preset, key)
PrismClientPreset.ini    the preset the menu edits
prismshade-shaders\         effects and headers
fonts\                   the menu's icon font
```

The proxy loads `PrismShade.addon` from its own folder and starts the engine on
the first presented frame. `Home` (or the key in `PrismShadeEngine.ini`) opens the menu.

## Known limits to close before PrismShade leaves the build

- The external overlay process still loads its own PrismShade for DLSS feed and its
  old menu; the in-client path below no longer does.
- A texture source is decoded to RGBA8. Files that need RGBA16F/R32F precision
  sample the same eight-bit values.
- A multisampled depth buffer is not resolved; effects that read depth see the
  last non-multisampled source.
- Effects with a `[DEPTH]` replacement strategy (PrismShade's `DepthCopyBeforeClears`
  path) rely on the host handing the engine a depth texture it can copy.
- Input-driven special uniforms are not wired to the input system yet.
- Screenshot timing (`screenshot`) is a host-set flag, not connected to the
  capture code.

## Provenance

`third_party/prismfx` is PrismShade's BSD-3-Clause front end at revision
`7bf9de8b33bc`, with the local hardening recorded in its `PATCHES.md`.
`effect_codegen_hlsl.cpp`, `effect_codegen_dxbc.cpp` and `com_ptr.hpp` come from
the same revision; the macOS build did not need them. The Windows edit to the
vendored tree is the lexer's float conversion, which uses `std::from_chars`
because MSVC has no `xlocale.h`.

`third_party/stb` carries `stb_image.h` unchanged from `nothings/stb`
`28d546d5eb77`, with its licence and patch notes.
