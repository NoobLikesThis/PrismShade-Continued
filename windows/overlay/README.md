# Overlay host and rendering pipeline

`windows/overlay/` builds `overlay.exe` (or `eurotrucks2.exe` in the NVIDIA-named kit). It
is the process that imports the client colour/depth pair, runs the effect engine and draws
the menu.

## What the overlay does

- Reads the bridge page (`windows/bridge/MSBridgeLayout.h`) and imports the paired colour
  and depth shared textures from the mapped client stub.
- Runs Under-UI grading by default: grades the pre-UI scene composite and returns it to the
  stub before Roblox draws its UI. The menu's **Over UI** switch uses the full-frame path.
- Hosts `PrismShadeEngine.dll` / `dxgi.dll` and `PrismShade.addon` to run effects and draw
  the menu (`Home` toggles; `Ctrl+Home` toggles input).
- Optionally uses the D3D12 interop presenter for DLSS/FSR upscaling and frame generation
  when the vendor runtime DLLs are present, and for hardware DXR ray tracing.
- Provides a window-capture fallback colour source (Windows Graphics Capture / Desktop
  Duplication) when the bridge colour path is unavailable.
- Records H.264 video with NVENC and full-resolution depth sidecars; the offline
  `prismshade-render.exe` re-renders takes with optional 2x–4x frame interpolation.

## Key files

| File | Responsibility |
| --- | --- |
| `MSWindowsOverlay.cpp` | Win32 entry, session startup, bridge attach and frame loop |
| `MSOverlayFeed.*` | Bridge-page polling, colour/depth import and Under-UI service |
| `MSOverlayRender.*` | D3D11 render targets, engine post-FX chain, Under-UI scene worker |
| `MSInteropPresenter.*` | D3D11/D3D12 shared-texture interop for upscaling/frame generation/RT |
| `MSFrameGenBackend.*` | Optional NVIDIA Streamline (DLSS-G/DLAA) and AMD FidelityFX FSR 3.1 backends |
| `MSMotionVectors.*` | Depth-based motion-vector generation for upscaling |
| `MSRayTracing.*` + `shaders/MSRayTracing.hlsl` + `MSRayTracingDxil.h` | Hardware DXR 1.1 ray-traced reflections/GI |
| `MSWeatherSystem.*` | Custom weather/skybox system |
| `MSNeuralRendering.*` | Optional neural rendering path |
| `MSRecorder.*` | NVENC H.264 recording and depth sidecars |
| `MSOverlayWindow.*`, `MSWindowCapture.*`, `MSDesktopCapture.*` | Window management and capture fallback |
| `MSOverlayCapture.*`, `MSInputShortcut.*`, `MSFramePacer.*` | Capture helpers, hotkeys and pacing |

## Window behavior

The overlay window is layered, no-activate and click-through by default. It follows the
client's window bounds, hides on focus loss or when colour/depth is stale, and requests
input only when the menu or `Ctrl+Home` enables editing.

## Optional vendor runtimes

DLSS/FSR backend DLLs are loaded from `<kit>\prismshade-framegen\` or
`%LOCALAPPDATA%\PrismShade\prismshade-framegen\`. When absent, the overlay continues with
standard effects and reports the backends as unavailable. See
[../../prismshade-framegen/README.md](../../prismshade-framegen/README.md).

## Tests

`prismshade_overlay_manual`, `prismshade_interop_bridge`, `prismshade_framegen_backend`,
`prismshade_motion_vectors`, `prismshade_hardware_raytracing`,
`prismshade_underui_raytracing`, `prismshade_weather_system` and
`prismshade_render_paths` cover this folder. See [../TESTING.md](../TESTING.md).
