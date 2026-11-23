# Audit 16 — DLSS 5 installer, modes, journal and reapply

Read-only audit. No source file was edited. Nothing was built or run against a game.
Findings are read from the code, the upstream release metadata and one downloaded
release archive (614 KB). Every claim names the file and line it lives on.

Scope:

| File | Lines | Role |
|---|---|---|
| `launcher/src-tauri/src/dlss5.rs` | 933 | the whole feature: downloads, journal, install, remove, reapply, status |
| `launcher/src-tauri/src/lib.rs` | 60-69, 94-107, 142-152, 567-630, 681-690 | Tauri commands, kit resolution, exit discard |
| `launcher/src-tauri/src/payload.rs` | 146-217 | kit path, extraction, reapply call site |
| `launcher/src/pages/Dlss.tsx` | 29-320 | the page and its claims |
| `launcher/src/api.ts` | 259-305 | command surface |
| `windows/addon/MSMenu.cpp` | 3773-3880, 3934-3976, 4333-4341 | in-game DLSS page and mode read |
| `windows/controller/MSWindowsController.cpp` | 490-523 | early-overlay-exit recovery |
| `docs/open-issues.md` | 178-186 | the written claim |

Upstream state was checked on 2026-11-23:

- Feeder `v2.0.0` asset digest is `fa41fe2c…d62584`, identical to `FEEDER_SHA`;
  the downloaded zip is 614,299 bytes and contains `dlss5-feed.addon64` and
  `reshade-shaders/Shaders/DLSS5_Feed.fx`. The fx declares `technique DLSS5_Feed`
  and the built-in motion estimator under `DLSS5_MV_PROVIDER=5`.
- Both RankFTW runtime release assets carry the digests pinned in `RUNTIME_SOURCES`:
  `aaba83b2…a3ba37` (30,263,723 bytes) and `ddb64e55…50ca54` (116,658,260 bytes).
- The OptiScaler-NR latest release is `v0.8.93`, zip 130,488,757 bytes, API digest
  `8003065d…d2f5fc`. The code does not pin the tag or that digest; it trusts the
  API's digest field on whatever `latest` returns.

Nothing in this audit ran `cargo test`; the ignored network tests in `dlss5.rs:880-923`
were not executed.

---

## Ranked summary

| # | Sev | Area | Finding |
|---|---|---|---|
| D1 | High | mode 5 | The neural consumer is deliberately never loaded, so "DLSS 5" runs plain DLSS/DLAA while every surface says neural rendering is installed |
| D2 | High | removal | `remove` ignores every restore error, then deletes the journal, state and all backups — one locked file destroys the rollback record |
| D3 | High | journal | `remember` fails open: a failed backup is silent and the target is overwritten anyway |
| D4 | High | journal | The journal is saved once, after all writes; a crash or mid-install error leaves files installed with no record, and the next install backs up the DLSS file as the "original" |
| D5 | Med | install | Missing runtimes/neural are silently skipped; install writes state and reports success with pieces absent |
| D6 | Med | winmm | `dlss5.rs`, the controller and the in-game page disagree about what the neural runtime is; the controller can rename a file this feature no longer creates |
| D7 | Med | journal | Journal load and save are non-atomic and error-blind; a torn journal makes Remove a no-op that still deletes state and backups |
| D8 | Med | config | `patch_ini` treats any read failure as an empty file and rewrites it, discarding the rest |
| D9 | Med | reapply | `reapply_if_installed` swallows the install error; a failed reapply leaves a remembered install with no files and no message |
| D10 | Med | downloads | 120 s whole-request timeout is below what a 116 MB archive needs on a slow link |
| D11 | Med | downloads | Neural is an unpinned moving `latest` with an optional digest |
| D12 | Med | integrity | Extracted caches are trusted at install; only the download moment was hashed |
| D13 | Med | settings | Reapply/install rewrites `OptiScaler.ini` wholesale, so feeder settings would not survive a restart (latent until a loader exists) |
| D14 | Low | modes | 4.5 leaves `OptiScaler.dll`/`.ini` in the kit and still enables the feed; the comment says the driver answers NGX, but the feed add-on is what calls DLSS |
| D15 | Low | startup | A DLSS 5 install copies ~147 MB into the kit before the window opens, every launch, because the kit is discarded on exit |
| D16 | Low | concurrency | No lock around install/remove/download; the page's `busy` flag is the only serialisation |
| D17 | Low | status | `state.json` is parsed by string sniffing in Rust and by exact-substring match in C++; whitespace or another writer breaks the agreement |
| D18 | Low | UI | In 4.5 mode the page keeps offering the neural download and shows "Download NVIDIA DLLs" because `nvngx_dlssnr.dll` is absent even when it is explicitly "not needed" |
| D19 | Low | journal | `drop_journaled` leaves the old backup file behind; backup names are index-based and can collide after an entry is dropped |
| D20 | Low | hardening | Remove acts on absolute paths read from a plaintext file with no containment check |

---

## 1. Modes 4.5 and 5

### What the code actually installs

`install` normalises anything that is not `"dlss45"` to `"dlss5"` (`dlss5.rs:607-608`),
then branches once (`:632-663`):

| Piece | 4.5 | 5 |
|---|---|---|
| `dlss5-feed.addon64` | copied | copied |
| `DLSS5_Feed.fx` | copied | copied |
| `DLSS5_Feed@DLSS5_Feed.fx` in preset | enabled (`:674`) | enabled |
| `nvngx_dlss.dll` | copied | copied |
| `nvngx_dlssnr.dll` | dropped from kit and journal | copied if cached |
| `winmm.dll` | dropped from kit and journal | dropped from kit and journal |
| `OptiScaler.dll` | left alone (not copied, not dropped) | copied |
| `OptiScaler.ini` | rewritten `Enabled=false` if it exists | rewritten `Enabled=true` |
| `state.json` mode | `dlss45` | `dlss5` |

So 4.5 is not "the driver answers NGX itself" (`:647-648`): the feeder add-on and its
effect remain installed and enabled, and the effect's own header says the add-on runs
DLSS right after the technique. That is a comment inaccuracy, not a functional fault —
plain DLAA through the feeder is presumably the intended 4.5 path. It is listed as D14
because the comment will mislead the next maintainer.

### D1 — DLSS 5 has no neural consumer loaded (High)

`dlss5.rs:632-645` deliberately copies OptiScaler under its real name and never as
`winmm.dll`, with the reason stated: the overlay process imports `winmm`, so a local
copy was loaded into the overlay, could not reach an NGX consumer, and presented a
second frame (the doubled UI fixed in commit `e748158`). The file "ships beside the kit,
inert, until a loader that works is found."

Upstream `DLSS5-Feeder` v2.0.0 describes the neural pass as driven by the project's
OptiScaler DLSS-NR fork or the RenoDX add-on, "whichever is installed", and its menu
names and reports that tool. With neither loaded, `DLSS5_Feed` still runs DLSS (the fx
comment says so) but the neural-rendering half has nothing to execute.

The launcher and the in-game page do not qualify that state anywhere:

- `status()` returns `installed: true` from the add-on and effect alone (`:774-777`).
- The page renders `Installed · DLSS 5` (`Dlss.tsx:92`).
- A 50-series card gets the green banner "the card DLSS 5 was built for"
  (`Dlss.tsx:116-119`) and the in-game page says "RTX 50 series: the card this model was
  built for" (`MSMenu.cpp:3827-3830`).
- `missing` never includes the neural consumer; it only lists feeder, neural download
  and runtimes (`:789-800`).

For a user this reads as "DLSS 5 is on". Functionally it is plain DLAA plus an inert
DLL. Either report that honestly (`status.neural_active`, an "experimental / neural
consumer not loaded" warning, a different pill) or do not offer mode 5 as an install
until the loader exists. The current wording is the defect; the disabled winmm route
was the right call.

### D5 — install succeeds with pieces absent (Medium)

`copy_journaled` returns `Ok(())` when the source does not exist (`:475-478`) and
`install` never validates the required set before writing state. Consequences:

- A 4.5 install with no `files/nvngx_dlss.dll` copies nothing, writes
  `state.json`, returns `status()` where `installed` is true (add-on + fx), and the page
  says "Installed · DLSS 4.5".
- A 5 install with no `nvngx_dlssnr.dll` or no neural runtime installs the feeder and
  `nvngx_dlss.dll`, writes state, and reports success. `missing` lists the gaps on the
  page, but the action result says installed and the install pill flips.
- `set_technique` can fail after all copies when the preset is missing or not writable
  (`:674`, `:544-554`). `write_state` is then skipped, install returns `Err`, but the
  files and journal remain and `status.installed` is true. That is a half-install with
  no mode recorded.

The fix is a required-piece check per mode before the first write, and a rollback on
any post-copy failure.

### D14 — mode switch leaves the previous mode's pieces (Low)

Switching 5 → 4.5 drops `winmm` and `nvngx_dlssnr` (journaled, restores backups), but
leaves `OptiScaler.dll` and the rewritten disabled `OptiScaler.ini` in the kit. That is
consistent with "inert until a loader", and Remove still owns both through the journal,
but the kit is neither clean 4.5 nor clean 5. Either drop both or say in the status that
the neural consumer is present and disabled.

---

## 2. Downloads and hashes

### What is right

- Feeder URL is version-pinned (`v2.0.0`) and the zip is checked before any write
  (`:221-245`). I re-downloaded it: 614,299 bytes, SHA-256 `fa41fe2c…d62584`, matching
  both `FEEDER_SHA` and the upstream release asset digest.
- Runtime URLs are version-tagged commits, and both pinned SHA-256 values match the
  upstream release metadata exactly (`:42-53`). A mismatch aborts before extraction
  (`:374-378`).
- Every extraction uses `enclosed_name()` and writes to a fixed basename, so a traversal
  entry cannot escape the cache folder (`:258-269`, `:340-353`, `:387-398`).
- `fetch` caps the body with `take(limit + 1)` and rejects over-limit results
  (`:194-214`).
- The neural digest is checked when the API supplies one (`:318-323`).

### D10 — the 120 s timeout is the practical download limit (Medium)

`ureq::AgentBuilder::timeout(120s)` (`:196-198`) covers the whole call including the
body. The `nvngx_dlssnr` archive is 116,658,260 bytes; 120 s requires about 7.8 Mbps of
sustained throughput just to finish, before TLS and redirect overhead. A 5–7 Mbps
connection fails the runtime download every time, halfway through. The neural archive
is 130 MB, same problem. The UI labels ("Downloading 130 MB…", `Dlss.tsx:235`) suggest
the size is known; the timeout does not reflect it. Use a longer overall limit or a
per-read timeout, and surface a resumable or retryable error.

### D11 — neural is an unpinned moving target (Medium)

`fetch_neural` asks `/releases/latest` (`:300-304`) and takes the first `.zip` asset
(`:308-312`). Today that is `OptiScaler-NR-v0.8.93.zip` with an API digest. The release
metadata marks the tag non-immutable, and the code does not pin the tag, the asset name,
the size or a hash of its own. The UI sentence "verified against the published digest"
is true only while GitHub supplies `digest`; the `if let Some(digest)` skips verification
otherwise (`:318-323`). Pin a version and a hash in this file the way the feeder and the
runtimes are pinned, and fail when the digest is absent.

### D12 — the extracted cache is trusted afterwards (Medium)

The hash proves the bytes that were downloaded at the moment of download. `install`
later copies `feeder/dlss5-feed.addon64`, `feeder/DLSS5_Feed.fx`,
`neural/OptiScaler.dll` and `files/nvngx_dlss*.dll` with no re-check
(`:614-663`). A modified `%LOCALAPPDATA%\PrismShade\dlss5` cache is installed as-is.
That is a same-user boundary, so the practical threat is low, but the comments claim a
pinned supply chain (`:10-13`) that the install step does not enforce. Keep per-file
hashes next to the pins and check before copy, or re-verify the zips at install.

### Smaller observations

- `download_runtimes` extracts only the exact basename and breaks after the first match
  (`:380-399`); duplicate entries in a malicious zip are harmless.
- `add_runtimes` trusts the file picker, copies only the two known names and requires at
  least one (`:409-431`). Fine.
- `download()` fetches only the feeder; runtimes and neural remain separate actions
  (`:819-827`). The page reflects that.
- `fetch_neural` writes the zip before extracting (`:325-331`); a failed extraction
  leaves a valid cached zip but no `OptiScaler.dll`, and the next click re-downloads
  rather than reusing the zip.
- The runtime archive layout was not independently listed; only the release-level
  digests were confirmed. The ignored `live_runtime_download_matches_its_pins` test
  covers extraction when run.

---

## 3. Journal and restore

### Shape

`Journal` is a pretty-printed JSON list of `{ target, backup }` under
`%LOCALAPPDATA%\PrismShade\dlss5\journal.json` (`:83-92`, `:435-473`). Targets are
absolute paths in the kit; backups are `backup/<index>-<name>`. `remember` dedupes by
target and snapshots the file before the write. `remove` walks the list in reverse,
copies a backup back when there is one, deletes the target otherwise, then deletes the
journal, state and backup folder (`:681-701`).

### D3 — `remember` fails open (High)

`:456-469` returns early, without adding an entry, when `create_dir_all` or the backup
copy fails. `copy_journaled` and `patch_ini` do not inspect that outcome and write the
target anyway (`:475-485`, `:529-534`). A full disk, a locked file or an ACL failure
therefore overwrites a file with no backup and no journal entry, and Remove can never
restore it. This is the one path that turns "remove puts the kit back" into a false
statement. Make `remember` return `Result` and refuse the write when it fails.

### D4 — the journal is not durable during install (High)

`install` loads the journal, performs every copy, and saves only at `:665`, with two
more load/save cycles for `ReShade.ini` and the preset. If the process is killed, or any
copy after the first returns `Err`, the journal on disk does not list the files already
written. In a persistent folder install the next install runs `remember` again, sees the
DLSS DLL present, and backs that DLL up as if it were the user's original. Remove then
"restores" the DLSS file it was supposed to delete.

The bundled build mitigates this because `payload::discard` wipes the kit at exit
(`lib.rs:681-690`), but a crash, a failed discard or the documented "kit beside the exe"
development shape exposes it directly. Save after each journaled write, and write the
journal via temp file + rename.

### D2 — `remove` destroys the record even when restore fails (High)

`:685-700` ignores `fs::copy` and `fs::remove_file` results, then unconditionally
deletes `journal.json`, `state.json` and the whole `backup` folder. A DLL still mapped
into a running overlay, a read-only file or an antivirus lock turns into: file remains,
backup gone, state gone, no way to retry or even know which targets failed. `remove`
returns `Ok(status)` regardless.

Correct shape: attempt every entry, collect failures, keep the journal and only the
backups for failed entries, delete the rest, and return the failure list. State should
be removed only after all targets are restored.

### D7 — load and save are error-blind and non-atomic (Medium)

`load` turns any read or parse error into `Journal::default()` (`:436-441`). `save`
ignores both serialisation and write errors (`:443-448`), writing in place with no
flush, temp file or rename. A torn write at exit, a hand edit or a disk-full condition
produces a journal that parses to empty; the next Remove silently does nothing, then
deletes the journal and state anyway. Keep a `.bak`, write atomically, and distinguish
"no journal" from "journal unreadable" — the second must not be treated as empty.

### D19 — dropped entries leak backups and names can collide (Low)

`drop_journaled` removes the entry but leaves `backup/<n>-<name>` on disk
(`:591-605`). Backup names are `format!("{}-{}", entries.len(), file_name)` (`:461`);
after a drop, a later entry can reuse the same index and, for the same basename, the
same backup path. That path is then overwritten with whatever the target holds at that
moment, which may itself be a DLSS file. Use a monotonic id or a hash of the target, and
delete the backup when the entry is dropped.

### D20 — journal targets are trusted absolute paths (Low)

Remove will copy or delete any absolute path listed in the JSON. The file is in the
user's own `%LOCALAPPDATA%`, so a local attacker who can edit it can already write those
paths; this is hardening, not a boundary break. Still: refuse targets outside the
current kit (and outside known files under the downloads root) before acting.

### D9 — a restore is a snapshot, not a merge (Low/Medium)

Because `remember` dedupes by target, Remove restores the file as it was at first
install, not as it was immediately before removal. ReShade rewrites `ReShade.ini` (window
state, effect cache) and the preset at exit; any post-install changes are discarded by
Remove. In the bundled build the kit is ephemeral, so impact is limited to the current
session; in a folder install it can discard real preferences. Either store intent
("created" vs "replaced") and remove only the token for config files, or copy the current
file to `*.before-remove` and tell the user.

---

## 4. winmm and OptiScaler removal

The winmm diagnosis and removal are correct. `install` calls
`drop_journaled(&mut journal, &kit.join("winmm.dll"))` in both modes
(`:637`, `:649`), which restores a backup if PrismShade ever replaced a real winmm and
deletes it otherwise. The comment explaining why OptiScaler must not be named `winmm`
(`:633-636`) matches commit `e748158`.

Two surfaces were not updated with it:

- **Controller recovery** (`MSWindowsController.cpp:504-518`) still treats
  `winmm.dll` in the kit as the neural consumer and renames it to `winmm.dll.off` when
  the overlay exits non-zero within 10 s. New installs never create that file, so the
  branch is dead for them. If a user has their own `winmm.dll` in a persistent kit
  folder and the overlay crashes for an unrelated reason, the controller renames the
  user's file. Retarget the branch to `OptiScaler.dll` only if a loader is reintroduced;
  otherwise delete it.
- **In-game page** (`MSMenu.cpp:3861-3879`) prints `Neural runtime: <present winmm.dll>`
  and warns when `winmm.dll` is absent. After a correct DLSS 5 install the page therefore
  says the neural runtime is "not installed" and shows the "without them the feed runs
  plain DLAA" hint. Check `OptiScaler.dll` instead, and ideally report whether it is
  actually loaded rather than merely present.

This is D6.

---

## 5. Preset technique

`TECHNIQUE = "DLSS5_Feed@DLSS5_Feed.fx"` and `MV_DEFINITION = "DLSS5_MV_PROVIDER=5"`
(`:31-32`) match the downloaded effect: the fx declares `technique DLSS5_Feed`, and
provider 5 is the built-in estimator. The install path is sound:

- `set_technique` requires the kit preset to exist, then patches only the `Techniques=`
  line (`:544-554`, `:495-527`). The editor preserves every other entry, CRLF and line
  order, appends the token once, and removes it cleanly. Unit tests cover idempotent add
  and remove (`:863-874`).
- `ReShade.ini` gets `DLSS5_MV_PROVIDER=5` appended to `PreprocessorDefinitions` only
  when the file exists (`:667-672`), so a missing ini is not silently created.
- `status.enabled` reads the preset from disk rather than trusting state
  (`:779-787`), so the toggle reflects what ReShade will load.

Two caveats:

1. `patch_ini` reads with `read_to_string(path).unwrap_or_default()` (`:531`). A
   permission error, sharing violation or non-UTF-8 file is treated as an empty file and
   rewritten with only the edited line (D8, Medium). Distinguish `NotFound` from every
   other error, and create a file only where creation is intended.
2. The editor only matches keys at column 0. An indented `Techniques=` line would cause
   a second key to be appended at EOF. ReShade writes presets flat, so this is latent,
   not observed.

The in-game toggle uses `runtime->set_technique_state` and `mark_preset_dirty`
(`MSMenu.cpp:3850-3853`), which writes through ReShade rather than this journal. That is
fine within a session; it does mean the file content diverges from the install-time
backup described in D9.

---

## 6. Reapply and failure recovery

`reapply_if_installed` runs only inside `payload::kit()` when the payload is re-extracted
(`payload.rs:203-214`). It requires `state.json` and the reshade DLL, reads the mode and
calls `install` (`dlss5.rs:705-713`). The intended case — a new payload wipes the kit,
and the person's chosen DLSS mode comes back without asking — is implemented.

### D9 — errors are swallowed (Medium)

`let _ = install(...)`. If the feeder cache is incomplete, a runtime is missing, the
preset is absent or a copy fails, the launcher starts normally with a `state.json` that
claims an install and a kit that lacks it. The DLSS page will show "Not installed" but
no reason, and the in-game page will be hidden. There is no log line, no state flag and
no notification. Return `Result` and record/surface the failure; silently forgetting is
the one behaviour that guarantees a support ticket.

Related: `write_state` ignores its write error (`:582-587`). An install can copy
everything, then fail to persist the mode; the next update reapply is skipped and the
kit loses DLSS at exit. Treat state as part of the install transaction.

### D15 — reapply copies the runtime set on every launch (Low)

The kit is deleted at exit (`lib.rs:681-690`) and re-extracted on the next start, and
`reapply_if_installed` then copies the cached pieces back. For mode 5 that is the feeder
(0.6 MB), OptiScaler (tens of MB) and both runtimes (30 MB + 117 MB) before the window
opens, because `kit()` is called from `app_info`/`kit_status`/`kit_dir` (`lib.rs:60-69`,
`:94-107`, `:142-152`). On a HDD this is a visible startup cost every single launch. A
hard link from the cache to the kit would make it near-free on the same volume; failing
that, defer the copy until after the window is up, or stop discarding the kit.

### D16 — no serialisation (Low)

The Tauri commands run install, remove, downloads and add-files without a mutex
(`lib.rs:573-630`). The page's `busy` string prevents the common double click
(`Dlss.tsx:50-63`), but two windows, a stale page or a direct invoke can overlap a remove
with an install. The journal then loses one side's entries (last save wins), which feeds
D2/D4. One process-wide `Mutex<()>` around every dlss5 entry point is enough.

### D17 — two hand-rolled state parsers (Low)

Rust reads `state.json` by locating `"mode"`, `:` and the quoted value (`:558-580`);
C++ requires the exact substring `"mode":"dlss45"` (`MSMenu.cpp:3941-3953`). The writer
uses exactly that compact shape (`:582-587`), so today they agree — but any pretty
printer, BOM or future field breaks one side silently (Rust still parses spaced JSON;
C++ falls back to "neural"). Use `serde` on the Rust side and a tolerant parse or the
same compact contract in C++.

### Failure matrix as written

| Event | Behaviour today | Recoverable |
|---|---|---|
| Feeder hash mismatch | error, nothing written; an older bad cached zip stays | yes, retry |
| Runtime hash mismatch | error before write; earlier runtime in the pair may already be updated | yes, retry |
| Neural digest mismatch | error before zip write | yes |
| Mid-install copy error | journal not saved for earlier writes; state not written; partial files | partially, via Remove if entries were saved |
| `set_technique` error after copies | files and journal present, state absent, UI says Installed but error returned | Remove works; mode lost |
| `write_state` error | install returns success, mode lost | no automatic reapply |
| App exit while a DLL is locked | `discard` fails, kit survives; next launch reuses marker and skips reapply | files stay; manual deletion is not repaired |
| Update/extract reapply failure | ignored; state remains, files absent | no auto retry, no message |
| Corrupt journal | remove no-ops, then deletes journal/state/backups | no |
| Restore copy failure | ignored, entry discarded | no |
| Slow link | 120 s timeout, whole download discarded | yes, retry |

---

## 7. Test coverage

Present and useful:

- `is_series50` / `vendor_of` classification (`:847-861`).
- `edit_list_line` add/idempotent-add/remove with unrelated entries preserved
  (`:863-874`).
- Missing-line creation only when enabling (`:925-932`).
- Two ignored live tests: runtime pins and a full feeder download → install → remove
  round trip (`:880-923`). The round trip checks the add-on, fx, `ReShade.ini`, preset
  token and restore of an unrelated technique.

Missing, in the order the findings depend on them:

1. `remove` with one target locked or read-only: journal and backups must survive.
2. Corrupt or truncated `journal.json`: Remove must refuse rather than no-op.
3. Install with a missing runtime or neural piece: must fail before state.
4. `set_technique` failure after copies: must roll back or record a resumable install.
5. Mode switch 5 → 4.5 → 5, including the winmm/nvngx_dlssnr drops and OptiScaler.ini.
6. `remember` backup failure: the target must not be written.
7. `reapply_if_installed` failure must be visible.
8. Preset/ReShade.ini with pre-existing `PreprocessorDefinitions` and `Techniques=`
   content plus CRLF (current tests use LF and one line).

There is also no build gate that runs these tests: `tools/build-spoofed.ps1:151` only
builds `payload_crypt`; no script invokes `cargo test`.

---

## 8. What is right and should not be rewritten

- The winmm removal itself is the correct fix for the doubled UI. The gap is only that
  the replacement loader does not exist yet, and the UI does not say so.
- Feeder and runtime pins are current and independently verified against the upstream
  release metadata; the feeder zip's internal layout matches the extractor.
- All three extractors use `enclosed_name()` and fixed target names.
- Downloads fail closed on hash mismatch before writing the archive.
- `status` derives `installed` and `enabled` from disk, not from the state file, so the
  page cannot claim an install whose files are gone.
- Journal restore is reverse order; the basic restore idea and per-game download cache
  are the right shape.
- Nothing third-party is bundled: the comment at the top of `dlss5.rs` matches what the
  code does.
- The 4.5/5 mode split, its state persistence and the RTX 50 warning routing are a
  sensible product shape; the issue is honesty about what mode 5 can run, not the split.

---

## 9. Priority

| Order | Fix | Effort |
|---|---|---|
| 1 | Make Remove transactional: collect failures, keep journal/backups for failed entries, return the list (D2) | small, one function |
| 2 | Make `remember` fallible and stop the write on a failed backup (D3) | small |
| 3 | Save the journal after each write; atomic temp+rename (D4, D7) | small |
| 4 | Validate the required piece set per mode before writing; roll back or record a resumable install (D5) | small |
| 5 | Expose "neural consumer not loaded" in status/UI, or hold mode 5 back until a loader exists (D1) | one field + wording |
| 6 | Point the in-game page and controller at `OptiScaler.dll`; delete the winmm recovery branch (D6) | small |
| 7 | Stop swallowing reapply and state-write errors (D9) | small |
| 8 | Distinguish read errors from absence in `patch_ini` (D8) | one match |
| 9 | Lengthen/per-operation download timeouts; pin the neural tag and hash (D10, D11) | small |
| 10 | Add the failure-path tests in §7 | medium |

Items 1–5 remove the data-loss and truthfulness problems. Items 6–9 are consistency and
network hardening. The rest is polish.

Bottom line: the download pins and the preset/edit mechanics are solid, and the winmm
removal was right. The journal currently promises more than it delivers once a write
fails, and mode 5 currently promises a neural pass that nothing in the kit loads. Fix
those two and the feature is honest; the remaining findings are ordinary hardening.
