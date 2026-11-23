# Audit 05 — Add-on menu: effect list, library Load, preset save/export, settings

Read-only audit of `windows/addon/*.cpp` and `*.h`. Nothing was edited or built.
Every finding names the file and line it sits on.

## Scope reviewed

| File | Lines | Role |
|---|---|---|
| `MSMenu.cpp` | 3962 | the whole menu: preset row, effect list, library, settings, keybinds, prefs save |
| `MSMenuModel.cpp/.h` | 812 / 378 | `EffectList`, `preset_files`, `import_target`, `preset_for_folder`, `plan_widget` |
| `MSMenuPrefs.cpp/.h` | 363 / 105 | `Prefs`, parse/serialize/save, `fit_menu_window` |
| `MSEffectFiles.cpp/.h` | 356 / 66 | search paths, duplicate scan, set-aside moves |
| `MSMenuShell.cpp/.h` | 1085 / 155 | widgets, pane, path row, list row |
| `MSAddonEntry.cpp` | 355 | event registration (`reshade_overlay`, `reshade_open_overlay`, init/shutdown) |
| `MSReShadeWidgets.*`, `MSMenuTheme.*`, `MSImGui.h` | 480 / 150 | consulted where the menu calls them |

Callers outside the folder consulted: `windows/controller/MSWindowsController.cpp:190-358`
(the other writer of `loaded-effects.txt` and of the `Shaders\User` mirror).

Method: full read of the effect-list, library, preset and prefs paths; targeted read of
the settings page, keybind sync, window draw and init/shutdown. Nothing compiled, nothing
run.

---

## Ranked findings

| # | Sev | Area | One line |
|---|---|---|---|
| P1 | High | Save as | Saving over an existing name loads that file first, then writes it back: the edits are lost |
| P2 | High | Reload | Preset switch, arrows, Reload, folder change and import all bypass `save_before_reload`; edits age < 1 s are discarded |
| P3 | High | Export | `export_preset` creates a shell dialog with no COM init on the draw thread; the failure is swallowed |
| P4 | High | Preset list | Every `.ini` is listed as a preset, including `ReShade.ini` and `PrismShade.ini` |
| L1 | High | Library Load | Load writes to the search root, the controller re-links the same file into `Shaders\User`: a duplicate every restart |
| L2 | High | Library Load | The `Community` copy branch copies to a parent that is never created; shallow paths fail outright |
| I1 | High | ImGui state | One static `FrameData` cache shared by every `effect_runtime`: foreign handles reach `set_technique_state` |
| C1 | High | Threading | The effect picker thread publishes a `std::vector` and two flags with no atomic and no barrier |
| L3 | Med | Library Load | `overwrite_existing` silently replaces a working file in the live path |
| L4 | Med | Import .fx | Copies into the one destination the Load path's own comment says ReShade ignores |
| L5 | Med | Library Load | `pending_effect` never expires; a failed compile force-enables a later same-named effect |
| P5 | Med | Preset load | Folder change and preset import skip `mirror_preset_effects`, so their techniques never resolve |
| S1 | Med | Prefs | `save_prefs` truncates in place: a crash mid-write loses the whole settings file |
| S2 | Med | Shutdown | `shutdown` flushes prefs but never a dirty preset |
| S3 | Med | Prefs | `initialize` forces `simple_view` on every launch and does not persist the `pass_order_log` reset |
| I2 | Med | Keybinds | `keys.synced` latches on the first runtime; if that is the setup preview, `game_window` never latches |
| E1 | Med | Effect list | Removing a mixed selection says "effects that were off" |
| E2 | Med | Effect list | `EffectList` keeps tag ids across a reload; the remove/restore set silently resets |
| I3 | Med | Uniforms | Matrices larger than 4×4 are clamped to 4×4: wrong widget, wrong values written |
| P6 | Low | Save as | No feedback when the write fails; the modal closes anyway |
| P7 | Low | Export | The dialog runs on the render thread and blocks presentation |
| P8 | Low | Save as | Empty preset path writes the new preset into the process working directory |
| I4 | Low | ImGui | `preset_save_open` is written and never read |
| I5 | Low | ImGui | Tooltips on disabled list rows never show (`AllowWhenDisabled` missing) |
| L6 | Low | Library | Rescan walks two trees on the render thread every 5 s, up to 400 rows drawn |
| L7 | Low | Library | An effect that compiles to zero techniques stays in the library forever |
| H1 | Low | Module ref | `GetModuleHandleExW(FROM_ADDRESS)` is given string data, not a function address |
| D1 | Low | Layout | Duplicate `SameLine()` in `draw_home`; window size is persisted from the drawn size, so it never re-defaults |

---

## P1 — Save-as over an existing name loses the current state (High)

`MSMenu.cpp:946-974`

```cpp
965: const fs::path current = fs::u8path(current_preset_path(runtime));
966: const fs::path folder = current.parent_path();
967: const fs::path target = folder / fs::u8path(clean + ".ini");
968:
969: runtime->set_current_preset_path(target.u8string().c_str());
970: runtime->save_current_preset();
```

`set_current_preset_path` loads the preset it names — the add-on relies on exactly that
in two places: `preset_picker` (`:838-839`) sets the path and then asks for a reload to get
a "full reload", and `add_library_effect` (`:4247-4254`) re-selects the *current* preset to
force a rescan. So when `target` already exists:

1. the path is set to an existing preset,
2. ReShade loads it, replacing every uniform value in memory with that file's,
3. `save_current_preset` writes those values straight back.

The names are not checked for existence, and the only guard on the name is a filter for
`\/:*?"<>|` (`:959-963`). "Save as" onto a name that already exists therefore discards the
work the user was saving, with no dialog and no notice.

Fix: refuse when `fs::exists(target)` and it is not the current file. A confirm dialog is
the friendly version; a refusal notice is the correct minimum. If overwrite is wanted,
copy the current preset into a temp file, set the path, and replace — never load the
target before saving.

Also at `:966`: with no preset loaded, `current` is empty, `parent_path()` is empty and
`target` is a *relative* `"name.ini"` — the process working directory, i.e. the game's
folder. Fall back to `state().addon_directory` and `create_directories` it.

---

## P2 — Every reload path skips the save it has a helper for (High)

`save_before_reload` exists and is correct:

```cpp
// MSMenu.cpp:2112-2120
if (menu.preset_dirty) {
   runtime->save_current_preset();
   menu.preset_dirty = false;
}
```

It is called from exactly three places: `set_performance_mode` (`:2128`),
`keep_one_copy` (`:2205`) and `put_duplicates_back` (`:2224`). The paths that re-read the
preset file do not call it:

| Path | Line | What it does |
|---|---|---|
| preset picker selection | `:836-841` | `set_current_preset_path` + reload |
| `step_preset` (arrows) | `:938-941` | `mirror_preset_effects` + set path + reload |
| Reload button (`MS_ICON_REFRESH`) | `:1639-1642` | `reload_effect_next_frame` |
| "Reload effects" (Home) | `:2387` | `reload_effect_next_frame` |
| folder change, preset-file branch | `:3165-3170` | `switch_to_preset` |
| folder change, copy branch | `:3193-3202` | save, copy, set path |
| preset import | `:1496-1497` | set path, clear dirty |

`save_preset_when_settled` waits `kPresetSaveDelaySeconds = 1.0` and `IsAnyItemActive()`
(`:561-571`). Any of the above pressed within a second of a slider or toggle — the common
case when an effect looks wrong and the user switches preset — writes the *old* file over
the in-memory values and the edit is gone with no trace.

Fix: call `save_before_reload(runtime)` at the top of each row of that table. Five one-line
inserts; no new state.

---

## P3 — Export cannot work on the draw thread (High)

`MSMenu.cpp:978-1021`

```cpp
988:  IFileSaveDialog *dialog = nullptr;
989:  if (FAILED(CoCreateInstance(CLSID_FileSaveDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&dialog)))
990:      || dialog == nullptr) {
991:     return false;
992:  }
```

Both file pickers in this file initialise COM on their own thread before creating anything:
`pick_preset_files:1034` and `pick_effect_files:1225` call
`CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE)` and
`CoUninitialize` (`:1087-1089`, `:1279-1281`). `export_preset` does not, and it is called
straight from the draw path (`preset_row:1632-1634`), which runs on ReShade's overlay
thread. A thread with no COM apartment gets `CO_E_NOTINITIALIZED` from
`CoCreateInstance`; a thread initialised MTA also fails, because `IFileSaveDialog` is STA.

The return value is then thrown away by the caller:

```cpp
// MSMenu.cpp:1632-1634
if (material_button(MS_ICON_FOLDER "##export_preset", ImVec2(button, button))) {
   export_preset(runtime);
}
```

So the button either works or does nothing, and the user cannot tell which.

Fix: the smallest correct change is `HRESULT apartment = CoInitializeEx(...)` at the top
of `export_preset`, `CoUninitialize()` only when `SUCCEEDED(apartment)`, and honour
`RPC_E_CHANGED_MODE` by refusing with a notice instead of creating the dialog. The proper
change reuses the existing `PresetImport` thread pattern with a save dialog, which also
fixes P7.

Return a `bool` the caller reports: on failure set a `Notice` ("Windows could not show the
save dialog" / "The preset was not copied"), on success name the file.

---

## P4 — The preset list contains ReShade's own configuration (High)

`MSMenuModel.cpp:317-346`

```cpp
323: bool is_preset = entry.is_regular_file(error) && entry.path().extension() == ".ini";
```

No content check. `looks_like_preset` already exists and is already used on import
(`read_preset:459-477`), but `preset_files` never calls it. The shipped layout puts
`ReShade.ini` and `PrismShadePreset.ini` in the same folder (`dist/.../bin/`,
`client/`), and `PrismShade.ini` lands there too (`kPrefsFileName`, `:67`, written beside
the add-on).

Consequences:

- the picker (`:826`, `:833-842`) lists `ReShade.ini` and `PrismShade.ini` as presets and
  loads one on click — a preset with no `Techniques` line, so the chain empties;
- the arrows (`step_preset:923-942`) step onto them, so "next preset" can clear the user's
  effects;
- `preset_for_folder` (`MSMenuModel.cpp:536-541`) does check content, so the two disagree
  about what a preset is.

Fix: in `preset_files`, skip a candidate whose size is 0 or above `kMaxPresetBytes`, and
keep it only when `read_limited` + `looks_like_preset` pass. It is one `read_limited` call
per `.ini` per folder listing, which is already the cost of `preset_for_folder`.

---

## L1 — Library Load manufactures a duplicate on every restart (High)

`MSMenu.cpp:4197-4257` versus `MSWindowsController.cpp:353-354`

```cpp
// add-on, on Load:
4203: const fs::path target = menu.addon_directory / "reshade-shaders" / "Shaders";
...
4218: fs::copy_file(entry.source, target / entry.source.filename(), ...);
4241: append_loaded(relative);

// controller, on every start:
353: mirror_preset_effects(person, shaders / L"User", currentPreset);
354: mirror_loaded_effects(person, shaders / L"User");
```

`append_loaded` writes the effect into `%LOCALAPPDATA%\PrismShade\loaded-effects.txt`, and
`mirror_loaded_effects` reads that file at the next start and links the *same* effect into
`<kit>\reshade-shaders\Shaders\User\...`. The Load path has already put a copy at
`<kit>\reshade-shaders\Shaders\...`. Both are under the single search glob
`.\reshade-shaders\Shaders\**` (`MSWindowsController.cpp:327`), so ReShade loads the file
twice — which is precisely the condition `duplicate_effects` reports and "Keep one copy of
each" tries to fix. Loading one library effect therefore guarantees a duplicate notice on
the next launch.

The add-on knows about the split: `add_library_effect:4200-4202` says copying into `User`
"looked equivalent and was not — ReShade never picked those files up on reload". That is
true mid-session, but the controller's mirror runs at start, where it does work. Two
writers, two destinations, one name.

Fix: one destination, decided once. Either `add_library_effect` copies into
`Shaders\User` (matching the controller and `import_effects:1335`) and accepts the reload
limitation, or `mirror_loaded_effects` skips a name that already exists at the kit root.
Deleting the copy in the root is not safe; skipping the second link is.

---

## L2 — The `Community` branch copies to a directory that does not exist (High)

`MSMenu.cpp:4203-4219`

```cpp
4205: fs::create_directories(target, error);            // only the root
4207: const fs::path relative = entry.relative;
4208: if (!relative.empty() && *relative.begin() == L"Community") {
4209:    fs::path root;
4210:    int parts = 0;
4211:    for (const auto &part : relative) {
4212:       root /= part;
4213:       if (++parts == 4) break;
4214:    }
4215:    fs::copy(entry.root / root, target / root,
4216:       fs::copy_options::recursive | fs::copy_options::overwrite_existing, error);
```

`entry.relative` is relative to the library root (`refresh_library:4155`), so a two- or
three-component Community path leaves `root` naming the *file*, not a pack folder. Then
`target / root` has a parent under `target` that was never created — `create_directories`
at `:4205` only makes `target`. `std::filesystem::copy` does not create intermediate
parents above its destination. A four-component path leaves `root` a directory one level
below `Community\Pack`; its parent chain is still missing.

Result: the branch the comment says exists for packs either fails with an error that is
reported as "Could not load ...: <system message>" or, when the parents happen to exist
from an earlier run, recursively copies a whole pack tree on a single "Load" click.

Fix: `fs::create_directories((target / root).parent_path(), error)` before the copy, and
compute `root` as the pack directory explicitly (for `Community\Pack\...`, `root` is
`Community\Pack` — two components), not "the first four components whatever they are".

---

## I1 — One static frame cache serves every runtime (High)

`MSMenu.cpp:4549-4560`

```cpp
4553: static FrameData cached;
4554: static ULONGLONG cachedAt = 0;
4555: const ULONGLONG cachedNow = GetTickCount64();
4556: if (cached.techniques.empty() || cachedNow - cachedAt >= 150) {
4557:    cached = read_frame(runtime);
4558:    cachedAt = cachedNow;
4559: }
4560: FrameData &frame = cached;
```

`FrameData` is a list of `effect_technique` handles, and handles belong to one
`effect_runtime`. The menu is registered per runtime (`MSAddonEntry.cpp:375`), the grain
textures are keyed by runtime (`MSMenu.cpp:52`, `4591-4623`), and ReShade creates one
runtime per swap chain — the setup preview is a second one. With two runtimes both drawing
the same window, the second can read the first's cached handles for up to 150 ms and pass
them to `set_technique_state`, `reorder_techniques` and `reset_uniform_value`.

That is not a stale display; it is a foreign handle crossing into a different runtime's
technique table. The visible symptom would be a toggle that flips another window's effect
or a crash inside ReShade.

Fix: key the cache on `runtime` (`std::unordered_map<effect_runtime *, FrameData>`, the
same shape as `grain_textures`), or drop the cache and read every frame. The comment's
premise — "~1000 techniques, sixty times a second" — argues for the map.

Related, same function: `cached.techniques.empty()` forces a full re-read every frame while
there is nothing loaded, which is the cheap case and fine.

---

## C1 — The effect picker publishes a vector across threads unsynchronised (High)

`MSMenu.cpp:1369-1382` writes, `:1424-1439` reads:

```cpp
// picker thread
1375: menu.effect_import_result = picked.result;
1376: menu.effect_import_files = std::move(picked.files);
1377: menu.effect_import_running = false;
1378: menu.effect_import_ready = true;

// draw thread
1428: if (!menu.effect_import_ready) return;
1432: menu.effect_import_ready = false;
1434: if (SUCCEEDED(menu.effect_import_result) && !menu.effect_import_files.empty())
1435:    import_effects(runtime, menu.effect_import_files);
```

`effect_import_ready`, `effect_import_running` and `effect_import_result` are plain
`bool`/`HRESULT`, and `effect_import_files` is a `std::vector` whose buffer pointer,
size and capacity are written by one thread and read by the other. There is no atomic, no
fence, no lock. This is a data race on a heap pointer: the draw thread can observe
`ready == true` (or read the vector) before the vector's pointer is visible, and read a
stale or torn value.

The preset picker next door does it correctly and is worth copying verbatim:

```cpp
// MSMenu.cpp:190-196, 1104-1106, 1524
std::atomic<bool> finished{false};
picker.result = picked.result;      // then:
picker.finished.store(true, std::memory_order_release);
// drawing thread:
picker.picking && picker.finished.load(std::memory_order_acquire);
```

Fix: give `effect_import_ready` a release store / acquire load (and make it
`std::atomic<bool>`), read it before touching the vector, and either move the vector out
under the same barrier or reuse the `PresetImport` struct for both pickers. The simplest
correct change is to make `effect_import` its own `PresetImport`-shaped struct and delete
the duplicate.

---

## L3 — Load overwrites a live file without asking (Med)

`MSMenu.cpp:4218-4227`

```cpp
4218: fs::copy_file(entry.source, target / entry.source.filename(),
4219:    fs::copy_options::overwrite_existing, error);
```

An effect of the same file name already in `reshade-shaders\Shaders` is replaced with the
library copy. If that file was hand-edited, or is a different version the preset was tuned
against, the user's version is gone with no notice. `import_effects` takes the opposite
decision a few dozen lines earlier and documents why (`:1286-1288`,
`:1318-1321`: a file already present is counted and left alone).

Fix: match `import_effects`: `copy_options::none`, and on `file_exists` treat it as
"already loaded" (or ask). Report the count in the notice the way `import_effects` does.

---

## L4 — Import .fx uses the destination the Load path rejects (Med)

`MSMenu.cpp:1331-1340` versus `:4247-4254`

```cpp
// import_effects
1335: const fs::path live = menu.addon_directory / "reshade-shaders" / "Shaders" / "User";
1336: fs::create_directories(live, mirrorError);
1338: fs::copy_file(source, live / source.filename(), ...);
...
1346: runtime->reload_effect_next_frame(nullptr);

// add_library_effect, about the same folder
4200-4202: // "Copying into a 'User' subfolder looked equivalent and was not -
            // ReShade never picked those files up on reload."
4247-4254:  // Re-selecting the preset is the full reload that does rescan.
            const std::string current = current_preset_path(runtime);
            if (!current.empty()) runtime->set_current_preset_path(current.c_str());
            runtime->reload_effect_next_frame(nullptr);
```

Two paths with the same job, disagreeing on both the destination and the reload recipe.
`import_effects` writes to `User` and only calls `reload_effect_next_frame`, which
`add_library_effect`'s comment says is not enough for a file that appeared after start-up;
`add_library_effect` writes to the root and re-selects the preset.

Fix: one helper — `stage_effect_file(source, relative)` — used by both, with the
re-select-then-reload recipe inside it, and one destination. Given the controller already
mirrors into `User`, `User` is the destination that survives a restart; the comment at
`:4200` then needs rewriting to say *why* the root was tried, not that `User` is dead.

---

## L5 — A failed compile arms the next same-named effect (Med)

`MSMenu.cpp:4242-4244`, `:4259-4276`

```cpp
4242: menu.pending_effect = ascii_lower(entry.name);
4243: menu.pending_technique = effect_technique(entry.source);
...
4263: for (const TechniqueView &technique : frame.techniques) {
4264:    if (ascii_lower(technique.effect_name) != menu.pending_effect) continue;
4265:    if (!menu.pending_technique.empty() && technique.name != menu.pending_technique) continue;
4266:    if (!technique.enabled) { runtime->set_technique_state(technique.handle, true); ... }
4270:    menu.pending_effect.clear();
```

`pending_effect` is cleared only on a match. A shader that fails to compile — the exact
failure the "Load" button exists to surface — leaves it set forever. Any later effect with
that file name (a different preset, a re-installed pack, a fixed build) is then switched on
by the *first* frame it appears, without the user asking, and `mark_preset_dirty` writes it
into the preset one second later.

Fix: stamp `pending_effect` with the tick count it was set (`ULONGLONG`, like
`library_scanned`), and clear it after ~10 s or on a reload that produced no matching
technique. If `get_technique_count` can be compared before/after, clearing on "reload
finished and the name is absent" is better still.

---

## P5 — Folder change and preset import never mirror effects (Med)

`MSMenu.cpp:3141-3145`, `1496-1497`

```cpp
3141: void switch_to_preset(effect_runtime *runtime, const fs::path &preset)
3142: {
3143:    runtime->set_current_preset_path(preset.u8string().c_str());
3144:    state().preset_dirty = false;
3145: }
```

`preset_picker` (`:837`) and `step_preset` (`:938`) call `mirror_preset_effects(file)`
first, for the reason written at `:847-849`: ReShade only compiles what it can see, so a
preset whose effects are installed but not copied into the search path loads with
techniques that never resolve. `switch_to_preset` — used by both branches of
`change_presets_folder` (`:3166`, `:3202`) and by nothing else — skips it, as does
`import_presets` before its `set_current_preset_path` at `:1496`.

So importing a preset from a friend, or pointing the Presets box at a folder of presets,
loads an empty chain where opening the same file from the picker would work.

Fix: put `mirror_preset_effects` inside `switch_to_preset` and call it from
`import_presets` before the path change. Then delete the two call sites at `:837` and
`:938` so there is one place that knows the rule.

---

## S1 — Settings are truncated in place (Med)

`MSMenuPrefs.cpp:406-417`

```cpp
406: bool save_prefs(const std::filesystem::path &path, const Prefs &prefs)
407: {
408:    std::ofstream file(path, std::ios::binary | std::ios::trunc);
409:
410:    if (!file) return false;
411:
412:    file << serialize_prefs(prefs);
413:
414:    return static_cast<bool>(file);
415: }
```

`trunc` empties the file before a single byte is written. A crash, a power loss, a full
disk or an antivirus scan inside the write leaves `PrismShade.ini` empty or half-written,
and `parse_prefs` then returns defaults: accent, tone, scale, opacity, window geometry,
shortcuts, corner, frame limit — all of it, silently. `save_prefs_if_changed`
(`MSMenu.cpp:4578-4587`) calls this repeatedly during normal use, so the window is entered
often, not just at shutdown.

Fix: write `PrismShade.ini.tmp` in the same folder, `FlushFileBuffers`, close, then
`ReplaceFileW` (or `MoveFileExW(MOVEFILE_REPLACE_EXISTING)`) onto the real name. Fifteen
lines, no new state. `load_prefs` needs no change.

Second, smaller gap in the same file: `save_prefs` does not create the parent directory.
`initialize` sets `prefs_file = addon_directory / kPrefsFileName` (`:4631`) and the add-on
directory exists by construction, so this is theoretical — but the same function is the
one to fix once, not once per caller.

---

## S2 — Shutdown saves preferences but not the preset (Med)

`MSMenu.cpp:4654-4683`

```cpp
4654: void shutdown()
4655: {
...
4661:    if (!same_prefs(menu.prefs, menu.written_prefs)) {
4662:       save_prefs(menu.prefs_file, menu.prefs);
4663:    }
```

`menu.preset_dirty` is never consulted. `save_preset_when_settled` (`:4749`) runs at the
end of the overlay draw with a one-second delay, so the last edit before the game is
closed, or before the overlay is hidden if ReShade stops firing `reshade_overlay`, is
dropped. The preset file keeps the old value and the change is unrecoverable.

Fix: in `shutdown`, before the prefs block:

```cpp
if (menu.preset_dirty) { /* runtime is not reachable here */ }
```

`shutdown` has no `effect_runtime`, so the honest fix is above it: flush in `close_view`
(`:2641-2652`) and in `on_open_overlay(open == false)` (`:4792`), where the runtime is in
hand. Both are one `save_before_reload(runtime)` call, and together they cover the hide
path and the quit path (ReShade closes the overlay before unloading add-ons).

---

## S3 — Two preferences are rewritten on every launch (Med)

`MSMenu.cpp:4625-4652`

```cpp
4632: load_prefs(menu.prefs_file, menu.prefs);
4633: // "The pass-order page switch is gone; make sure a flag left by an older build
4634: //  cannot keep the stub writing files."
4635: menu.prefs.pass_order_log = false;
4636: sync_pass_order_flag(menu.prefs);
4637: // "Every launch starts with PrismShade; the legacy editor remains an explicit action."
4638: menu.prefs.simple_view = true;
4639: menu.written_prefs = menu.prefs;
4640: sync_pass_order_flag(menu.prefs);          // second call, identical
...
4646: bool previous_default = pink_default || soft_blue_default;
4648: if (previous_default) { ...copy new accent... }
```

Three separate problems in twenty lines:

1. `pass_order_log` is forced false in memory but `written_prefs` is captured *after*
   the assignment, so `save_prefs_if_changed` never sees a difference and the stale
   `PassOrderLog=1` stays in the file for the life of the install, re-read and re-cleared
   every launch. The flag itself is removed from `%TEMP%` (`sync_pass_order_flag`), so
   the effect is invisible; the file is just wrong.
2. `simple_view` is forced true *and* captured in `written_prefs`, so the preference can
   never be persisted as false. `on_open_overlay:4779` and `toggle_window:2700` still
   branch on it, and `draw_switch_tab:4761` ("Open the simple view") sets it — to a value
   the next launch discards. Either persist it or delete the setting and the branch.
3. The accent migration runs *after* `written_prefs = prefs` (`:4639` vs `:4648`), so a
   migrated accent is dirty on the first frame and gets written — which happens to work,
   but by accident. Move the migration above the `written_prefs` assignment and the
   ordering is explicit.

Also `sync_pass_order_flag` is called twice with the same argument (`:4636`, `:4641`) —
harmless, and evidence the block was edited in a hurry.

Fix: compute the final `Prefs` first (migration, forced values), then
`sync_pass_order_flag(menu.prefs)`, then `menu.written_prefs = menu.prefs` — unless a
forced value actually differs from what was loaded, in which case leave it dirty so it is
written once. One `bool changed_on_load`.

---

## I2 — Keybind latch is global, so a preview runtime can eat it (Med)

`MSMenu.cpp:2523-2541`

```cpp
2534: if (!keys.synced) {
2535:    keys.synced = true;
2536:    HWND window = static_cast<HWND>(runtime->get_hwnd());
2537:
2538:    if (is_game_overlay(window)) {
2539:       keys.game_window = window;
2540:       keys.input_message = RegisterWindowMessageW(...);
2541:    }
```

`sync_keybinds` is called from `draw_overlay` for whichever runtime draws first.
`is_game_overlay` refuses the setup preview's ordinary window (`:2478-2486`), which is the
point — but `keys.synced` is then latched anyway, and every later sync returns early on the
`sync_countdown` path without ever retrying `game_window`. With the preview open first, or
with two runtimes in any order that puts the preview first, the in-game path never gets:
`update_input_chord` returns at `:2583`, the launcher never posts, and the overlay key over
the game does nothing for that session.

`keys` is also shared between runtimes: `loaded`/`wanted` are read from one runtime's config
and used to answer `on_open_overlay` for all of them.

Fix: keep the first-run config read, but latch `game_window` independently:
`if (keys.game_window == nullptr && is_game_overlay(window)) { ... }` on every sync
(the check is two `GetClassNameW`/`GetWindowLongPtrW` calls every 60 frames). For the
multi-runtime case, move `Keybinds` into the per-runtime map alongside the grain texture.

---

## E1 — Removal notice lies about a mixed selection (Med)

`MSMenu.cpp:1722-1725`

```cpp
1722: bool single = techniques.size() == 1;
1723: std::string text = single ? "Removed " + techniques.front()->label + "."
1724:                           : "Removed " + std::to_string(techniques.size()) + " effects that were off.";
```

The multi-selection path is reached two ways: "Remove effects that are off (N)"
(`:1852-1862`, all off — the text is right) and any multi-select removal the row menu
grows later. It has no select-many UI today, so the wrong text is not reachable *yet* —
but `remove_effects` is the public-shaped helper and already takes a mixed vector.

Fix: build the text from the data: `n on, m off` when both are present, "N effects" when
one kind. Three lines, and the sentence stays true when multi-select lands.

---

## E2 — Effect-list state resets on a rename and survives a reload (Med)

`MSMenuModel.cpp:13-41`

```cpp
16: if (preset != preset_) {
17:    preset_ = preset;
18:    used_.clear();
19: }
```

The list's identity is the preset *path string*. Two consequences:

- `save_preset_as` changes the path (`MSMenu.cpp:969`), so every `remove()`-ed effect is
  forgotten the moment the preset gets a new name, even though the technique states are
  unchanged. The comment on the class says removal lasts "until another preset loads"
  (`MSMenuModel.h:29-31`) — a rename is not another preset.
- A reload keeps `used_` full of old `effect_technique` handles. `shown_` filters by what
  is present, so the display self-heals, but `used_` grows with dead ids for the life of
  the session (one entry per reload per enabled technique).

Fix: key `used_` on names rather than handles, or clear it on a reload the add-on knows
about (`menu.list = EffectList{}` next to `duplicate_scan.stale = true` at `:1640`). The
name-keyed form fixes both bullets; handles are already re-resolved by name in
`undo_removal:1737`.

---

## I3 — Large matrices are silently truncated (Med)

`MSMenuModel.cpp:277-278`, `MSMenu.cpp:628-637`, `666-676`

```cpp
277: plan.rows = static_cast<int>(std::max(1u, std::min(rows, 4u)));
278: plan.columns = static_cast<int>(std::max(1u, std::min(columns, 4u)));
```

`kMaxComponents` is 16 (`MSMenu.cpp:66`) and `read_value`/`write_value` clamp to it
(`:505`, `:533`), so nothing goes out of bounds in this file. But the widget is built from
the *clamped* 4×4 and writes back only those 16 floats:

- a `float4x4` is exact, so the common case is right;
- an 8×4 or 8×8 uniform (some lighting and LUT effects use them) draws a 4×4 grid labelled
  as the whole uniform, edits rows 0-3, and `write_value` sends 16 of the 32/64 components.
  The remaining components keep whatever was in `UniformValue`, which is zero — so dragging
  one cell zeroes the rest of the matrix in the effect.

Fix: if `rows * columns > kMaxComponents`, draw a disabled line naming the size ("16 floats;
edit this effect in ReShade's editor") instead of a partial grid. Reading and writing a
partial uniform is worse than refusing to.

Related, same clamp: `draw_float_widget`'s `slider`/`drag` pass `plan.rows` as the component
count (`:650-657`), so a 4×4 matrix annotated `ui_type = slider` edits its first row only
and writes four floats back. Same fix: refuse the multi-row case for scalar widgets.

---

## P6 — Failed writes are invisible (Low)

`MSMenu.cpp:1653-1658`

```cpp
1653: if (entered || ImGui::Button("Save")) {
1654:    if (save_preset_as(runtime, menu.preset_save_name)) {
1655:       menu.preset_save_open = false;
1656:       ImGui::CloseCurrentPopup();
1657:    }
1658: }
```

`save_preset_as` returns false only for an empty name (`:955-957`). Everything after that
is unconditional: the path is set, the save is called, `true` is returned. `save_current_preset`
returns `void`, so a full disk, a read-only folder or an ACL refusal closes the modal and
says nothing. The user believes the preset exists.

Fix: after `save_current_preset`, check `fs::is_regular_file(target, error)` (and a size
above zero) and return false with a `Notice` naming the folder when it is not there. With
P1's existence check in place this is the only remaining failure the user can hit.

---

## P7 — Export blocks the overlay (Low)

`MSMenu.cpp:1005`

```cpp
1005: if (SUCCEEDED(dialog->Show(static_cast<HWND>(runtime->get_hwnd())))) {
```

`Show` is modal and runs on the thread that presents the overlay. For as long as the save
dialog is open, the overlay does not present — the same problem the preset and effect
pickers were moved to their own threads to avoid (`:1028-1030`, `:1094-1096`,
`:1384-1385`). The overlay is topmost over the game, so the dialog appears over a frozen
game view.

Fix: reuse `PresetImport` with a `save` flag and an `IFileSaveDialog` in the thread body.
The COM fix from P3 falls out of it.

---

## P8 — Empty preset path writes to the working directory (Low)

Covered with P1; recorded here because it is a separate reachable state. With no preset
loaded, `current` is empty and `folder` is empty (`:966-967`), so the new preset lands in
the game's working directory, where neither the picker nor the controller will ever find
it, and `set_current_preset_path` points ReShade at a relative path for the rest of the
session.

---

## I4 — `preset_save_open` is dead (Low)

`MSMenu.cpp:309`, `1623`, `1655`, `1663`

Set true on the button, set false on Save and Cancel, never read. The modal is opened and
closed by ImGui (`OpenPopup`/`CloseCurrentPopup`), so Escape leaves the flag true with no
consequence — today. It is a trap for the next person who adds `if (preset_save_open)` and
gets a modal that never reopens after an Escape.

Fix: delete the field and the three assignments.

---

## I5 — Tooltips on disabled rows cannot show (Low)

`MSMenu.cpp:595-597`, `:628`

```cpp
584: ImGui::BeginDisabled(!fully_visible);
...
595: bool toggle_hovered = ImGui::IsItemHovered();
596: float shown = toggle_progress(*enabled);
597: ImGui::SetItemTooltip(*enabled ? "Turn off" : "Turn on");
```

Inside `BeginDisabled`, `IsItemHovered()` is false and `SetItemTooltip` inherits the item's
disabled state. For the half-visible row at the clip boundary the tooltip is the one thing
that would explain the dimming, and it is the one thing that never draws.

Fix: `ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)` at `:595` and `:628`, and
gate `SetItemTooltip` on that. The pattern already exists in this file (`:719-720`,
`:1574`).

---

## L6 — Library rescan on the render thread (Low)

`MSMenu.cpp:2340-2344`, `4150-4177`

```cpp
2341: if (menu.library_scanned == 0 || now - menu.library_scanned > 5000) {
2342:    refresh_library(frame.techniques);
```

Two recursive walks (`user-effects\Shaders` and `<kit>\reshade-shaders\Shaders`) plus a
flat walk of `user-effects`, each `is_regular_file` a syscall, inside the draw call. On a
full Community install that is thousands of stats every five seconds, on the same thread
that presents the overlay, with no budget and no cancellation. `library_rows` then draws up
to 400 rows (`:2359`) with a `std::string` per row.

Fix: keep the 5-second cadence but cache the walk's result keyed on the two directory
`last_write_time`s, so the common case is two stats instead of thousands. A background
thread is the larger change and is not needed at this size.

---

## L7 — An effect that compiles to nothing stays in the library (Low)

`MSMenu.cpp:4136-4147`

```cpp
4136: std::set<std::string> loaded;
4137: for (const TechniqueView &technique : techniques) {
4138:    loaded.insert(ascii_lower(technique.effect_name));
```

An effect file whose technique list is empty — a helper `.fx` that only defines functions,
or a file that failed to compile — never contributes an `effect_name`, so it is never
"loaded" and the library lists it forever. Each "Load" click recopies it and reloads the
whole chain.

Fix: also insert the names of files that were *copied* into the live path (the
`loaded-effects.txt` lines, already maintained), or scan the live search path for file
names rather than going through techniques. The file-name set is what the library is
missing from.

---

## H1 — Module reference taken from string data (Low)

`MSMenu.cpp:1176`, `:3031`

```cpp
1176: bool referenced = GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS, kImportTitle, &module) != FALSE;
```

with

```cpp
99: constexpr wchar_t kImportTitle[] = L"Import custom presets";
```

`lpModuleName` under `FROM_ADDRESS` is documented as an address *inside* the module, and
every other call in this file passes a function address:

```cpp
// MSMenu.cpp:1395-1396
GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS,
   reinterpret_cast<LPCWSTR>(&effect_picker_thread), &module);
```

Passing array data happens to work because the literal lives in the add-on's `.rdata` —
until a compiler folds the literal somewhere else, or someone edits the constant to a
pointer. Then `GetModuleHandleExW` fails, `start_preset_import` reports "Windows could not
open the file picker" and the import button is dead.

Fix: `reinterpret_cast<LPCWSTR>(&preset_picker_thread)` at `:1176` and
`reinterpret_cast<LPCWSTR>(&addon_module)`-equivalent at `:3031` — the address of a
function that certainly lives in the module being asked about.

---

## D1 — Small layout/persistence edges (Low)

- `MSMenu.cpp:2389-2390`: `ImGui::SameLine()` twice with no item between, so the following
  button starts one extra `ItemInnerSpacing` to the right of where the row intends. Delete
  one.
- `MSMenu.cpp:4527-4533`: the drawn window size is written back into `prefs.width/height`
  every frame, so `Prefs::width == 0` ("default for the screen", `MSMenuPrefs.h:59-62`) is
  only ever honoured for one frame. On a monitor change the old size is carried over and
  `fit_menu_window` clamps it, which permanently shrinks the stored size. Only write the
  size back when the user resized (compare against the value handed to
  `SetNextWindowSize`), and let `0` keep meaning "choose for this screen".
- `MSMenu.cpp:1625`: the default Save-as name is `"<stem> copy"`, and after a Save-as the
  stem is already `"x copy"` — a second Save-as proposes `"x copy copy"`. Use the stem as
  typed with `(2)` numbering, the way `import_target` already does it
  (`MSMenuModel.cpp:489-491`).

---

## What is right

Worth recording so the fixes stay proportionate:

- `EffectList` is small and honest about its one piece of state (`MSMenuModel.cpp:13-56`);
  `remove`/`restore` are O(n) on a list that is at most a few hundred entries, and the
  ordering functions (`move_in_order`, `listed_neighbor`, `all_effects_order`) are pure and
  testable.
- `preset_files` sorts without regard to case (`MSMenuModel.cpp:330-343`), matching the
  macOS overlay's ordering rule.
- `import_target` (`:479-511`) is the right shape: name collision resolved by suffix,
  identical content recognised and not copied twice, a 99-copy ceiling. `import_presets`
  uses it and reports every refusal with the file name.
- `read_preset`/`looks_like_preset` (`:407-477`) validate content, cap the size at 4 MB,
  strip a BOM and read `Techniques`/`TechniqueSorting` in the global section only. This is
  the function P4 should be calling.
- `read_reshade_string` (`MSMenuModel.h:230-259`) gets the two-call contract right,
  including the "only re-ask when the copy filled the buffer" rule.
- The preset picker's threading model (`PresetImport`: atomic `finished` with
  release/acquire, module refcount held by the thread, `FreeLibraryAndExitThread`) is
  correct and is the model C1 should copy.
- `save_preset_when_settled` and `save_prefs_if_changed` both wait for
  `!IsAnyItemActive() && !IsMouseDown()`, so a drag does not rewrite a file per frame.
- `fit_menu_window` (`MSMenuPrefs.cpp:230-239`) clamps position and size against the
  display in one place, and `draw_simple_window` uses it for both the initial placement and
  the drag.
- `parse_prefs` clamps every numeric field and ignores unknown keys
  (`MSMenuPrefs.cpp:102-190`), so a hand-edited or older `PrismShade.ini` cannot produce an
  unusable window.
- `find_effect_files`/`duplicate_effects` (`MSEffectFiles.*`) bound their walks, dedupe
  overlapping search folders, and record every set-aside move so `put_back` can undo it.
- The keybind sync (`MSMenu.cpp:2523-2573`) has the right three-way model — in step,
  rewrite, adopt — and explains in one comment why ReShade's own save puts the loaded
  chord back.

---

## Not verified

- Nothing was compiled; there is no build check behind any line number here.
- No live ReShade session was driven, so the claims that depend on host behaviour are read
  from this code and its comments, not observed:
  - that `set_current_preset_path` loads the file it names (P1). The evidence is the
    add-on's own reliance on it at `:838-839` and `:4247-4254`; a live check is one
    Save-as onto an existing name.
  - that `reshade_overlay` stops firing while the overlay is closed (S2). The shutdown
    half of that finding does not depend on it.
  - that the overlay thread has no COM apartment (P3). Read from the absence of any
    `CoInitializeEx` outside the two picker threads; a host that initialises STA for
    add-on callbacks would make export work and the finding moot.
- `MSReShadeWidgets.cpp` and `MSMenuTheme.cpp` were consulted only where the menu calls
  them; their internals are not audited here.
- The DLSS page, performance page and launcher window were read only where they touch the
  effect list and preferences.
