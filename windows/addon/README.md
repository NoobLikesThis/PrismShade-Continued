# PrismShade add-on

> **Current version (2026-12-20, `new-engine` @ `060cb4e`).** `PrismShade.addon` is the
> own-engine in-overlay menu: the engine module (`PrismShadeEngine.dll` / kit `dxgi.dll`)
> loads it and calls the `PrismShadeMenu*` host exports; `windows/addon/MSCompat.cpp`
> implements the small `prism::` API the ported menu uses over `MSEffectRuntime`. It is
> not loaded by an installed PrismShade or ReShade. No external PrismShade advanced
> window exists on this path (`effect_runtime::open_overlay` returns false), and
> texture-variable enumeration/bindings and screenshots are stubbed. The paragraphs below
> about PrismShade 6.8.0 loading the add-on, the ReShade add-on API, the external depth
> host and the advanced view are the earlier history. See
> [docs/ARCHITECTURE-2026-12-19-new-engine.md](../../docs/ARCHITECTURE-2026-12-19-new-engine.md).

Current behaviour: uniform widgets follow the uniform's signedness (`as_int` for
signed, `as_uint` for unsigned); effect import writes atomically and is polled from
`draw_overlay`; shortcuts match the full key chord; and `MSMenuPrefs` owns the
`PrismShadeRealDepth` and `PrismShadeMeasuredFov` switches, seeded from the preset on load.

`PrismShade.addon` is the Windows menu: the ported macOS simple view drawn through the
own engine host in the overlay process. Older history: [ADR 0036](../../docs/adr/0036-the-windows-menu-is-a-reshade-add-on.md)
recorded the earlier ReShade add-on decision, and
[ADR 0037](../../docs/adr/0037-the-simple-view-is-the-add-ons-own-window.md) recorded the
simple view as its own window.

| File | Responsibility |
| --- | --- |
| `MSMenuModel.{h,cpp}` | Which techniques the preset lists, which widget a uniform draws with, preset folder listing, whether a file chosen for import is a preset and the name its copy takes, which preset a new presets folder loads, the Keybinds card's shortcuts and how a changed one stays in step with `PrismShadeEngine.ini`, removing a technique from the list and moving one in the render order, the search filter, the empty notices, the reader for PrismShade's string getters, the names of PrismShade's key chords, the frame rate meter, the graphics engines' load per process and the FPS readout's corner placement. Portable and unit tested. |
| `MSEffectFiles.{h,cpp}` | PrismShade's effect search paths and the `.fx` files in them, found as PrismShade finds them; the file names it loads from more than one folder and the copy of each to keep; moving the extra copies aside and back with a record of each move. Portable and unit tested. |
| `MSMenuPrefs.{h,cpp}` | `PrismShade.ini` beside the add-on: accent and whether it applies, tone, window opacity, corner roundness, size, drag-as-slider, compact rows, the chosen view, the window's position and size, the shortcuts chosen in the Keybinds card, the average FPS readout and its corner, and the overlay's frame rate limit. Portable and unit tested. |
| `MSWidgets.{h,cpp}` | PrismShade's overlay widgets as the macOS overlay translates them, through public ImGui calls. |
| `MSMenuTheme.{h,cpp}` | PrismShade's default style with the accent on every highlight, the palette roles, and the scope that pushes them over PrismShade's style for the window. |
| `MSMenuShell.{h,cpp}` | The window's shell: tonal backdrop and accent flare, tone surfaces, the logo mark and brand block, the top strip with its close bubble, vector navigation icons, the status chip, effect rows and their settings bubble, chips, pill switches, checklist/checkbox/chevron/slider/swatch vector controls, tonal cards, the Look card, shortcut, choice, folder and tool rows, the Activity stat tiles and graph, empty/loading states, the button and the FPS readout over the game, through ImGui's draw list. Every corner follows the roundness preference and every row the density. |
| `MSSystemStats.{h,cpp}` | Processor, graphics and memory load for the system, the game and the overlay, sampled once a second on a thread of its own while the Performance page asks. |
| `MSMenu.{h,cpp}` | The own-engine menu window (Effects/Home, Performance, Settings, About, optional DLSS 5), frame rates and overlay frame pacing, Import custom presets picker, Keybinds card, Folders/duplicates card, and overlay key takeover, over `prism::api::effect_runtime` (compatibility layer). |
| `MSMenuHost.{h,cpp}` | The current host contract and exports: `PrismShadeMenuInit`, `PrismShadeMenuRender`, `PrismShadeMenuShutdown`, `PrismShadeMenuReleaseTargets`, `PrismShadeMenuOpen`, `PrismShadeMenuToggle`; ImGui/Win32/DX11 setup, window-proc subclass and overlay hotkey. |
| `MSCompat.{h,cpp}` | The local `prism::` compatibility API over `MSEffectRuntime`, config file and log; texture-variable/screenshot/open-overlay hooks are stubbed. |
| `MSAddonVersion.rc.in` | The version resource CMake fills with the add-on version numbers. |
| `MSMenuImGui.h` | The one include of `imgui.h` and the compatibility headers (`MSImGui.h`), with `ImTextureID` as `ImU64`. |
| `MSMenuIcons.h` | The Fork Awesome glyphs the menu font carries. |

The add-on compiles against `third_party/imgui-docking/` and the local compatibility
layer only; `third_party/prism-api/` is not present in this tree and no installed
PrismShade or ReShade host is required. Config it reads includes `PrismShadeEngine.ini`
including `Session.ini` (snow comes from `Session.ini` `snow=1`; there is no `[SNOW]`
section). Edits save to the current preset a second
after the last change, or at once with the Save button.

The effect list follows PrismShade's render order, which the preset saves as its technique
sorting. Dragging an effect's name moves it as the pointer passes other rows, through
`reorder_techniques` as PrismShade's own list does, and the list scrolls when the pointer nears
the card's top or bottom; a drag never opens or closes the row. Right-clicking a name opens
its menu: turn it on or off, reset every setting of its effect file (behind a second step,
since it has no undo), move it up, down, to the top or to the bottom, and **Remove**. Removing
turns the effect off and takes it off the list; its settings stay in the preset, **Add effect**
brings it back, and the line under the search row offers Undo while it shows, finding the
effect again by file and technique name. **Remove effects that are off** does the same for
every listed effect that is off. Rows are told apart by effect file and technique name, so
two files' techniques of the same name keep their own state; a technique PrismShade loaded twice
from the same file name also adds its handle. Not yet checked on Windows.

PrismShade searches every folder below a search path ending in `**` and loads each `.fx` file it
meets, and a preset names techniques by file name (`FXAA@FXAA.fx`), so a file copied into the
shaders folder beside the pack folder it came from loads twice and both copies switch on
together: the effect runs twice and every reload compiles both. The tester's kit on 2026-10-14
held 215 such names, loose copies at the top of `Shaders` beside `SweetFX`, `CShade`, `PD80`
and the other pack folders. `MSEffectFiles` reads `EffectSearchPaths` and PrismShade's base path
through the add-on API and lists the names found more than once, matched exactly as PrismShade
matches them, so `cEnsor.fx` and `Censor.fx` stay two effects. When there are any, Home says so
above the preset and names the listed effects running twice, and **Keep one copy of each**
keeps the newest copy of each name (of copies written within two seconds of each other, the
deepest, which is a pack's own copy beside its headers), moves the others into
`Duplicate effects` beside PrismShade's base path, mirroring their folders, records every move in
its `moved.txt`, saves the preset and reloads the effects. Settings > Folders shows the same
state, **Put them back** returns every copy whose place is still free, and the record keeps
the rest. Nothing moves when the `Duplicate effects` folder would itself be searched.
`PrismShade.log` carries a `Duplicate effects:` line for each scan and move. Not yet checked on
Windows.

**Import custom presets** is the square plus button beside the preset picker. It opens
Explorer's file picker on a thread of its own, so the overlay keeps presenting, and owned by
the overlay's window, so it stays above that topmost window; it starts in Downloads until
Windows remembers the last folder. Each chosen `.ini` or `.txt` must read as a PrismShade preset
(a `Techniques` or `TechniqueSorting` key, or a section named after an `.fx` file), which
keeps `PrismShadeEngine.ini` and `PrismShade.ini` out. The copy goes into the folder the picker lists,
the current preset's, under its own name with `.ini`, or `name (2).ini` when a different
preset already has that name; a file there that already holds the same preset is reused. The
first preset imported is loaded, and a line under the preset row says what happened.
`PrismShade.log` carries a `Preset import:` line for the picker, each file and the load, which
is the control. The thread holds a reference to the add-on until it exits, so PrismShade
unloading the add-on with the picker open does not unmap its code. Not yet checked on
Windows.

PrismShade 6.8.0.2155 with full add-on support, installed for the kit's `overlay.exe` on
Windows 11 with an NVIDIA RTX 5060, loaded the add-on on 2026-10-13: `PrismShade.log` recorded
`Loading add-on from '...\PrismShade.addon'`, `Registered add-on "PrismShade" v0.0.0.0 using
PrismShade API version 20`, the add-on's own `PrismShade menu registered` line, and
`Unregistered add-on "PrismShade"` at exit. The `v0.0.0.0` is PrismShade reading a version
resource the add-on did not carry at the time; it now ships one. The tab then drew in PrismShade's window: preset picker,
Effects switch, the empty notice, two effects added from the list, and Settings with a live
accent and size. That first look showed every name one character short (`Deban`, `HD`) and
both effects without settings: PrismShade's string getters report the characters copied,
without the terminator, not the documented length with it, so the derived effect file name
matched no uniforms. `read_prism_string` follows the real contract and its unit test uses
a getter with the same copy semantics. Later the same day the simple view drew as its own
window on the overlay key: the rail with the logo, Home, Settings and About, the status chip
(`Engine on`, `1 effect on`), the preset row, search and Add effect, the effects card with
HDR's three sliders, the switches card, and Settings with the look, controls, keys and
folders cards, in Segoe UI after `PrismShadeEngine.ini named no font; set Segoe UI 15` in
`PrismShade.log`. The first look showed the overlay key as a bare backtick glyph and the GitHub
link drawn dim; the key is now named and the link is a button. Preset saving, the Simple
view tab's way back from PrismShade's window, and the look in game remain to check. The menu
then drew over a live Roblox session on the capture path, with the preset, its effects and
their settings; PrismShade's Add-ons page read `PrismShade 0.2.0.0` from the new version
resource, Home carried the no-depth notice, and switching Effects off and on through the
menu changed the game's image.

When the overlay captures the game's window, scene depth comes from the external depth
host ([ADR 0038](../../docs/adr/0038-windows-color-comes-from-window-capture.md)): a CPU
rasteriser splats the game's primitives into view-space metres and `overlay.exe` uploads
that buffer before PrismShade starts, so depth readers have a texture. When the host is not
running there is no depth and Home says so; that notice is not per effect:
PrismShade exposes a texture's annotations to add-ons but not its semantic, so the add-on
cannot see which effects read depth without matching texture names, which no contract
guarantees.

Settings has three sections. **Appearance** holds the light or dark theme, accent, window
opacity, text size, compact rows and drag-as-slider. Roundness adjusts window and control corners; Acrylic grain changes the pane texture,
and Animations controls eased toggle and hover transitions. **Keybinds** edits the overlay key, how the overlay
opens over the game, toggle effects, reload, previous and next preset, and screenshot:
click a field, press the new keys; Escape cancels, Backspace clears, and the overlay key cannot
be cleared. A shortcut used twice is flagged under both rows. **Folders** stacks **Local Files**
(the kit folder, read-only but selectable) and **Presets**, each with its path and a copy
button; typing another folder into the Presets box and pressing Enter loads the preset with
the current one's name there, else the first preset there, else a copy of the current preset.

PrismShade reads its keys when it starts and acts on those for the whole run, which no add-on
call changes. A key changed in the card is written to `PrismShadeEngine.ini` at once, so PrismShade uses
it from the next start, and until then the add-on handles it itself and refuses the old
overlay and effects keys through the `prism_open_overlay` and `prism_set_effects_state`
events. The old reload, preset and screenshot keys have no such event, and the card says
they keep working until the overlay restarts. PrismShade writes every key back from memory
whenever it saves its configuration, as on a preset switch; the add-on checks once a second
and writes its choice back, and takes up a key changed on PrismShade's own Settings page. The
chosen keys are also kept in `PrismShade.ini` under `[Keys]` and applied on the next start.

Over the game, opening takes one key or one click. The overlay window lets clicks through to
Roblox until its input switch is on, and that switch belongs to `overlay.exe`: it registers
the switch's chord as hotkey `OverlayInputHotkey` only while it is shown, so the key reaches
other programs while the game is not in front, and it takes the `OverlayMessage` the
add-on posts (both in `platform/MSWindowsHost.h.in`): a new chord, or input on or off. With
**Open the overlay with** set to **Keybind**, the add-on sends the overlay key as that chord;
set to **Button**, it sends none and draws the PrismShade button (the logo, name and line on
a small plate) over the game. ImGui draws the button, and since the overlay lets
clicks through, a window of the same size at an alpha of 1 in 255 sits on top of it to take
the click, which asks for input on; dragging it moves it, and its place is kept in
`PrismShade.ini` as shares of the free space. The view follows the input switch each frame,
read from the overlay window's styles: input on opens the chosen view, input off closes it,
and a view closed from inside (Escape, the close bubble, PrismShade's key) asks for input off.
The setup preview has no input switch and keeps PrismShade's overlay key alone. An earlier
build's separate `KeyOverlayInput` becomes the overlay key when that was never chosen.
The default overlay key is Shift+F8 when no key has been chosen.
PrismShade's log carries a `Keybinds:` line for each change, and the overlay log an `INPUT
chord` line for each chord it receives.

**Activity** is the second tab. **Frame rate** shows Roblox's rate and the overlay's, each
the frames of the last second with the time a frame takes and the last 30 seconds as a line.
Roblox's rate is the frames `overlay.exe` takes from the window capture: nothing runs inside
Roblox, so frames Roblox drew between two of Windows' compositions never reach the overlay,
and the rate reads at most the display's refresh, which the card names. The add-on asks the
overlay window once for the address of its `OverlayFrameCounters` (an `OverlayMessage` with
`OverlayCounters`; both run in the same process) and reads its captured frame count each
frame; the overlay's own rate is the add-on's `prism_overlay` calls. **Show average FPS over
the game** draws both rates on a small plate in the chosen corner (a top corner clears
Roblox's top bar), and beside the simple window when that is open on the left. **Overlay frame
rate** limits how often the overlay draws: **Display** draws each captured frame as it arrives
and once per refresh while none does, **Match Roblox** only when a new captured frame arrived
(at least ten times a second while the game is still), and **Custom** at most the chosen rate,
20 to 360 FPS, skipping frames rather than showing any late. The add-on posts the choice as
`OverlayFramePacing`, the mode in the low eight bits and the rate above them, whenever it
changes; `overlay/README.md` describes how the overlay paces its draws. Roblox's own rate is
not limited. **System** shows processor, graphics, graphics memory and memory use with the
share Roblox and the overlay take, sampled once a second while the page is open: processor
time from `GetSystemTimes` and each process's times, the graphics engines' load from the `GPU
Engine` counters (each process's engines summed per kind, the busiest kind counting),
dedicated graphics memory in use from the `GPU Adapter Memory` counters against the adapter's
size, and memory from `GlobalMemoryStatusEx` and each process's working set. A value that
could not be read shows as `--`. Not yet checked on Windows.

**Performance mode** compiles every effect with the values its preset file holds built in as
constants, so the compiler drops the work behind options that are off and effects run faster;
the settings cannot change until it is off again, and the effect rows say so instead of listing
them. It is the Performance mode switch below the effect list. PrismShade reads its whole configuration again whenever an add-on writes to it through the
runtime (`PrismShadeSetConfigValue` calls `load_config`, as in 6.8.0), the step its own Reload
button takes, so the switch saves the preset, writes `PerformanceMode` and asks for a reload of
every effect, and `PrismShade.log` records the change. Effects over UI has
no Windows counterpart, since the overlay draws after Roblox's UI. Out of scope here: the
overlay process's other settings (frame pacing, depth views) and recording, which need a
bridge between the add-on and `overlay.exe`. The settings cards, keybinds and folders have not
yet been checked on Windows.

## Floating menu and full effect library

[ADR 0041](../../docs/adr/0041-windows-menu-floats-and-browses-the-installed-effect-library.md)
supersedes the pinned sidebar layout. Drag the top strip to place the menu anywhere inside
the game viewport; resize its edges to change its dimensions. Position and size persist in
`PrismShade.ini` and stay within the viewport after resolution changes.

Historical: the add-on used to disable PrismShade's disabled-effect load skipping at
startup. Current after 2026-12-14 performance fix pass: `SkipLoadingDisabledEffects=1`
is the default, so startup compiles only the active effects (1-8 live effects in
~1-2 s, instead of 653 in 74 s). Home shows an explicit
**Load installed effect library** control while skip-loading is active; it writes
`SkipLoadingDisabledEffects=0` through the runtime config and calls
`reload_effect_next_frame(nullptr)`. Once loaded, the **All effects** checkbox beside
the search field shows every technique PrismShade loaded: the preset's effects first,
then the rest in PrismShade's render order, dimmed until switched on, timed techniques
and depth effects included. Hidden helpers show dimmed and off; their effect controls
them. This does not install every third-party shader: use Advanced view to configure
shader folders and inspect compilation failures, then reload.

Current config reads and handoff: the add-on reads PrismShade's presented config
including `Session.ini` snow (`snow=1`) where it mirrors
PrismShade state, and the overlay's depth handoff for the client-colour path is paired
depth only rather than a live shared-depth fallback (`outputDepthSrv_` is written by
the final pass from paired depth; the draw binds `pairedDepthSrv_` regardless of legacy
shared-depth readiness). On the capture fallback, scene depth still comes from the
external depth host before PrismShade starts, as described below. PrismShade's default
screenshot key is PrintScreen, and the host fixes `[SCREENSHOT] SavePath` in
`PrismShadeEngine.ini` (the previously ignored `ScreenshotPath` key).

Performance notes (2026-12-14 pass): the effect list is O(n) with precomputed
order/index/copy/listed maps in cached `FrameData` and uses `ImGuiListClipper` for
collapsed rows (expanded rows switch to the unclipped path). Uniform definitions cache
for 250 ms and invalidate on reload/preset change; duplicate scans run on a worker
thread joined at shutdown (the worker wraps its scan in try/catch so a filesystem
failure ends the scan without terminating the overlay); `current_preset_path` caches
500 ms and `dlss5_installed` caches 1 s; `MSEffectFiles` duplicate/scan uses hash
sets/maps; `bind_overlay_depth` caches the last shared-depth view binding and resets
on reload/absent view. Live check: 7 startup effects compiled in ~1 s, error123,
missing textures and font errors 0, font is Jua from `fonts\Jua-Latin.ttf` (Segoe UI
fallback); menu GPU overlay ~28-30% versus ~41% before.

The status area reads the host's live `OverlayDepth` status. The pane shows a short depth
caption, and the status tooltip carries the full notice; narrow windows retain that tooltip.
Capture reports unavailable, fresh hook readback reports an unvalidated candidate, and setup
reports a synthetic test pattern. The current host never emits the reserved validated-depth
state. Depth effects remain in the library regardless of that state.

### Reference Fluent layout

[ADR 0043](../../docs/adr/0043-windows-menu-follows-the-light-and-dark-fluent-reference.md)
supersedes ADR 0042's icon strip. A wide window has a text navigation pane and a content
area; a narrow window uses text pivots above the page. Drag the title strip and resize the
window edges. Plain effect rows keep independent expand and enable controls, shader names
when space permits, drag reordering and context actions. The effect list scrolls independently
of its master Effects and Performance mode switches. Status and Advanced stay in the pane
or the narrow footer.

Appearance offers a four-theme combo (Light, Charcoal, Midnight, Black; Charcoal default),
accent tiles and a custom color picker, opacity, text size and Compact rows; existing
saved dark tone values retain their meanings. The pane uses tonal tint, with no scene
blur or extra render target. Action icons use PrismShade's Fork Awesome glyphs; navigation
and shell controls draw vector icons, so no Material Symbols font file is added. The
native prototype uses the same shell with sample data and an upstream Fork Awesome font.
Live appearance and persistence inside PrismShade on Windows still require tester controls.

### In-game menu restyle (2026-12-14)

The in-game shell was restyled using a friend's standalone PrismShade menu
(`PrismShade-GUI-X11-Windows`) as the visual reference: Material tonal backdrop and
accent flare, logo mark and brand block, rail vector icons with the two-line status chip,
tonal cards, vector chevrons/checks/sliders/swatches, the preset-bar layout fix, stat
tiles with history graph, About and DLSS cards, light-theme fixes, and empty/loading
states. All existing pages were kept (Effects, Statistics, Settings, About, plus DLSS 5
only when the feeder is installed), along with the performance fixes above (clipper,
caches, async duplicate scan, on-demand library load). Not ported: Material Symbols font
files (still PrismShade's font atlas with Jua from `PrismShadeEngine.ini` and Segoe UI fallback, Fork
Awesome glyphs plus shell-drawn vector icons), the reference's first-run walkthrough and
background-image support. The custom accent remains fixed swatches plus the ImGui color
picker rather than a seed-derived full scheme.


### Rounded acrylic details

[ADR 0044](../../docs/adr/0044-rounded-fluent-controls-use-cached-acrylic-grain.md) restores
adjustable roundness and adds static acrylic grain to the navigation pane only. The main
content and the game backdrop stay clean. `MSMenuGrain.h` generates a deterministic 64 by 64
RGBA tile; the add-on uploads its 16 KiB resource once per D3D11 effect runtime and releases
it when that runtime is destroyed. Failed texture creation leaves grain off and logs why.
There are no scene copies, blur passes, per-frame texture uploads or animated noise.

Settings exposes Roundness, Acrylic grain and Animations. Turning animations off makes
switches and hover/selection states update immediately. Grain strength zero skips its draw
commands. Both preferences survive normal save/load. Runtime texture lifetime, GPU timings
and PrismShade appearance on Windows remain tester controls.
