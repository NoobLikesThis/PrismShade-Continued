# PrismShade in-game menu add-on

`PrismShade.addon` is the in-game Dear ImGui menu. It is loaded inside the overlay process
by the edge engine module (`PrismShadeEngine.dll` / kit `dxgi.dll`) and draws the menu on
the overlay window. It does not depend on an installed ReShade or an external PrismShade
runtime.

## Files

| File | Responsibility |
| --- | --- |
| `MSMenu.cpp`, `MSMenu.h` | Menu pages, effect cards, presets, performance/depth controls |
| `MSMenuHost.cpp`, `MSMenuHost.h` | Engine-host callbacks and menu lifecycle |
| `MSCompat.cpp`, `MSCompat.h` | `prism::` compatibility layer over `MSEffectRuntime` |
| `MSMenuPrefs.cpp`, `MSMenuPrefs.h` | Persistent menu preferences (`PrismShade.ini`) |
| `MSMenuModel.cpp`, `MSMenuModel.h` | Host-independent effect/model helpers |
| `MSMenuTheme.cpp`, `MSMenuShell.cpp`, `MSMenuIcons.h` | Theme, layout shell and icon glyphs |
| `MSWidgets.cpp`, `MSWidgets.h` | Controls, including double-click exact numeric entry |
| `MSEffectFiles.cpp`, `MSEffectFiles.h` | Effect import/list helpers |
| `MSSystemStats.cpp`, `MSSystemStats.h` | Runtime stats shown in the menu |
| `MSMaterialColor.cpp`, `MSMaterialColor.h` | Theme/material colour helpers |
| `tests/MSMenuHostTest.cpp` | Offscreen menu host test |

## Behavior

- Opened with the **`Home`** key. `Ctrl+Home` toggles overlay input.
- Effects can be expanded, configured, toggled, searched, added from the installed
  library and reloaded without restarting the session.
- Sliders and drag controls accept a double-click for exact numeric input.
- Preferences (upscale mode, frame generation, Under-UI/Over-UI, ray tracing, theme,
  Real Distances, measured FOV) are persisted to `%LOCALAPPDATA%\PrismShade\PrismShade.ini`.
- The host provides uniform changes immediately to the running engine; preset saves write
  atomically.

## Tests

`menu_host_offscreen` (built from `tests/MSMenuHostTest.cpp`) loads the built
`PrismShade.addon` and the engine runtime offscreen and exercises effect loading, presets
and menu host callbacks.
