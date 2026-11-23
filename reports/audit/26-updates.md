# Audit 26 — Update and version path

Read-only audit of the Windows distribution's update and version semantics: what
identifies a build, how a re-run setup replaces the previous one, what survives it,
and what happens to the kit, the person's effects, DLSS and the uninstall state.

Date: 2026-11-23. No code was changed. Two evidence bases:

- static reading of `tools/spoofed-installer.nsi`, `tools/build-spoofed.ps1`,
  `launcher/src-tauri/src/{payload,kit,lib,control,dlss5,shaders,settings,offsets,processes}.rs`,
  `windows/controller/MSWindowsController.cpp`, `windows/addon/MSMenu.cpp`, and the
  git history of the payload gate;
- the shipped artefact `out/spoofed/PrismShade.exe` (24,808,448 bytes), unpacked with
  the build's own `--extract-kit` into a temp folder: 15 files plus
  `reshade-shaders/` (49 files, 9.44 MB). No `injector.exe` is present.

Where a finding's mechanism is already audited in detail by a sibling report
(`16-dlss.md`, `17-installer.md`, `25-effects-storage.md`), this report cites it and
records only the update-specific delta. Nothing here repeats a sibling finding
verbatim.

---

## Scope

| Area | Files |
|---|---|
| Build identity and packaging | `tools/build-spoofed.ps1`, `launcher/src-tauri/Cargo.toml`, `launcher/package.json`, `tauri.conf.json` |
| Payload container, stamp, extract | `launcher/src-tauri/src/payload.rs` |
| Installer / upgrade / uninstall | `tools/spoofed-installer.nsi` |
| Kit lifecycle and exit | `launcher/src-tauri/src/{lib,control,kit}.rs` |
| Effects adoption and staging | `payload.rs`, `spoofed-installer.nsi`, `shaders.rs`, `25-effects-storage.md` |
| DLSS reapply and journal | `launcher/src-tauri/src/dlss5.rs` |
| Per-user state outside the kit | `settings.rs`, `offsets.rs`, `captures.rs`, `MSWindowsController.cpp` |

Not examined: a live install, an NSIS-produced uninstaller run, multi-user
elevation, and the signed-release path (there is no signing key here). Claims that
depend on those are marked **verify**.

---

## What "update" means in this product

There is no updater. There is no update check, no manifest and no in-app repair.
An update is: the person runs a newer `PrismShade-Setup.exe` over the old install.
The kit itself is not updated in place — it is unpacked from the new executable at
each start and deleted at each exit.

```
build      kit -> zip -> PSA1 (AES-256-GCM, build id as AAD) -> .pskit section
setup      kill some names; stage old shaders -> pending-effects; RMDir kit;
           write PrismShade.exe; write HKLM uninstall entry (DisplayVersion 0.1.0)
first run  read own .pskit; authenticate; extract to %LOCALAPPDATA%\PrismShade\kit;
           write .payload; adopt pending; reapply DLSS
exit       stop_session() posts WM_CLOSE (no wait); discard() removes the kit
```

Consequences that shape every finding below:

- "installed" state that lives inside the kit is session state, not user state.
- the only durable stores are `user-effects`, `loaded-effects.txt`, `dlss5`,
  `cache`, `offsets`, `Settings.json`, `Videos\PrismShade Captures`, and Documents.
- the payload stamp is a cache marker for a folder that is deleted by design at
  the end of every run; it can only ever matter after an abnormal exit.

---

## Version surface

| Surface | Value now | Source | Consequence |
|---|---|---|---|
| Launcher package | 0.1.0 | `package.json:4`, `tauri.conf.json:4`, `Cargo.toml:3` | identical for every build |
| App info | `CARGO_PKG_VERSION` = 0.1.0 | `lib.rs:102` | the UI cannot name the build |
| Setup `DisplayVersion` | 0.1.0 | `spoofed-installer.nsi:32`, `:268` | Apps list never changes |
| `VIProductVersion` | 0.1.0.0 | `:52` | file properties frozen |
| Payload build id | `build-<yyyyMMddHHmmss>` | `build-spoofed.ps1:432` | used only as AEAD associated data (`payload.rs:61`); never parsed |
| Kit identity | length + FNV-1a over first/last 64 KB | `payload.rs:196`, `230-246` | content-shaped, not a version |
| Client build key | `<TimeDateStamp>-<SizeOfImage>` | `offsets.rs:37-39` | correct, and unrelated to app version |

The setup receives only `OUTFILE`, `SOURCE_EXE`, `ICON_FILE`, `ART_DIR` and
`ANSEL_DIR` from the build script (`build-spoofed.ps1:486-491`). No version flows
from the build to the installer, and nothing flows back from the payload to the
app.

`reports/Software protection at scale.md` recommends a signed manifest with
`{version, sha256, min_version, expires_at}`. None of that exists. The practical
effects are in U1.

---

## Survival matrix

What happens to each kind of state on each event. "Kit" means
`%LOCALAPPDATA%\PrismShade\kit`.

| State | Normal exit | Crash / kill | Upgrade, new build launched | Upgrade, never launched | Reinstall | Uninstall, Keep on | Uninstall, Keep off |
|---|---|---|---|---|---|---|---|
| Kit binaries | removed (partial if a child is slow — 17 D1) | left; re-extracted next start | replaced | still old until launch | replaced | removed | removed |
| Installed effects (`user-effects`) | kept | kept | kept, plus adopted legacy | kept; legacy sits in `pending-effects` until the next setup wipes it (17 A3 / 25 ES-05) | kept | kept | deleted after optional copy |
| Loose imports at `user-effects` root | kept | kept | kept | kept | kept | kept | deleted with the folder |
| Effects enabled from the in-game menu (`loaded-effects.txt`) | kept | kept | kept | kept | kept | **kept** | **kept** (orphan) |
| Effects enabled by the launcher Effects page | **lost** (written into the kit preset) | lost | lost | n/a | lost | lost | lost |
| Fixed look / saved presets | **lost** (kit preset and preset folder — 17 A1) | lost | lost | lost | lost | lost | lost |
| User `ReShade.ini` edits in the kit | **lost** | lost | lost | lost | lost | lost | lost |
| DLSS install (files + technique) | removed with the kit, re-applied next start | removed, re-applied next start | re-applied from cache | still old until launch | re-applied if `dlss5\state.json` survived (see U2) | **re-applied** if state survived | same |
| DLSS downloads and journal (`dlss5`) | kept | kept | kept | kept | kept | **kept** | **kept** |
| Offsets cache | kept | kept | kept (keyed by client build) | kept | kept | kept | kept |
| Captures (`Videos\PrismShade Captures`) | kept | kept | kept | kept | kept | kept | kept |
| Launcher settings (`%APPDATA%`) | kept | kept | kept, including a stale `kitDir` | kept | kept | **kept** | **kept** |
| Kit logs (`kit\logs`) | removed with the kit | left until next start | lost | n/a | lost | removed | removed |
| Fallback logs (`PrismShade\Logs`) | kept | kept | kept | kept | kept | removed | removed |

Two rows are the whole update story for a person: the look is disposable, the
effects are not. That is the intended split, but only one half of it is written
down (`docs/open-issues.md:136-164`), and the preset half has no surviving
mechanism at all (17 A1, U7).

---

## Findings

Ranked by what they cost a person during an update. U2, U3 and U5 are additions
to the sibling reports; U1 and U4 expand findings recorded there.

### U1 — Medium — no build identity, so no update can be reasoned about

Expands `17-installer.md` X5 (hard-coded version strings) into the version path.

- Setup, app and file properties all say 0.1.0 forever (table above). Windows'
  Apps list cannot tell a 2025 build from a 2026 build, and neither can a support
  conversation.
- The payload's build id is authenticated but never read after decryption
  (`payload.rs:45-66`); nothing compares the payload the exe carries with the kit
  on disk, because the kit is always regenerated.
- No manifest, no signature over a manifest, no `min_version`, no monotonic
  check, no downgrade warning. Running an older setup over a newer install simply
  replaces the exe (`spoofed-installer.nsi:246-275`); the payload stamp then
  mismatches and the older kit is extracted. That is a working downgrade with no
  notice.
- The uninstall entry carries no `DisplayVersion` that changes, so a "newer
  version installed" prompt is not possible either.

This is not a security finding on its own — there is no update channel to attack —
but it blocks every future update mechanism, and it makes "which build is this?"
unanswerable from inside the product. The fix is small: one version constant
injected into `Cargo.toml`, the NSIS defines and the payload build id, surfaced in
`AppInfo`, and a stored installed-build id under `%LOCALAPPDATA%\PrismShade\`.

**verify:** whether `build-spoofed.ps1` is ever invoked with a version argument
from CI; nothing in the tree does.

### U2 — Medium — the DLSS enabled flag is not update state, so reapply turns it back on

`state.json` records `{"installed":true,"mode":"..."}` only
(`dlss5.rs:582-587`). `set_enabled` patches the preset and writes nothing
(`:715-718`). `install` always finishes with `set_technique(kit, true)`
(`:674-677`), and `reapply_if_installed` calls `install` (`:705-713`) whenever the
kit has been extracted — which, because the payload gate never matches (U4), is
every start.

So:

1. person installs DLSS 5;
2. presses "Turn DLSS 5 off" (`Dlss.tsx:204`);
3. closes and reopens the app;
4. `reapply_if_installed` re-adds `DLSS5_Feed@DLSS5_Feed.fx` to `Techniques=`
   and the page shows it on again.

The same happens on every real update. `16-dlss.md` covers reapply failures (D9)
and the wholesale `OptiScaler.ini` rewrite (D13/D15); this is the missing piece:
the person's on/off choice has no durable record, so update recovery cannot
respect it.

Fix: add `enabled` to `state.json`, have `set_enabled` write it, and have
`install` take the desired technique state instead of assuming on.

### U3 — Medium — the DLSS journal is not scoped to a build, so an update makes old backups current

`Journal::remember` dedupes by absolute target path (`dlss5.rs:450-472`). The kit
path is constant across builds (`payload.rs:146-149`), so after an update every
target is "already journaled" and no new backup is taken. `reapply_if_installed`
then copies the new build's files over targets whose backups were taken from the
**previous** build.

Remove after an update therefore restores:

- the previous build's `PrismShadePreset.ini` — technique list and order from
  the old build, including entries the new build may not ship;
- the previous build's `ReShade.ini` — every key the controller does not own
  (`MSWindowsController.cpp:377-419` rewrites only `EffectSearchPaths`,
  `SkipLoadingDisabledEffects`, `NoEffectCache`, `IntermediateCachePath`), so
  input bindings and window state revert;
- an `OptiScaler.ini` from before the first install, which is at least intended.

`16-dlss.md` D9 records the within-one-install version of this ("a restore is a
snapshot, not a merge"). The update case is worse: the snapshot is from a
different build, and the person has no way to tell.

Fix: stamp the journal with the payload identity and either re-backup on mismatch
or drop the journal on upgrade (the kit is regenerated anyway; only the
person's own files need preserving, and they are not journal targets).

### U4 — Medium — the payload stamp gate is dead, and the marker is not an integrity check

`payload::kit()` reuses an extracted kit only when

```text
folder.join("injector.exe").is_file()
   && fs::read_to_string(&stamp) == wanted
```

(`payload.rs:197-201`)

The gate was written when the kit shipped `injector.exe` (`d42fea6`, 2026-11-22,
whose build script copied it). `df35ae8` (2026-11-23) replaced the six kit
executables with `PrismShadeRuntime.exe` and dropped it from the staging list
(`build-spoofed.ps1:213-230`). The extraction above confirms it: no
`injector.exe`.

So the marker is written at `payload.rs:211` and never honoured. A kit left by a
crash, a killed process or a failed discard is always wiped and re-extracted. Safe,
but the cache path exists in the code and has never run in the shipped shape.

Two things matter for the fix:

- the marker is `length + FNV-1a(first 64 KB + last 64 KB)` (`:230-246`). Same
  length with a different middle collides. It is a cache key, not a signature.
- it lives in a user-writable folder next to the files it validates. Right now the
  always-false gate accidentally prevents a planted kit from being executed by the
  elevated launcher; restoring the gate without an integrity check would remove
  that accident. `17-installer.md` B1 already records the general exposure of
  running the kit from `%LOCALAPPDATA%`.

Fix direction: key reuse on a file the kit actually ships, and derive the key from
the authenticated payload (or store it outside the kit). Do not treat a matching
marker as proof the folder is intact.

Cross-ref: `17-installer.md` A1 and E2 (the same stale name), `17-installer.md`
D1 (every kit delete is fire-and-forget).

### U5 — Low — session status reads the pre-update kit folder

`session_status` reads `load_settings(&app)?.kit_dir` directly (`lib.rs:188`),
while `kit_status` and `start_session` prefer the embedded payload
(`lib.rs:145`, `:61`). Upgrading a folder install to the single-file build leaves
`Settings.json`'s `kitDir` pointing at the old folder for as long as that folder
still exists: `sanitized` drops a `kitDir` only when it is absent or not a
directory (`settings.rs:128-142`), and nothing clears a path that is still valid.

On a clean single-file install the setting is `None`, so `session_status` falls
back to the name `overlay.exe` and a null dir (`lib.rs:191-199`) instead of the
kit it is actually running from.

Fix: one resolver (`kit_dir`) for every command.

### U6 — Low — extraction has no lock and no staging

`EXTRACTED` is a `OnceLock` (`payload.rs:185`): one process only. Two launcher
instances over the same folder run `remove_dir_all` + `create_dir_all` + `extract`
concurrently (`:203-209`), with one deleting while the other writes. `--extract-kit`
into the live folder has the same exposure.

ADR-0048 asked for a file lock and a staged replacement (`docs/adr/0048-...md:16-18`).
Neither exists. The crash-left kit makes a retry common enough that a double launch
is not exotic. No single-instance plugin is registered (`lib.rs:639-691`), so two
copies can run; **verify** on a live build.

### U7 — Low — effects enabled by the launcher die with the kit, but menu-enabled ones do not

`install_shaders` adds each installed technique to the kit preset
(`shaders.rs:193-209`, `259-283`). The preset is inside the disposable kit, so the
enabling is lost at exit or upgrade. The in-game menu's enable path persists to
`%LOCALAPPDATA%\PrismShade\loaded-effects.txt` (`MSMenu.cpp:4180-4195`), which the
controller mirrors every session (`MSWindowsController.cpp:233`, `349-357`).

Same product, two records, one of them disposable. `17-installer.md` A1 covers
the preset loss generally and `25-effects-storage.md` ES-06/ES-08 the store split;
the update-specific consequence is that a launcher install looks successful and
silently stops applying on the next start.

Fix: write launcher enables into `loaded-effects.txt` (or move the preset out of
the kit), not into the kit's preset.

### U8 — Info — the update path has no test

`cargo test --lib` covers `safe_relative`, `harvest`, `discard_mirror_copies` and
the "no payload" case (`payload.rs:463-541`), and the DLSS list-line editor
(`dlss5.rs:843-932`). Not covered:

- the stamp gate matching or not matching;
- extraction failure leaving no stamp;
- `adopt_pending` / `--extract-kit` idempotency;
- `reapply_if_installed` across a simulated update (new kit, same `dlss5` root);
- a failed journal backup;
- the NSIS staging, the pending fold, or the uninstall.

The only live DLSS test is `#[ignore]` and network-bound (`dlss5.rs:892-923`).
The installer has no test in `tools/`. The update path is the one part of the
product where a defect only shows up after the previous build is gone, so it is
also the most expensive place to have no simulation.

---

## Owned elsewhere

Mechanics this report depends on but does not restate. Listed so a reader of the
consolidated audit can find the detail once.

| Mechanism | Where it is audited |
|---|---|
| Installer kill list omits `PrismShadeRuntime.exe`; locked kit breaks the next launch | `17-installer.md` C1 |
| `taskkill /IM eurotrucks2.exe` kills the actual game; generic names | `17-installer.md` C2 |
| Client is never stopped before the kit delete | `17-installer.md` C3 |
| `stage_effects` deletes `pending-effects` before staging | `17-installer.md` A3, `25-effects-storage.md` ES-05 |
| Adoption matches shipped files by basename, then deletes staging | `17-installer.md` A7, `25-effects-storage.md` ES-04 |
| Portable/unregistered install is deleted without staging | `17-installer.md` A6 |
| Uninstaller folds the whole staged library into `user-effects\Shaders\From an older kit` | `25-effects-storage.md` ES-18 |
| Uninstaller kills nothing; deletes the registry anyway | `17-installer.md` C4/C5 (IDs differ between its summary and body) |
| Uninstall leaves DLSS downloads, cache, offsets, settings, WebView2 | `17-installer.md` X1 |
| Effects page counts only `*.fx` | `17-installer.md` A5 |
| Every kit delete ignores its result | `17-installer.md` D1 |
| DLSS journal fails open on backup error; restore errors ignored | `16-dlss.md` D3, D2 |
| DLSS journal is not durable during install; reapply swallows errors | `16-dlss.md` D4, D9 |
| Reapply rewrites `OptiScaler.ini`; copies the runtime set every launch | `16-dlss.md` D13, D15 |
| No serialisation for DLSS install/remove/download | `16-dlss.md` D16 |
| Presets and ReShade settings live in the kit and do not survive | `17-installer.md` A1 |
| Mirror cleanup compares names, not content | `17-installer.md` A8, `25-effects-storage.md` ES-13 |

Nothing in this audit contradicts those reports; U2, U3, U5 and U6 are additions,
U1 and U4 are expansions, and U7 is a consequence of a mechanism recorded there.
U8 is the coverage gap that would have caught the update-specific ones.

---

## What is right

- The payload is authenticated, not just obfuscated: a modified byte fails the GCM
  tag, the build id is associated data, and the plaintext is zeroed on every exit
  path (`payload.rs:45-66`, `248-266`). An update cannot smuggle files past the
  container.
- Extraction is ordered so a failed attempt is retried: files first, marker last
  (`:203-211`).
- Archive paths cannot escape the kit (`:168-180`, `:435`), with unit coverage.
- `pending-effects` is a move, not a copy (`nsi:210`), so the migration costs no
  extra disk and the launcher can finish it without the window (`payload.rs:365-374`).
- Adoption preserves the relative layout and excludes the controller's mirror
  (`:410-414`), which is the difference between a library and a duplicate tree.
- The uninstaller asks before deleting and writes the Documents copy before it
  touches the folder (`nsi:127-136`, `301-328`); a silent uninstall keeps
  everything and writes nothing.
- The offsets cache is keyed to the Roblox build and stored outside the kit
  (`offsets.rs:37-39`, `66-73`), which is exactly how update-surviving state should
  be shaped.
- DLSS journals before overwriting (`dlss5.rs:450-485`), so the rollback exists in
  principle even where the update scoping is wrong (U3).

---

## Release checklist for this path

What to run against a real build before it ships, because none of it is automated
(U8). Each line is one failure mode above.

1. `PrismShade.exe --extract-kit %TEMP%\k`; list it. Confirm every file the launcher
   gates on is present (this catches U4 class of bug).
2. Install over a live session (launcher open, overlay running). Expect a refusal
   or a clean stop — never a half kit and "Choose the kit folder first."
3. Put a legacy effect named `Bloom.fx` in the kit's `reshade-shaders`, upgrade,
   launch. It must arrive in `user-effects` at its original relative path.
4. Upgrade twice without launching between. The first upgrade's staged library must
   still be there for the second to adopt.
5. Install DLSS 5, press "Turn DLSS 5 off", close, reopen. It must still be off.
6. Install DLSS, upgrade, then Remove. No previous-build `ReShade.ini` or preset
   may be restored into the new kit.
7. Uninstall with effects. Check: `user-effects` kept, Documents copy written,
   `dlss5` gone (or state cleared), registry gone, program folder gone.
8. Reinstall after an uninstall. Nothing must reinstall itself without a click.
9. Launch two copies at once from a cold start. No interleaved extraction.
10. Record the version shown by Apps, the file properties and the launcher. They
    must be the same string, and it must be the build's.

---

## Not verified

- A live NSIS run: every staging, kill and uninstall claim is static plus the NSIS
  semantics in the script's own comments.
- The elevated install's `%LOCALAPPDATA%` when the invoking account differs from the
  administrator account (`17-installer.md` B2 covers the risk).
- Whether a running `PrismShadeRuntime.exe` actually blocks `File::create` for each
  kit file in the order extraction reaches them. The sharing behaviour is standard
  Windows image mapping; the exact set that survives a partial delete is not
  measured here.
- Whether Tauri's `RunEvent::Exit` can be delayed by a child process. `discard` runs
  in the handler; the observed timing assumption (that children may still hold
  files) is inferred from `PostMessageW` semantics, not timed.

---

## Fix order

1. U4 with U1: make the reuse key real and make the build name real. They are the
   two ends of the same "what is on disk" question.
2. U3 then U2: scope the DLSS journal to a build, then make `enabled` durable.
   Both are small and both prevent a silent state change after an update.
3. U5 and U7: one kit resolver, and one effect-enable record.
4. U6: a lock file plus extract-to-staging, as ADR-0048 already specifies.
5. U8: a scripted upgrade test from a fixture kit, run in `tools/`, covering the
   checklist above.
