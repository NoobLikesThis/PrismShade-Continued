# PrismShade add-on

`PrismShade.addon` is the Windows menu: the macOS overlay's simple view, drawn inside the
ReShade that the tester installs into `overlay.exe`. [ADR 0036](../../docs/adr/0036-the-windows-menu-is-a-reshade-add-on.md)
records why it is an add-on rather than a second interface in the overlay process.

| File | Responsibility |
| --- | --- |
| `MSMenuModel.{h,cpp}` | Which techniques the preset lists, which widget a uniform draws with, preset folder listing, the search filter and the empty notices. Portable and unit tested. |
| `MSMenuPrefs.{h,cpp}` | `PrismShade.ini` beside the add-on: accent, size, drag-as-slider. Portable and unit tested. |
| `MSReShadeWidgets.{h,cpp}` | ReShade's overlay widgets as the macOS overlay translates them, through public ImGui calls. |
| `MSMenu.{h,cpp}` | The window: Home, Settings and About, over `reshade::api::effect_runtime`. |
| `MSAddonEntry.cpp` | `AddonInit`, `AddonUninit` and the name exports ReShade reads. |
| `MSMenuImGui.h` | The one include of `imgui.h` and `reshade.hpp`, in the order ReShade requires. |
| `MSMenuIcons.h` | The Fork Awesome glyphs ReShade's font carries. |

The add-on compiles against `third_party/reshade-api/` and `third_party/imgui-docking/`
only. It needs the ReShade build with full add-on support: ReShade's regular build does not
load `.addon` files and says so in `ReShade.log`. Edits save to the current preset a second
after the last change, or at once with the Save button.

ReShade 6.8.0.2155 with full add-on support, installed for the kit's `overlay.exe` on
Windows 11 with an NVIDIA RTX 5060, loaded the add-on on 2026-10-13: `ReShade.log` recorded
`Loading add-on from '...\PrismShade.addon'`, `Registered add-on "PrismShade" v0.0.0.0 using
ReShade API version 20`, the add-on's own `PrismShade menu registered` line, and
`Unregistered add-on "PrismShade"` at exit. The `v0.0.0.0` is ReShade reading a version
resource the add-on does not carry. The tab's drawing, effect toggles, settings and preset
saving inside ReShade's window still await the tester's screenshot and log.

Out of scope here: the overlay process's own settings (hotkeys, frame pacing, depth views),
which need a bridge between the add-on and `overlay.exe`.
