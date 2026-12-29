# PrismShade Direct3D 11 effect engine

`windows/engine/` is the standalone `prismfx` static library and its test hosts. It compiles
ReShade-style `.fx` files in memory, reflects techniques/uniforms/textures, builds D3D11
resources and runs enabled techniques on the colour/depth pair supplied by the overlay. It
is linked into `PrismShadeDxgiProxy` (staged as `dxgi.dll` / `PrismShadeEngine.dll`) and
hosted by the overlay through `windows/proxy/MSProxyEffects.cpp`.

## Pipeline

```text
.fx
  -> preprocessor (includes, macros, BUFFER_*/RESHADE_* constants)
  -> parser + reflection module (uniforms, textures, samplers, passes)
  -> DXBC code generator (HLSL via D3DCompile, shader model 5.0)
  -> D3D11 resources, samplers, constant buffers, blend/stencil state
  -> presets: enabled techniques, ordering, uniform values
  -> techniques run against the game colour and depth
```

The compiler applies compatibility patches in memory at compile time; downloaded effect
files on disk are left untouched. ReShade is not installed or required.

## Layout

- `MSEffectCompiler.*` — preprocessor, parser, reflection and DXBC generation.
- `MSEffectRuntime.*` — compiled effect library, presets, uniform/texture management and
  per-frame technique execution.
- `MSEffectPatch.*`, `patches/` — in-memory shader compatibility patches (for example
  `qUINT_ssr.fx.patch`).
- `MSSteady.*` — temporal smoothing for steady effects.
- `MSImage.*`, LUT loading — image/texture decoding including `.cube` / ReShade PNG LUTs.
- `MSNeuralRendering.*` — optional neural post-processing path.
- `tests/` — offscreen runtime, alignment, steady and ray tracing tests.
- `tools/` — standalone compiler/test helpers.

## Build and test

```powershell
cmake -S windows/engine -B out/engine-build -DBUILD_TESTING=ON
cmake --build out/engine-build --config Release --parallel
ctest --test-dir out/engine-build -C Release --output-on-failure
```

Tests include `fx_compile_sample`, `fx_runtime_offscreen`, `fx_alignment`,
`prismshade_steady` and `fx_raytracing`.

## Depth semantics

- Roblox depth is reversed-Z: `RESHADE_DEPTH_INPUT_IS_REVERSED=1` by default in the shipped
  config.
- Effects can read raw depth or linearized depth; `prismshade_depth = "raw"` /
  `"linear"` annotations select the expected depth form.
- Real Distances and measured-FOV helpers feed effects that declare depth linearization or
  FOV uniforms (`SSR_FIELD_OF_VIEW`, `VERTICAL_FOV`).

See [../../docs/UNDER-UI-FX-DEV-NOTES.md](../../docs/UNDER-UI-FX-DEV-NOTES.md) for the
Under-UI contract and depth troubleshooting, and
[../../docs/WINDOWS-RAYTRACING.md](../../docs/WINDOWS-RAYTRACING.md) for the DXR path.
