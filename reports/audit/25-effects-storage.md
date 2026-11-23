# Audit 25 — Effect storage: mirroring, adoption, `loaded-effects.txt`, presets, library Load, duplicates

Read-only static audit. Nothing was edited, built, deployed or run. Every claim is read
from the source at HEAD `6bcf557` (2026-11-23 21:36), with `git status` clean for the files
below. No ReShade session, installer or launcher was executed.

Scope:

| File | Role |
|---|---|
| `windows/controller/MSWindowsController.cpp` | writes `ReShade.ini`; mirrors `user-effects` into the kit (`Shaders\User`, `Textures\User`) each session; parses the active preset |
| `windows/addon/MSMenu.cpp` | preset picker/step/import/save/export; **Import .fx**; effect library list and **Load**; `loaded-effects.txt` writer; duplicate scan UI |
| `windows/addon/MSEffectFiles.{h,cpp}` | search paths, `.fx` discovery, duplicate grouping, set-aside store + `moved.txt` |
| `windows/addon/MSMenuModel.{h,cpp}` | preset recognition, import naming, folder switch |
| `launcher/src-tauri/src/payload.rs` | kit unpack; `adopt_user_effects` / `harvest`; mirror-copy discard |
| `launcher/src-tauri/src/shaders.rs` | catalog install root (`user-effects`); enables installed effects in the preset |
| `tools/spoofed-installer.nsi` | upgrade staging of `reshade-shaders`; uninstall fold/copy |

Severity means: **Critical** = destroys files that the product cannot recreate;
**High** = a supported flow ends with the person's effects missing or doubled, or user
files are silently deleted; **Medium** = a supported flow silently does the wrong thing
with recoverable data or configuration; **Low** = cleanup/diagnostic/edge-case defect.

## Intended model (docs) versus what the code does

`docs/open-issues.md:136-164` says: user effects live in
`%LOCALAPPDATA%\PrismShade\user-effects`; the controller mirrors `user-effects\Shaders` to
`kit\reshade-shaders\Shaders\User`, textures to `Textures\User`, and **loose files to
`Shaders\Imported`**, once per session, hard-linked where possible.

What is actually built:

| Writer | Destination under `kit\reshade-shaders\Shaders` |
|---|---|
| controller, preset effects (`MSWindowsController.cpp:142-223`) | `User\<layout>` (walks only `user-effects\Shaders`) |
| controller, `loaded-effects.txt` (`:228-276`) | `User\<layout>` (resolves against `user-effects\Shaders`, falls back to `user-effects`) |
| addon preset switch (`MSMenu.cpp:850-920`) | `<layout>` — the search **root**, not `User` |
| addon Library **Load** (`MSMenu.cpp:4197-4257`) | `<layout>` — the search **root** |
| addon **Import .fx** (`MSMenu.cpp:1289-1367`) | copy to `user-effects\<name>`, live copy to `User\<name>` |
| controller, textures (`:357`) | `Textures\User\<layout>` |

The addon and the controller therefore write the same effect to two different places, and
**Import .fx** writes a loose file where neither mirror looks. That divergence is the root
of the most serious findings below.

## Summary

| ID | Severity | Area | Finding |
|----|----------|------|---------|
| ES-01 | Critical | controller mirror | A `loaded-effects.txt` line that resolves to `user-effects\<name>` yields mirror root `..`; `mirror_tree` then prunes the kit's whole `Shaders` tree, deleting shipped effects and the `User` mirror |
| ES-02 | High | import + controller | **Import .fx** puts loose `.fx` in `user-effects` root, but the controller mirrors only `user-effects\Shaders`; the effect disappears after a restart and preset techniques naming it never compile |
| ES-03 | High | mirror roots | Addon preset switch and **Load** copy into the search root while the controller copies into `User`; both are searched → every such effect loads twice and duplicates return after each switch |
| ES-04 | High | payload adoption | `harvest` skips a staged file when the destination exists or its **basename** matches any shipped file, then deletes `pending-effects`; skipped files are lost silently |
| ES-05 | High | installer | `stage_effects` deletes an existing `pending-effects` before staging and deletes the kit even if the move failed; two installers before the first launch destroy the first staged library |
| ES-06 | Medium | duplicate store | `Duplicate effects` and `moved.txt` live inside the disposable kit; an update destroys set-aside copies and the "Put them back" record. Record is written after the moves, so a write failure loses both |
| ES-07 | Medium | presets | **Save preset as** overwrites an existing preset with no confirmation |
| ES-08 | Medium | presets | Import preset, folder switch and typed preset change neither mirror nor save pending edits; imported presets can load with unresolved effects, and up to a second of edits is dropped |
| ES-09 | Medium | controller config | `EffectSearchPaths` is rewritten to the single kit glob every launch; user-added search paths are silently discarded |
| ES-10 | Medium | encoding | UTF-8 written (`u8string`) is read back as ANSI (`path(std::string)`); non-ASCII effect names and profile paths silently fail to mirror |
| ES-11 | Medium | pack root | The "first four path components" pack root becomes the file itself for `Community\<pack>\<file>.fx`; `mirror_tree` creates an empty directory named `x.fx` and links nothing |
| ES-12 | Medium | library Load | Library lists kit effects too; loading one can copy a file onto itself, flatten a nested file, or copy a whole pack while the UI says only one effect is loaded |
| ES-13 | Low | adoption cleanup | `discard_mirror_copies` deletes a `User` mirror when the path exists beside it, without comparing content; a newer edited copy can be removed |
| ES-14 | Low | addon mirror | In-session mirror skips any existing target, so an updated effect is not refreshed; it never prunes |
| ES-15 | Low | loaded list | Dedupe is a substring search; "AA.fx" is suppressed by "FXAA.fx"; stale lines are never pruned |
| ES-16 | Low | import | **Import .fx** silently refuses to replace an existing same-name file and drops folder structure, breaking relative includes |
| ES-17 | Low | mirror reads | Preset and loaded-list reads are unbounded |
| ES-18 | Low | uninstall | Pending library is folded into `user-effects\Shaders\From an older kit` including mirrors and shipped files; the restore note points at the wrong layout |
| ES-19 | Low | hard-link mirror | Refresh compares mtime only and removes the old target before the new link/copy exists |

---

## Critical

### ES-01 — `loaded-effects.txt` can make the controller prune the kit's entire Shaders tree

`windows/controller/MSWindowsController.cpp:243-275`, `:94-136`.

```cpp
const auto shaders = person / L"Shaders";          // :243
...
std::filesystem::path source = shaders / std::filesystem::path(line);
if (!std::filesystem::exists(source)) source = person / std::filesystem::path(line);
if (!std::filesystem::is_regular_file(source)) continue;

const std::filesystem::path relative = source.lexically_relative(shaders);
std::filesystem::path root;
if (!relative.empty() && *relative.begin() == L"Community") { ... }
else { root = relative.parent_path(); }            // :265

if (root.empty()) { ... link_file ... }
mirror_tree(shaders / root, target / root);        // :274
```

`target` is `...\reshade-shaders\Shaders\User`. For a line `name.fx` that exists only at
`%LOCALAPPDATA%\PrismShade\user-effects\name.fx`:

- `source` = `...\user-effects\name.fx`
- `relative` = `../name.fx`
- `root` = `..`
- `to` = `...\Shaders\User\..` = **`...\reshade-shaders\Shaders`**

`mirror_tree` (`:94-136`) then (a) hard-links every file under `user-effects` into the
kit's `Shaders` tree and (b) walks the **whole** `Shaders` tree and deletes every file
whose counterpart under `user-effects` does not exist:

```cpp
if (!std::filesystem::exists(from / relative, walk)) {
   std::filesystem::remove(it->path(), ignored);   // :122-125
}
```

That removes `PrismShadeColor.fx`, `PrismDepthFeed.fx`, any community pack the payload
shipped, and the freshly built `User` mirror. The payload marker still matches on the next
launch, so the kit is not re-extracted; the library stays gutted until an update or
reinstall.

**Reachable path** (all supported UI):

1. **Import .fx** a loose effect — it is written to `user-effects\<name>.fx`
   (`MSMenu.cpp:1296-1299`), not under `Shaders`.
2. Restart. The controller wipes `Shaders\User` (`:146`) and does not mirror the root
   file; ReShade no longer compiles it, so it appears under "Installed, not loaded"
   (`MSMenu.cpp:4133-4173`, which scans `user-effects` root with `scan_flat`).
3. Press **Load** on it (`MSMenu.cpp:2363-2366` → `add_library_effect` `:4197-4257`).
   `append_loaded(relative)` writes `name.fx` (`:4180-4195`).
4. Restart. `mirror_loaded_effects` takes step 2's missing file from the root, computes
   `root = ".."`, and the kit library is deleted.

Any hand-written line in `loaded-effects.txt` for a file at the root of `user-effects`
does the same. Lines containing `..` do it directly.

**Fix:** treat `loaded-effects.txt` as untrusted input.

- Reject absolute lines and any component equal to `..`; require the resolved `source` to
  be lexically inside `user-effects` (prefer inside `user-effects\Shaders`).
- Handle a root-level `name.fx` explicitly: link `user-effects\name.fx` to
  `target\name.fx` and never derive a directory root from its relative path.
- Give `mirror_tree` an explicit prune root and refuse any path outside the intended
  mirror subtree before the remove loop.

---

## High

### ES-02 — Loose imports live where the controller does not look

`MSMenu.cpp:1296-1299`:

```cpp
fs::path folder = menu.addon_directory / "reshade-shaders" / "Shaders";
if (GetEnvironmentVariableW(L"LOCALAPPDATA", profile, 32768) > 0) {
   folder = fs::path(profile) / "PrismShade" / "user-effects";
}
```

Loose `.fx` goes to `user-effects\<name>.fx`. The controller's preset mirror walks only
`person / L"Shaders"` (`MSWindowsController.cpp:186`), so the file is never mirrored, no
matter that the preset names it. The `loaded-effects.txt` mirror can see it
(`:253` fallback), but nothing writes a line for an import — only **Load** does.

The addon's own in-session backup is not correct either: with
`library = user-effects\Shaders`, `relative` for a root-level file is `../name.fx`, so
`target = search / relative` is `kit\reshade-shaders\name.fx` — **outside** the
`Shaders\**` search path (`MSMenu.cpp:897-901`).

Result: importing a loose effect and enabling it in the preset works for the session, then
the technique is unresolved on every later launch. The file is still in `user-effects`, so
the data survives, but the feature silently stops working and the effect appears "gone".

The asymmetry inside the controller is visible at `:218-222`: the root-level `.fxh` loop
mirrors headers from `user-effects` root, but the `.fx` loop never does.

**Fix:** write loose imports to `user-effects\Shaders` (matching the catalog layout), or
teach both mirrors to map `user-effects\<name>` to `target\<name>` without a `..` root.
Prefer the first — one layout, one rule.

### ES-03 — Two mirror roots: effects load twice and duplicates regenerate

Addon preset switch (`MSMenu.cpp:837`, `:938`) calls `mirror_preset_effects(file)`
(`:850-920`), which copies into `search` = `kit\reshade-shaders\Shaders` with the library's
relative layout (`:887`, `:897-901`). Library **Load** was changed to the same root
(`b9eca47`, `MSMenu.cpp:4200-4203`).

The controller mirrors the same preset effects and every `loaded-effects.txt` line into
`kit\reshade-shaders\Shaders\User\<layout>` (`MSWindowsController.cpp:353-354`).

Both are inside the one recursive search path (`ReShade.ini`, `.\reshade-shaders\Shaders\**`),
so the same file name exists at two paths. ReShade loads both; the preset token
(`Technique@file.fx`) switches both on. That is exactly the doubled-effect symptom the
duplicate scanner exists for (`windows/addon/README.md:43-58`).

It is also self-repairing in the wrong direction: after the user presses **Keep one
copy**, `set_aside` removes the root copy; the next in-session preset switch copies it back
from `user-effects`, because the addon mirror only checks `if (exists(target)) continue`
(`MSMenu.cpp:899`) and the target no longer exists. Duplicates return.

**Fix:** pick one destination. Either the controller mirrors into the search root (matching
the addon) and prunes by its own record, or the addon writes into `User`. Keep the prune
and mtime refresh in one place. Until then, the duplicate card is treating a symptom the
mirrors recreate.

### ES-04 — Adoption drops files and then deletes the staging folder

`launcher/src-tauri/src/payload.rs:379-428`:

```rust
let name = path.file_name()...to_ascii_lowercase();
if shipped.contains(&name) { continue; }          // :399-401
...
let target = keep.join(relative);
if target.exists() { continue; }                  // :417-419
...
let _ = fs::rename(&path, &target);               // :425
```

`shipped` is built from **file names only**, across the whole payload
(`:281-291`). Then `:304` removes `pending-effects` unconditionally:

```rust
let _ = fs::remove_dir_all(&pending);
```

Three silent-loss paths:

1. A user file whose basename matches any shipped file is skipped — not just shader
   names. The payload also ships `LICENSE`, font licences, `ReShade.ini`, executables and
   DLLs, so a pack's `LICENSE` or any same-named file is dropped. A self-built effect that
   deliberately replaces a shipped one is dropped the same way.
2. A user file whose relative path already exists in `user-effects` is skipped, even if
   the staged copy is newer or differs. It is then deleted with the staging folder.
3. `fs::rename` errors are discarded. A locked or permission-denied file is counted as
   handled and deleted.

None of this is logged. `harvest` also silently skips directories it cannot read
(`:381-384`).

**Fix:** skip only when the destination content is identical (size + hash); otherwise move
to a free name or keep the staging folder and report. Never `remove_dir_all(pending)`
unless every entry was moved or proven identical. Compare shipped entries by **relative
path**, not basename. Log the outcome.

### ES-05 — Installer deletes a staged library before adopting it

`tools/spoofed-installer.nsi:207-213`:

```nsis
${If} ${FileExists} "$LOCALAPPDATA\PrismShade\kit\reshade-shaders\*.*"
   RMDir /r "$LOCALAPPDATA\PrismShade\pending-effects"
   nsExec::Exec 'cmd /c move /Y "...\kit\reshade-shaders" "...\pending-effects"'
   Pop $1
${EndIf}
```

then `:238` deletes the kit regardless of the move result.

- If a previous upgrade staged `pending-effects` and the launcher has not run yet, a second
  installer run deletes that staged library without adoption. Anything the old kit held
  that was not shipped is gone.
- If the move fails, the kit is removed next, with the same loss.
- The uninstaller folds `pending-effects` into `user-effects` (`:313-318`), but only if the
  installer did not already delete it.

**Fix:** before staging, adopt or fold an existing `pending-effects` into `user-effects`
(or abort with a message). Check `$1` from `move`; only remove the kit when it succeeded.

---

## Medium

### ES-06 — The duplicate store lives in the disposable kit

`MSMenu.cpp:2179`:

```cpp
scan.store = scan.base / kDuplicateFolderName;   // "<kit>\Duplicate effects"
```

`scan.base` is ReShade's base path, i.e. the kit folder. The upgrade path stages only
`reshade-shaders` (`spoofed-installer.nsi:210`) and then removes the whole kit
(`:238`). So after an update:

- every file moved by **Keep one copy** is deleted;
- `moved.txt` is deleted, so **Put them back** has nothing to put back;
- if the kit is moved (portable copy), the absolute paths in `moved.txt` no longer resolve
  and `put_back` silently drops the lines while the files sit in the old store.

The record is also written after the moves (`MSEffectFiles.cpp:387-417`): if
`write_record` fails, the copies are already moved and there is no way back. The same is
true of `put_back` writing the kept lines (`:449-456`).

**Fix:** put the store under `%LOCALAPPDATA%\PrismShade\effects-set-aside` (outside the
kit), and write/append the record before or with each move, so no move exists without a
record.

### ES-07 — Save preset as overwrites without asking

`MSMenu.cpp:965-971`:

```cpp
const fs::path target = folder / fs::u8path(clean + ".ini");
runtime->set_current_preset_path(target.u8string().c_str());
runtime->save_current_preset();
```

No existence check. Typing the name of an existing preset (default is
`"<current> copy"`, but the field is editable) replaces that preset's contents with the
current ones. ReShade's own save-as path is not consulted.

**Fix:** if the target exists and is not the current preset, refuse or ask. Then
`set_current_preset_path` + save.

### ES-08 — Three preset-switch paths skip the mirror and pending edits

Matching paths that **do** mirror and save: `preset_picker` (`:837-840`) and `step_preset`
(`:938-941`). Paths that do not:

- `import_presets` (`:1496-1497`): sets the imported preset as current, sets
  `preset_dirty = false`; no `mirror_preset_effects`, no `save_before_reload`.
- `switch_to_preset` (`:3141-3145`), used by `change_presets_folder` (`:3202`) and the
  typed-preset path (`:3166`): same, no mirror, `preset_dirty = false`.
- `save_preset_as` (`:969-971`): switches, then saves; no mirror needed for the new file
  but any pending edits are carried into the new preset (acceptable) — the old file keeps
  its last saved state.

Consequences: an imported or typed preset whose effects live in `user-effects` loads with
unresolved techniques until the next controller start, because only the controller and the
two picker paths populate the search path. A value changed within the 1-second save
debounce (`kPresetSaveDelaySeconds`, `:65`) is dropped by `preset_dirty = false` without a
save.

**Fix:** one `load_preset(runtime, path)` helper: `save_before_reload`, `mirror_preset_effects`,
`set_current_preset_path`, reload, clear dirty. Use it from all five call sites.

### ES-09 — `EffectSearchPaths` is rewritten every launch

`MSWindowsController.cpp:323-327`, `:415`:

```cpp
const std::string wanted = MS_STR(0x020f, ".\\reshade-shaders\\Shaders\\**");
set_value("EffectSearchPaths", wanted);
```

Any path the person added through ReShade's own settings or the add-on's advanced editor
(ADR 0041 retains search-path editing) is replaced on the next controller start, together
with `SkipLoadingDisabledEffects` and `NoEffectCache`. The effects in those folders vanish
and are also invisible to the duplicate scan, which reads the same (now rewritten) value.

**Fix:** preserve extra entries somewhere the single-glob workaround can still work — copy
their `.fx` into the mirror, or park them in `PrismShade.ini` and tell the person. At
minimum, log that the value was replaced.

### ES-10 — UTF-8 written, ANSI read

`append_loaded` writes `relative.u8string()` (`MSMenu.cpp:4185`). The controller reads it
as bytes and builds `std::filesystem::path(line)` (`:252-253`), which on Windows interprets
a narrow string in the active code page. The same pattern is used for `PresetPath` from
`ReShade.ini` (`:340-346`).

Any effect name or profile path outside ASCII (`C:\Users\José\...`,
`Éclat.fx`) fails `exists` and is skipped without a notice. A non-ASCII `PresetPath`
makes the preset mirror empty, so even ASCII effects lose their mirror for that session.

**Fix:** `std::filesystem::u8path(line)` and `u8path(value)` everywhere a UTF-8 string
becomes a path; keep the decoding in one helper.

### ES-11 — The four-component pack root can be the file

`MSWindowsController.cpp:196-214` and `:256-274`:

```cpp
int parts = 0;
for (const auto &part : relative) {
   root /= part;
   if (++parts == 4) break;
}
```

The catalog layout is `Community\<vendor>\<repo>\<rev>\...` (four or more components), so
this works there. A hand-made layout `Community\<pack>\<file>.fx` has three components;
the loop appends the **file name**, `root` becomes `Community\pack\file.fx`, and
`mirror_tree(source/root, target/root)` calls `create_directories` on a directory named
`file.fx`, finds `from` is not a directory, and links nothing. The preset effect is never
mirrored; an empty directory is left in the kit.

**Fix:** take the pack root only while it is a directory; if the accumulated path ends at a
file, use its parent. Or match the known `Community\<vendor>\<repo>\<rev>` shape
explicitly and fall back to the file's own folder.

### ES-12 — Library Load can copy a file onto itself, flatten it, or copy a whole pack

`refresh_library` scans both roots (`MSMenu.cpp:4167-4173`): `user-effects\Shaders`,
`user-effects` (flat), and **the kit's own `reshade-shaders\Shaders`**. Any loaded
technique is filtered out, but a kit effect that failed to compile (or is disabled in a
way that hides its techniques) is listed as "not loaded".

`add_library_effect` (`:4197-4257`):

- Community entry: `fs::copy(entry.root / root, target / root, recursive | overwrite)`
  (`:4215-4216`) — copies the whole pack root, not the chosen effect, while the UI says
  "compiles just that effect" (`:4297-4298`).
- Non-Community, nested entry: `copy_file(entry.source, target / entry.source.filename())`
  (`:4218-4219`) — writes a flat copy in the search root, so the same name now exists at
  two depths (see ES-03).
- Non-Community, kit-root entry: source and target are the same path. The standard says
  the result of copying a file onto itself is undefined; on Windows `CopyFile` fails with a
  sharing violation. Either way **Load** cannot do what the button promises for that row.

**Fix:** list only effects outside the search path; for a chosen effect copy its own file
plus pack headers (or the pack root when the effect needs siblings), never onto itself;
make the UI text match.

---

## Low

### ES-13 — `discard_mirror_copies` compares paths, not content
`payload.rs:313-360`. A `User` mirror is removed when every file exists beside it. If the
mirror copy was edited later (the mirror is a copy in some migration paths, not a link), the
newer content is deleted. Compare size/hash, or leave the folder alone and let the duplicate
scanner handle it.

### ES-14 — Addon mirror never refreshes and never prunes
`MSMenu.cpp:899` skips any existing target; `:890-919` has no prune. Replacing an effect in
`user-effects` does not update the in-session copy, so a preset switch can compile stale
content until the next controller start (which replaces the whole `User` tree). Fix: compare
mtime (the controller's `link_file` already does) and prune per pack.

### ES-15 — `loaded-effects.txt` dedupe by substring, no pruning
`MSMenu.cpp:4186-4187`: `existing.find(line)` treats `AA.fx` as present when `FXAA.fx` is
listed, and a path that is a prefix of another. Lines are never removed when the effect is
deleted. Split lines and compare trimmed entries; prune on delete or during the controller
mirror.

### ES-16 — Import refuses replacements and loses layout
`MSMenu.cpp:1317-1324`: an existing target counts as `present` and is never replaced, so a
new version of an effect cannot be imported (message: "already in the shaders folder").
`:1317` also flattens every file into one folder, so `#include "..\Shared\X.fxh"` breaks.
Accept a folder import or at least report the clash and offer replace.

### ES-17 — Unbounded mirror reads
`MSWindowsController.cpp:153-158` and `:236-241` read a preset or `loaded-effects.txt` to
the end with no cap. The import path already has a 4 MiB bound (`MSMenuModel.cpp:350`).
A corrupted file can exhaust memory before the first frame. Reuse the same limit.

### ES-18 — Uninstaller folds the entire staged library into the user folder
`tools/spoofed-installer.nsi:313-318` copies all of `pending-effects` to
`user-effects\Shaders\From an older kit`, including the shipped library and the controller's
`User` mirror. The result is a large duplicated library, including mirror copies that
`discard_mirror_copies` does not recognise under that name (`payload.rs:313-317` only looks
at `Shaders\User` and `Textures\User`). Fold only files the payload did not ship and skip
the mirror folders, as `harvest` tries to do.

### ES-19 — Hard-link refresh is mtime-only and removes before it writes
`MSWindowsController.cpp:78-89`. `current` is decided by target mtime ≥ source mtime, so a
file replaced with an older timestamp is never refreshed. If `CreateHardLinkW` fails and
`copy_file` also fails, the old target was already removed (`:85`) and the effect disappears
for the session. Link to a temporary name and replace on success, or at least compare size
before returning "current".

### Observation — `remove_all` failure is cleared
`MSWindowsController.cpp:145-148`: the error from `remove_all(target)` is reset by the
following `create_directories(target, error)`. If the old `User` tree cannot be removed, the
mirror proceeds over stale files; the preset mirror only prunes per pack, so deleted effects
can linger. Check both results and skip the mirror on failure.

---

## What is solid

- `MSEffectFiles::search_folders` merges duplicate entries and upgrades a folder listed with
  and without `**` to recursive; NUL and comma separators are both handled and tested
  (`MSMenuModelTests.cpp:667-681`).
- Duplicate grouping matches ReShade's exact-name rule, keeps the newest copy, and prefers
  the pack's own copy when timestamps tie (`MSEffectFiles.cpp:297-351`; test `:683-737`).
- `put_back` never overwrites a file that has taken the old place; it keeps the record line
  and reports the first error (`:419-459`).
- `keep_one_copy` refuses to move anything when the store itself would be searched
  (`MSMenu.cpp:2196-2203`).
- Payload extraction is path-safe (`enclosed_name` + `safe_relative`, tests at
  `payload.rs:467-475`), the extraction marker is length + head/tail hash (`:230-246`), and
  the mirror folders are excluded from adoption (`:407-414`, test `:477-512`).
- Preset import is bounded at 4 MiB, refuses files that do not look like presets, and
  numbers a name clash instead of overwriting (`MSMenuModel.cpp:407-511`).
- User effects are stored outside the kit, and the texture mirror prunes only names
  (`MSWindowsController.cpp:357`).

## Test gaps

- No portable test for `mirror_preset_effects` / `mirror_loaded_effects` /
  `mirror_tree`: the `..` root, the root-level loose effect, the three-component
  Community path, prune behaviour and the `remove_all` failure are all untested.
- No test for `add_library_effect` layout (`User` versus root versus flat), or for a Load
  of an entry scanned from the kit.
- `payload.rs` tests cover the mirror exclusion and the unique-file keep, but not a
  shipped-basename collision, a `target.exists()` collision, or a rename failure.
- No test for `append_loaded` dedupe/pruning, Save preset as overwrite, or the preset-switch
  paths that skip the mirror.
- `MSEffectFiles` has no test for a record-write failure or an absolute/`..` path in
  `moved.txt`.

## Not checked

- No live ReShade run, no Windows execution, no build. The single-glob `EffectSearchPaths`
  behaviour is taken from `docs/open-issues.md:144-147` and the comments in
  `MSWindowsController.cpp`; whether ReShade rescans after a preset re-select is taken from
  the code comment at `MSMenu.cpp:4247-4250`.
- The encrypted payload contents were not inspected; "shipped" means what the archive
  builder writes, as read through `payload.rs`.
- The Rust unit tests were not run.
- `MSMenuShell` rendering, the launcher Effects page and the installer UI were not opened;
  only their effect-file paths and writes were read.
