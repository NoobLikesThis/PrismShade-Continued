# PrismShade add-on

`PrismShade.addon` is the Windows menu: the macOS overlay's simple view as the add-on's own
window, drawn through the ReShade that the tester installs into `overlay.exe`, with ReShade's
own window as the advanced view. [ADR 0036](../../docs/adr/0036-the-windows-menu-is-a-reshade-add-on.md)
records why it is an add-on rather than a second interface in the overlay process, and
[ADR 0037](../../docs/adr/0037-the-simple-view-is-the-add-ons-own-window.md) why the simple
view is a window of its own rather than a tab in ReShade's.

| File | Responsibility |
| --- | --- |
| `MSMenuModel.{h,cpp}` | Which techniques the preset lists, which widget a uniform draws with, preset folder listing, the search filter, the empty notices, the reader for ReShade's string getters and the names of ReShade's key chords. Portable and unit tested. |
| `MSMenuPrefs.{h,cpp}` | `PrismShade.ini` beside the add-on: accent and whether it applies, tone, window opacity, size, drag-as-slider, the chosen view and the window width. Portable and unit tested. |
| `MSReShadeWidgets.{h,cpp}` | ReShade's overlay widgets as the macOS overlay translates them, through public ImGui calls. |
| `MSMenuTheme.{h,cpp}` | ReShade's default style with the accent on every highlight, the palette roles, and the scope that pushes them over ReShade's style for the window. |
| `MSMenuShell.{h,cpp}` | The macOS shell: tone surfaces, the logo mark, rail buttons, status chip, page header, cards, pill switches and the look card, through ImGui's draw list. |
| `MSMenu.{h,cpp}` | The simple window (rail, Home, Settings, About), the Simple view tab in ReShade's window, and the overlay key takeover, over `reshade::api::effect_runtime`. |
| `MSAddonEntry.cpp` | `AddonInit`, `AddonUninit`, the events and overlay the add-on registers, the font and tutorial defaults, and the name exports ReShade reads. |
| `MSAddonVersion.rc.in` | The version resource ReShade shows beside the add-on's name; CMake fills its numbers. |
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
resource the add-on did not carry at the time; it now ships one. The tab then drew in ReShade's window: preset picker,
Effects switch, the empty notice, two effects added from the list, and Settings with a live
accent and size. That first look showed every name one character short (`Deban`, `HD`) and
both effects without settings: ReShade's string getters report the characters copied,
without the terminator, not the documented length with it, so the derived effect file name
matched no uniforms. `read_reshade_string` follows the real contract and its unit test uses
a getter with the same copy semantics. Later the same day the simple view drew as its own
window on the overlay key: the rail with the logo, Home, Settings and About, the status chip
(`Engine on`, `1 effect on`), the preset row, search and Add effect, the effects card with
HDR's three sliders, the switches card, and Settings with the look, controls, keys and
folders cards, in Segoe UI after `ReShade.ini named no font; set Segoe UI 15` in
`ReShade.log`. The first look showed the overlay key as a bare backtick glyph and the GitHub
link drawn dim; the key is now named and the link is a button. Preset saving, the Simple
view tab's way back from ReShade's window, and the look in game remain to check. The menu
then drew over a live Roblox session on the capture path, with the preset, its effects and
their settings; ReShade's Add-ons page read `PrismShade 0.2.0.0` from the new version
resource, Home carried the no-depth notice, and switching Effects off and on through the
menu changed the game's image.

When the overlay captures the game's window there is no scene depth
([ADR 0038](../../docs/adr/0038-windows-color-comes-from-window-capture.md)), and
`overlay.exe` says so by setting `PRISMSHADE_DEPTH=none` before ReShade starts; Home then
carries one line explaining that depth readers draw nothing. The notice is not per effect:
ReShade exposes a texture's annotations to add-ons but not its semantic, so the add-on
cannot see which effects read depth without matching texture names, which no contract
guarantees.

Performance mode and ReShade's key bindings are shown from ReShade's configuration and
changed in the advanced view: ReShade reads them when it starts and on its own Reload, which
no add-on call runs. Effects over UI has no Windows counterpart, since the overlay draws
after Roblox's UI. Out of scope here: the overlay process's own settings (hotkeys, frame
pacing, depth views) and recording, which need a bridge between the add-on and `overlay.exe`.
