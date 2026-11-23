# Audit 28 — Style: dead code, duplication, naming, function length, comments

Read-only audit of `windows/` and `launcher/`. Nothing was edited, built, or run.
Every finding names the file and line it sits on. Method: full read of the large
translation units (`MSManualMap.cpp`, `MSMenu.cpp`, `MSDepthStub.cpp`,
`MSExternalDepth.cpp`, `MSWindowsOverlay.cpp`, `MSWindowsController.cpp`,
`MSLoaderInject.cpp`, `MSWindowsInjector.cpp`, `launcher/src-tauri/src/*.rs`,
`launcher/src/*`), plus repository-wide `git grep` for every symbol a finding
claims is unused or duplicated. Build output under `windows/build-*` was ignored
(it is untracked and `.gitignore`d, correctly).

Assessment up front: the code is more disciplined than most at this size. Comments
are overwhelmingly *why* comments, naming inside `windows/` is consistent per
module (`ms_*` / snake_case in the add-on, `ps_*` in the proxy, PascalCase only on
Win32 entry points), and the launcher UI is factored into real components. The ten
items below are the exceptions worth paying for — five of them remove code outright.

---

## Ranked findings

| # | Value | Area | One line |
|---|---|---|---|
| 1 | High | `MSManualMap.cpp` | `map_internal` is 2,532 lines in one function; ten banner-delimited stages already name the split |
| 2 | High | Preset list I/O | The `Techniques=` reader/writer and library mirror exist four times, with three different behaviours |
| 3 | High | Loaders | Remote read/write/protect and module/export lookup exist in three loaders under three names |
| 4 | High | Dead code | 181 lines of functions with no caller in the repository, plus their forward declarations |
| 5 | Med | Case folding | ASCII lowercase is hand-rolled 12 times in 5 files; a helper already exists in one of them |
| 6 | Med | Entry points | Nine functions average 416 lines (`external_command` 843, `prismshade_overlay_main` 821) |
| 7 | Med | Launcher UI | Five exported components/functions are never imported; one dead local in `start_session` |
| 8 | Med | Launcher HTTP | `dlss5::fetch` and `shaders::fetch_archive` are the same function twice |
| 9 | Med | Comments | Stale `[[maybe_unused]]` on live code, one comment on the wrong function, doc comments that restate the signature |
| 10 | Low | Launcher naming | Tauri commands mix three verb schemes; three places resolve the kit folder with different rules |

---

## 1 — `map_internal` is 2,532 lines and already knows its own stages

`windows/loaders/MSManualMap.cpp:3058-5590`

Ten stages are marked with banner comments and local scopes. Their sizes:

| Stage | Lines | Span | Size |
|---|---|---|---|
| 1 read file | 3060-3118 | 59 |
| 2 create section + map | 3119-3168 | 50 |
| 3 virtual-layout shadow | 3169-3192 | 24 |
| 4 entry RVA | 3193-3215 | 23 |
| 5 relocs/imports/export erase/cookie | 3216-3249 | 34 |
| 6 completion event | 3250-3258 | 9 |
| 7 payload + entry stub | 3259-3301 | 43 |
| bridge page | 3302-3626 | 325 |
| trampoline page (holds stage 8, "start the entry" at 4200) | 3627-4561 | 935 |
| 9 wait for completion | 4562-4650 | 89 |
| 10 restore the thread (`--dump` handling inside) | 4651-5590 | 940 |

Stages 9 and 10 are inflated by diagnostic branches that only run under
`PRISMSHADE_DUMP_*`-style flags; they are the reason the tail is 940 lines rather
than 60. The file's own header comment (`:35-46`) already lists the algorithm as
nine steps — the code outgrew the comment.

Cleanup: a `MapContext` holding `process`, `pid`, `image`, `nt`, `remoteBase`,
`control`, `bridge`, `trampolineBase`, `doneSequence`, then one function per stage
returning `bool`. Target roughly: `map_image`, `build_payload`, `start_entry`,
`wait_and_restore`. No behaviour change is needed to do it; the stages already do
not fall through except by shared locals.

Risk: this is the hottest, most fragile path in the repo. Extract mechanically,
one stage per commit, with `prismshade_map_bench` in between.

---

## 2 — The preset `Techniques=` list is parsed/written four times

| Site | What it does | Divergence |
|---|---|---|
| `windows/addon/MSMenu.cpp:850-920` | reads `Techniques=`, lowercases the filename after `@`, walks `user-effects`, copies matches into the live search path | copies, checks `exists` first |
| `windows/controller/MSWindowsController.cpp:142-223` | same parse and lowercase, same walk, links instead of copies, different root | `link_file` + `mirror_tree`, duplicate of the add-on logic |
| `launcher/src-tauri/src/dlss5.rs:489-527` | `split_list` / `edit_list_line`: add or remove one token, preserve order and line endings | removes, dedupes exact match, no case handling |
| `launcher/src-tauri/src/shaders.rs:225-257` | `add_preset_token`: append only, reimplemented with `replace_range` | never removes; case-sensitive; does not dedupe differently-cased duplicates |

Both C++ copies are named `mirror_preset_effects` and do different jobs (one
per-preset mirror, one per-session mirror); one is `static` in the controller, the
other is a file-scope function in the add-on. A reader grepping the name gets two
answers.

The behavioural gap is real, not cosmetic: the launcher can write
`Techniques=MyEffect@MyEffect.fx` while the C++ side matches by lowercased
filename. That only works because Windows is case-insensitive on the filesystem;
the string comparison itself is not.

Cleanup: one C++ helper (`preset_techniques(path)` returning
`vector<string>` of lowercased filenames) used by both mirrors; one Rust helper
(`edit_technique_list(&mut String, token, present)`) used by `dlss5` and
`shaders`. `edit_list_line` is already the more complete of the two Rust copies —
delete `add_preset_token` and call it.

---

## 3 — Remote process primitives are duplicated across three loaders

| Primitive | `MSManualMap.cpp` | `MSLoaderInject.cpp` | `MSWindowsInjector.cpp` |
|---|---|---|---|
| read | `read_remote` `:165-171` (NtReadVirtualMemory) | `read_remote` `:70-77` (ReadProcessMemory) | — |
| write | `write_remote` `:152-163` (NtWriteVirtualMemory) | `write_remote` `:79-86` | — |
| protect | `protect_remote` `:184-185` | `protect_remote` `:88-95` (VirtualProtectEx) | — |
| module base | `remote_module_base(pid, wchar_t*)` `:1337-1349` | same name, same body `:97-115` | `module_base(process, wstring, exactPath, error, retries)` `:30-54` |
| export | `remote_export_address(pid, module, name, out)` `:1354+` | `remote_export(process, base, name)` `:117+` | — |

The two `remote_module_base` bodies are the same toolhelp loop written with two
handle idioms (`Handle` RAII vs raw `CloseHandle`). The two export resolvers take
different inputs and return different types, so neither can replace the other as
written, but they answer the same question. `MSWindowsInjector`'s `module_base`
is the only one with retry/backoff and exact-path matching — the other two can
return 0 on a snapshot race and do.

Cleanup: one `windows/loaders/MSRemote.h/.cpp` owning a `RemoteProcess` handle and
`base(name)`, `export(base, name)`, `read`, `write`, `protect`. Pick one memory
primitive for the shared path (the direct-syscall layer is the stated posture,
`MSNtSyscall.h:5-15`), keep the raw-Win32 variant only where the syscall stub is
not linked in.

Naming: one function called `remote_module_base` and one called `module_base`
doing the same thing is how a future reader picks the wrong one.

---

## 4 — 181 lines of dead functions, all with zero callers

Verified with `git grep -w <name>` across `windows/`, `launcher/`, `tools/`,
`docs/`: each name appears only at its definition (plus the forward declaration
where noted).

| Function | Location | Lines | Notes |
|---|---|---|---|
| `draw_library` | `MSMenu.cpp:4278-4331` | 53 | superseded by `library_rows` `:2337-2374`; forward decl at `:2330` is `[[maybe_unused]]` |
| `draw_status_foot` | `MSMenu.cpp:4015-4034` | 19 | its own banner says the foot was removed; `:4050` says "the foot went away with the rest of the old chrome" |
| `scale_output_rect` | `MSWindowsOverlay.cpp:365-398` | 33 | `requested_output_height` is used, this consumer of it is not |
| `is_readable` | `MSDepthStub.cpp:871-879` | 8 | the stub's real checks are `SEH`-guarded reads, not `IsBadReadPtr` |
| `resolve_format` | `MSDepthStub.cpp:1239-1247` | 8 | `resolves_to_r32` at `:1225` is the live path |
| `put_u64` / `get_u64` | `MSDepthCodec.cpp:92`, `:102-108` | 1 + 6 | `put_u32`/`get_u32` are used; the 64-bit pair never was |
| `find_pool_callbacks_template` | `MSTpDispatch.cpp:656-704` | 48 | `dispatch_via_direct_tp` `:706` uses a different route |

Also dead with `draw_library`: the `library_search[64]` field
(`MSMenu.cpp:269`), read only inside the dead function, and the `[[maybe_unused]]`
forward declaration at `:2330` that exists solely to silence its own warning.

None of these are called from tests either, so removal is zero-risk. `is_readable`
and `resolve_format` sit inside the stub's file-wide anonymous namespace, so no
external consumer can exist.

---

## 5 — ASCII case folding is hand-rolled 12 times in 5 files

| File | Lines |
|---|---|
| `windows/addon/MSMenu.cpp` | 876, 894, 2349, 3785, plus `ascii_lower` defined at 4094 (after all its callers) |
| `windows/addon/MSMenuModel.cpp` | 304, 335, 339, 371, 856 |
| `windows/addon/MSEffectFiles.cpp` | 23-30 (`lowercase`) |
| `windows/controller/MSWindowsController.cpp` | 177, 192 |
| `windows/hardening/MSSpoof.cpp` | 95 |

Two idioms: the `c >= 'A' && c <= 'Z'` loop and `std::tolower` with an `unsigned
char` cast. They agree on ASCII, so this is duplication rather than a bug — except
that `MSMenuModel.cpp:335` and `:371` mutate in place and `:304` compares, so the
copies are not even the same operation with different names.

`MSMenuModel` is already a static library (`CMakeLists.txt:105`) linked into the add-on at `CMakeLists.txt:464`, and owns
`same_ignoring_case`; `MSMenu::ascii_lower` belongs there as `lower_ascii`, with
`MSEffectFiles::lowercase` and the controller's inline loops calling it. MSSpoof
is a separate static library and can keep its own (one copy).

Note: `MSMenu.cpp:4094` defining the helper 700 lines after the first hand-rolled
copy at `:876` is the tell — the helper was added later and the old sites were
never revisited.

---

## 6 — Nine functions over 170 lines; three command entry points over 800

| Function | Location | Lines |
|---|---|---|
| `external_command` | `MSExternalDepth.cpp:1056-1899` | 843 |
| `prismshade_overlay_main` | `MSWindowsOverlay.cpp:648-1469` | 821 |
| `capture_start` | `MSDepthCapture.cpp:1150-1592` | 442 |
| `run_init` | `MSDepthStub.cpp:3908-4282` | 374 |
| `prismshade_controller_main` | `MSWindowsController.cpp:1147-1447` | 300 |
| `prismshade_inject_main` | `MSWindowsInjector.cpp:600-896` | 296 |
| `install_context_capture` | `MSManualMap.cpp:1050-1301` | 251 |
| `resolve_remote_hook_targets` | `MSManualMap.cpp:2384-2624` | 239 |
| `watch` | `MSWindowsController.cpp:881-1059` | 178 |

`external_command` is a linear script (parse args → attach → start server → load
ReShade → wait for swapchain → loop → dumps) with no subcommands, so the split is
by phase, not by dispatch. `prismshade_inject_main` is one long `if` chain over verbs (`dump`, `rehunt`,
`arm`, `hold`, `poolprobe`, `loadlib`, `launchsection`, `bringup`, `setmode`,
`manual`, `probe`, `runtime`, `watch`) and would read better as a
`{name, function}` table plus one function per verb — the argument parsing of
each verb is already separable. `prismshade_controller_main` is the same problem
with flags (`--watch`, `--observe`, `--attach`, `--prepare`, `--depth`, …)
instead of verbs.

`watch` is the one to do first: its 178 lines contain a process-exit branch, a
windowless watchdog, adoption of new clients, preparation, and renderer restart,
all inside one `while` and one `try`. Extracting the body of the per-session
`else` branch alone removes about 70 lines.

Do not split `prismshade_overlay_main` purely by line count — it is one window's
lifetime and the locals are shared. It already has one clean boundary: setup runs
to `:843`, the frame loop begins at `:844`. Extract the setup half into
`open_overlay_window` and leave the loop as the function's body.

---

## 7 — Launcher: five exports nobody imports, one dead local

| Symbol | Location | Lines |
|---|---|---|
| `Modal` | `launcher/src/components/Modal.tsx:15-62` | 48 | never imported; `styles.css:1524` keeps its styles alive |
| `Aurora` | `launcher/src/components/Shader.tsx:49-72` | 24 | `Backdrop` and `Panel` are used, `Aurora` is not |
| `Tip` | `launcher/src/components/controls.tsx:111-124` | 14 | no caller; `@radix-ui/react-tooltip` is imported only for it |
| `useNow` | `launcher/src/hooks/useNow.ts:3-9` | 7 | whole file unused |
| `colourOfImage` | `launcher/src/colour.ts:52-90` | 39 | `dominantColour` is used, this wrapper is not |

In `launcher/src-tauri/src/lib.rs:219-221`:

```rust
let scanning = dir.clone();
let running = tauri::async_runtime::spawn_blocking(move || {
   let _ = scanning;
```

`scanning` is cloned only to be dropped. The closure does not need `dir`, so both
lines can go.

Not dead, despite looking it: `devPreview.ts` and `DemoBar.tsx` — both are
dynamically imported behind a flag at `main.tsx:18-19`.

---

## 8 — Two Rust HTTP fetchers with the same shape

`launcher/src-tauri/src/dlss5.rs:194-214` and
`launcher/src-tauri/src/shaders.rs:304-311`.

Identical structure: `ureq::AgentBuilder::new().timeout(..).build()`, `.get(url)`,
`.set("User-Agent", ..)`, `.into_reader().take(limit + 1).read_to_end`,
length check, `Ok(bytes)`. Differences: 120 s vs 60 s timeout, different UA
strings, different error wording, and the limit is a parameter in one and the
module constant in the other.

Cleanup: `launcher/src-tauri/src/http.rs` with
`fetch(url, user_agent, limit, timeout)`. Both call sites keep their own error
prefix. This also gives the two download paths one place to add retry or proxy
handling later.

---

## 9 — Comments and attributes that now lie

The codebase passes the "why not what" test almost everywhere; these are the
places where a comment actively misleads.

1. `MSWindowsController.cpp:142` and `:228` — `[[maybe_unused]] static void
   mirror_preset_effects` / `mirror_loaded_effects`. Both are called at `:353-354`
   inside the live `apply_session_settings` path. The attribute suppresses a
   warning that cannot fire, and tells every reader these are dead. Remove the
   attribute, not the functions.
2. `MSMenu.cpp:2330` and `:4278` — the same attribute on genuinely dead
   `draw_library`. Here the fix is the opposite: delete the function (finding 4).
   Two opposite meanings for the same marker in one repo is the actual defect.
3. `launcher/src-tauri/src/lib.rs:114-117` — "The name the greeting uses. The
   Windows account name is what a person sees on their own machine…" sits directly
   above `fn roblox_targets()`. The comment for `account_name` (`:125`) is at
   `:114`; a second comment ("What can be booted…") is also at `:117`. Move the
   greeting comment down one function.
4. `MSMenu.cpp:4013-4014` — doc comment describing the pane foot, on
   `draw_status_foot`, which nothing calls. The live `draw_depth_pill` comment at
   `:4048-4050` explains the foot "went away with the rest of the old chrome",
   which contradicts the comment 34 lines above it.
5. `MSMenuShell.h:151` and `:155` — two adjacent row helpers carry the identical
   doc line "Returns true when `value` changed." `shell_combo_row` additionally
   clamps `*value` into `[0, count-1]` before drawing
   (`MSMenuShell.cpp:1080`), which the doc does not mention and a caller passing
   a stale index needs to know. Same pattern at `MSDepthProbe.h:40` ("Returns
   true when the depth is validated") and `MSNtSyscall.h:88` ("Returns the number
   written (0 on failure)") — the signature already says this; the failure mode
   is what a caller needs.

No action needed on the rest: `MSManualMap.cpp`'s 362 `log()` lines and the long
run-history comments (e.g. `:3450`, `:3790`, `:5409`) are why-comments recording
measurements, which is exactly what the house style asks for. Removing them would
cost the next debugger the most valuable thing in the file.

---

## 10 — Launcher naming drift and two kit-folder resolvers

Command names in `lib.rs` use three schemes side by side:

| Scheme | Examples |
|---|---|
| `get_`/`save_` | `get_settings` `:110`, `save_settings` `:133` |
| noun + `_status` | `kit_status` `:142`, `session_status` `:187`, `roblox_status` `:176`, `offsets_status` `:394` |
| noun + verb | `captures_list` `:449`, `capture_presets` `:454`, `capture_set_preset` `:462` |
| verb + bare | `open_overlay` `:432`, `stop_session` `:443`, `open_place` `:526` |

`captures_list` vs `capture_presets` is the sharpest: one pluralises the noun, the
other does not, and they are adjacent. The frontend mirrors both names in
`api.ts`, so any rename touches two files per command and nothing else.

Three ways to resolve the kit folder:

```rust
fn kit_dir(app: &AppHandle) -> Result<PathBuf, String>            // :60  payload first
async fn session_status(...)  let dir = load_settings(&app)?.kit_dir  // :188 payload ignored
fn dlss_kit(kit_dir: Option<String>) -> Option<PathBuf>           // :569 raw dir check
```

`start_session` uses `kit_dir` (the embedded payload wins); `session_status`
reads the stored setting directly, so on a self-contained build it can look for
logs in a folder the session is not using; `dlss5_status`, `dlss5_download` and
`dlss5_install` use whatever path the UI sent through `dlss_kit`. `session_status`
calling `kit_dir(&app)?` makes all three agree, and the DLSS commands should take
`kit_dir(app)?` rather than a UI-supplied path — one line each.

Also in the launcher: `colour.ts`/`dominantColour`/`AccentPicker`'s "Accent
colour" use British spelling, while user-facing copy (`Onboarding.tsx:99`,
"choose colors") uses American. The C++ side is uniformly `color`
(`MSColorScale`, `MSMaterialColor`). Pick one for user-visible strings; the
module name is not worth a rename on its own.

---

## Checked and clean

- No checked-in build artefacts: `windows/build-msvc/` and
  `windows/build-hardened/` are untracked and ignored (`.gitignore:7-8`).
- No duplicate selectors across `styles.css` / `theme.css` / `windows.css` /
  `effects.css` (411 selectors, none defined in more than two files).
- The launcher pages (`Settings.tsx`, `Diagnostics.tsx`, `Dlss.tsx`) use the
  shared `controls.tsx`/`Dropdown`/`WizardShell` components rather than
  re-implementing rows; no copy-paste markup of size.
- `api.ts` is a thin, consistent invoke wrapper; the only defect is the command
  naming it mirrors (finding 10).
- Per-module prefixes (`ms_`, `ps_`, `MS*`) are applied consistently; no mixed
  PascalCase/snake_case *within* a module outside the sites in finding 5.
- Tests are not audited for style here; `windows/tests/test_repository_coverage.py`
  already enforces its own coverage rules.
