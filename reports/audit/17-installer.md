# Audit 17 — Spoofed installer: install, upgrade, uninstall

Read-only audit of `tools/spoofed-installer.nsi` and the launcher paths that touch the
same folders. Nothing was compiled, installed, upgraded or uninstalled; every claim is
static and names its file and line. NSIS page/section/uninstaller semantics are taken
from the NSIS 3 documentation, not observed on a live setup.

There is no updater and no in-app uninstaller in the launcher. "Upgrade" means running
`PrismShade-Setup.exe` again; "uninstall" means the generated `Uninstall.exe` plus the
NSIS `Uninstall` section. The launcher's only install-shaped work is unpacking its
embedded kit at each start (`payload::kit`) and deleting it at each exit
(`payload::discard`), which is why its paths matter to this audit.

## Scope

| Area | Files | Lines |
|---|---|---|
| Setup / uninstaller | `tools/spoofed-installer.nsi` | 336 |
| Payload extract, adopt, discard | `launcher/src-tauri/src/payload.rs` | 542 |
| Launch order, exit hook, kit lookup | `launcher/src-tauri/src/main.rs`, `lib.rs` | 19 / 692 |
| Elevation | `launcher/src-tauri/src/elevation.rs` | 68 |
| Kit contents and child processes | `control.rs`, `depth.rs`, `processes.rs`, `kit.rs` | 127 / 232 / 228 / 200 |
| User effects, presets, DLSS, offsets | `shaders.rs`, `dlss5.rs`, `offsets.rs`, `captures.rs` | 24 k / 32 k / 9.5 k / 10 k |
| Native per-user paths | `windows/controller/MSWindowsController.cpp` | — |
| What the setup actually contains | `tools/build-spoofed.ps1`, `windows/CMakeLists.txt`, `tauri.conf.json` | — |

Not examined: the live payload archive (encrypted, never unpacked), an installed copy on
disk, NSIS-generated uninstaller bytes, the WebView2 profile, multi-user elevation.
Claims that depend on those are marked **verify**.

## Where each folder is owned and removed

| Path | Written by | Deleted by |
|---|---|---|
| `%ProgramFiles%\PrismShade` | setup `File` (`nsi:247-259`) | setup pre-clean (`nsi:239`), uninstaller (`nsi:302-304`) |
| `%LOCALAPPDATA%\PrismShade\kit` | launcher extract (`payload.rs:203-214`) | launcher exit (`payload.rs:155-164`), setup (`nsi:238,242`), uninstaller (`nsi:331`) |
| `...\pending-effects` | setup stage (`nsi:207-213`) | setup stage next run (`nsi:209`), launcher adopt (`payload.rs:304`), uninstaller (`nsi:317`) |
| `...\user-effects` | launcher Effects page (`shaders.rs:174-188`), controller | uninstaller only, and only when Keep is unticked (`nsi:326-328`) |
| `...\dlss5` | launcher DLSS page (`dlss5.rs:97-125`) | **never** |
| `...\cache\reshade` | controller (`MSWindowsController.cpp:365-373`) | **never** |
| `...\offsets` | launcher / injector (`offsets.rs:66-68`) | **never** |
| `...\Logs` | controller fallback log (`MSWindowsController.cpp:1173`) | uninstaller only (`nsi:332`); survives upgrades |
| `%APPDATA%\<identifier>\Settings.json` | launcher (`lib.rs:34-42`) | **never** |
| `%USERPROFILE%\Documents\PrismShade Effects` | uninstaller backup (`nsi:192-201`) | never (intended) |
| `%USERPROFILE%\Videos\PrismShade Captures` | launcher (`captures.rs:27-30`) | never (user content) |

`%LOCALAPPDATA%` is used throughout because the kit and effects are per-user; the setup
and uninstaller are per-machine and elevated (`nsi:46-48`). The two contexts are mixed,
which is the root of several findings below.

## Ranked summary

| # | Sev | Finding |
|---|---|---|
| A1 | High | In-game presets and ReShade settings live in the kit and are lost on every start and every upgrade; the kit is re-extracted even after a clean exit |
| A2 | High | Uninstall backup ignores `xcopy` failure, writes "kept this copy", then deletes `user-effects` |
| A3 | High | `stage_effects` deletes the previous `pending-effects` before staging; effects from an upgrade that was never launched are destroyed |
| B1 | High | The elevated launcher runs the kit from user-writable `%LOCALAPPDATA%`; files are not verified after extraction |
| C1 | High | The installer kills names the merged kit does not ship and never kills the names it does; a locked kit breaks the next launch |
| C2 | High | `taskkill /IM eurotrucks2.exe /F` kills the actual Euro Truck Simulator 2 game |
| C3 | High | The installer never stops the client; a mapped add-on or runtime DLL blocks the kit delete |
| C4 | High | The uninstaller kills nothing and deletes the registry anyway; uninstall while running leaves an orphan folder with no uninstall entry |
| C5 | High | Pre-clean deletes the old program folder before the new exe is proven writable; a failed `File` leaves no install and a dead uninstall entry |
| D1 | High | Every kit delete is fire-and-forget; the "stale kit" failure the section exists to prevent returns silently |
| A4 | Med | Multiple uninstalls overwrite the same Documents snapshot; the note is rewritten each time |
| A5 | Med | The effects page counts only `*.fx`; when it is skipped the backup still runs by default, and the user is never offered Keep-off |
| A6 | Med | A portable or unregistered kit is deleted with no staging |
| A7 | Med | Adoption identifies shipped files by basename; same-named user files are skipped and then deleted |
| B2 | Med | Over-the-shoulder elevation resolves `$DOCUMENTS`, `$LOCALAPPDATA`, Start Menu and Desktop to the administrator's profile |
| B3 | Med | Every app launch prompts for UAC; a standard user cannot use the installed app |
| C6 | Med | `$0` from `InstallLocation` is deleted recursively with no validation |
| C7 | Med | Kill and delete results are ignored, with a fixed 700 ms wait and no verification |
| D2 | Med | `Silent` success is reported even when `WriteUninstaller`, shortcuts or registry writes fail |
| D3 | Med | Upgrade does not remove the controller's fallback `Logs` folder |
| E1 | Med | The distribution omits helper exes the launcher still calls (`prismshade-injector.exe`, `prismshade-render.exe`, `injector.exe`) |
| E2 | Med | Process detection and the installer kill list are keyed to `injector.exe`; the merged host is `PrismShadeRuntime.exe` |
| X1 | Med | Uninstall leaves up to ~420 MB of DLSS downloads, the ReShade cache, offsets, launcher settings and the WebView2 profile |
| X2 | Med | File-delete failures do not stop registry deletion, removing the only retry path |
| X3 | Med | Uninstaller `Delete`/`RMDir`/`DeleteRegKey` results are all ignored; no reboot handling |
| A8 | Low | Mirror cleanup compares namesakes, not content |
| B4 | Low | The one artifact that asks for admin is optionally unsigned |
| E3 | Low | One image plays controller, overlay and depth host; stop must be sequenced, not name-killed |
| E4 | Low | `PrismShade-LogView.exe` is built but not installed; sealed logs have no reader in the installed app |
| X4 | Low | No `SetRegView 64`; the uninstall entry lives in the 32-bit view |
| X5 | Low | Empty `%LOCALAPPDATA%\PrismShade` root, permanent Ansel copy, hard-coded version strings |
| X6 | Low | Silent uninstall keeps effects and writes no backup — intended, but undocumented for deployment |

---

## 1. Keep and backup of effects

The separation itself is right: effects, textures and licences live in
`%LOCALAPPDATA%\PrismShade\user-effects` (`shaders.rs:174-188`,
`MSWindowsController.cpp:296-303`), and neither the setup nor the launcher deletes that
folder on upgrade. The defects are in what else is treated as disposable, and in what
happens when a copy fails.

### A1 — Presets and ReShade settings live in the kit and do not survive (High)

The ReShade preset is `PrismShadePreset.ini` in the kit. The controller creates it there
when missing (`MSWindowsController.cpp:288-294`), `ReShade.ini` names it relatively
(`PresetPath=.\PrismShadePreset.ini`, kit fixture `dlss5.rs:901-905`), and the in-game
menu saves parameter changes and **Save preset as** into the current preset's parent
folder, which is the kit (`MSMenu.cpp:561-569`, `946-970`).

The kit is then removed on two independent paths:

- every install/upgrade: `nsi:238` (registered) and `nsi:242` (unregistered);
- every launcher exit: `lib.rs:681-690` calls `payload::discard`, which removes the kit
  (`payload.rs:155-164`).

Even a crash-restart does not preserve it, because the reuse check requires
`kit\injector.exe` (`payload.rs:197`) and the merged kit never ships that file
(`build-spoofed.ps1:213-230`, `276`). So `payload::kit` takes the wipe-and-extract branch
(`payload.rs:203-212`) on every start.

Consequence: effects are kept, but the look is not. Technique selection and order, every
tuned parameter, every saved look under the kit's preset folder, and the user's
`ReShade.ini` edits are gone at the next launcher start, long before an uninstaller could
back them up. This contradicts `docs/open-issues.md:139-140` ("nothing in [the kit]
belongs to the person").

Fix: give presets and the user-tunable part of `ReShade.ini` a per-user home beside
`user-effects` (for example `%LOCALAPPDATA%\PrismShade\preset`), point `PresetPath` at
it, and seed it once from the shipped default. Change the reuse marker to a file the
merged kit actually ships (`PrismShadeRuntime.exe` or the DLL) or to a manifest, so a
normal restart does not re-extract. Treat the kit as disposable only for files the
payload owns.

### A2 — The backup result is ignored, then the source is deleted (High)

`backup_effects` runs `xcopy`, pops the exit code into `$0` and never reads it
(`nsi:192-195`). It then opens `where-this-came-from.txt` and writes "PrismShade kept
this copy" regardless of whether anything was copied (`nsi:196-200`). In the uninstall
section the call is followed by `RMDir /r "$LOCALAPPDATA\PrismShade\user-effects"`
whenever Keep is unticked (`nsi:322-328`).

Failure modes that reach the delete: destination full, a file open in another program,
a path over 260 characters, OneDrive placeholder errors, permissions on Documents,
`xcopy` returning 4/5 for locked files. `xcopy` copies what it can and returns non-zero;
the uninstaller still deletes the source. A user who ticked "Save a backup" can end with
a partial copy and no originals.

Fix: capture the exit code and require zero; on failure, either abort the deletion with a
message naming the files, or move (not copy-then-delete) each file and only delete the
source tree after a byte/entry count matches. Never write the note before the copy has
been proven.

### A3 — `pending-effects` is deleted before it is merged (High)

`stage_effects` begins with `RMDir /r "$LOCALAPPDATA\PrismShade\pending-effects"`
(`nsi:209`) and only then moves the current kit's library into it (`nsi:210`). The only
consumer is the launcher's `adopt_user_effects`, which harvests pending on the first
start of the new build and then deletes it (`payload.rs:276-307`).

If the person runs two upgrades without launching between them — or the first upgrade
fails after staging but before the app is usable (`nsi:249-257`) — the second run's
`RMDir /r` destroys the previous run's staged library. Those files came out of the old
kit and were never copied anywhere else; they are the hand-installed effects the staging
exists to save.

Fix: fold pending into `user-effects` (or a dated backup) before touching it, or refuse
to stage when pending is non-empty and the launcher has not adopted it. `RMDir /r` of the
only copy is the wrong first step.

### A4 — The backup is a single mutable folder (Med)

`backup_effects` always targets `$DOCUMENTS\PrismShade Effects` and `xcopy /E /I /Y`
overwrites same-named files without prompting (`nsi:193`). The origin note is opened `w`
(`nsi:196`). A second uninstall, or an uninstall after a reinstall with newer effects,
replaces the previous snapshot silently; the older state is unrecoverable.

Fix: write `PrismShade Effects <yyyy-mm-dd hh-mm-ss>` once per run, or keep the newest N
and never overwrite an existing non-empty folder.

### A5 — The page counts only `*.fx`, but the backup default is on (Med)

The count runs `dir /s /b ...\*.fx` (`nsi:140`). A folder holding only `.fxh`, textures,
licences or presets reports 0 and the page aborts (`nsi:155-157`). In a non-silent
uninstall `un.onInit` has already set `UnBackupEffects` to 1 (`nsi:127-136`), and the
uninstall section calls the backup whenever `user-effects\*.*` exists (`nsi:322-325`).
So a user who never saw the page can still get a large silent copy into Documents; and
a user whose effects are textures only is never offered Keep-off.

Related: with the page shown, the backup is written even when Keep is left ticked, so
every default uninstall duplicates the whole library.

Fix: count all files, not `*.fx`; set the backup default to 0 and only enable it when the
page was actually shown and ticked; skip the copy when Keep is ticked and the source is
not being removed.

### A6 — Portable and unregistered kits are deleted without staging (Med)

Staging runs only inside `ReadRegStr ... InstallLocation != ""` (`nsi:226-235`). Every
other case falls to the `Else`, which deletes the kit directly (`nsi:240-243`). A person
who used the portable folder build and then installs the setup for the first time loses
any file they added to that kit under `reshade-shaders` — including anything the Effects
page's "open folder" route put there by hand — with no move and no backup.

Fix: run the staging step whenever `kit\reshade-shaders` exists, independent of the
registry. The registry should decide where the program folder is, not whether user files
are preserved.

### A7 — Adoption matches by basename (Med)

`adopt_user_effects` builds a set of lowercase **basenames** from the payload
(`payload.rs:281-291`) and `harvest` skips any file whose basename is in that set
(`payload.rs:398-401`). A person's edited `CAS.fx`, or a custom variant that reuses a
shipped name, is treated as shipped, left in `pending-effects`, and then deleted with the
folder (`payload.rs:303-304`). Separately, when the destination already has the same
relative path, harvest leaves the incoming file behind and pending is still deleted
(`payload.rs:416-419`), so the newer staged copy is dropped without a word.

Fix: match on relative path plus content hash (or at least relative path), and account
for every entry before removing pending; move skipped collisions to a `Conflicts`
subfolder instead of discarding them.

### A8 — Mirror cleanup is name-based (Low)

`discard_mirror_copies` deletes `Shaders\User` or `Textures\User` when every file under
it has a namesake beside it (`payload.rs:313-359`). It never compares content, so an
edited file in the mirror whose original was not edited is removed. The mirror is
regenerated by the controller each session, so the practical loss is small, but the
predicate should be "identical" rather than "exists".

---

## 2. UAC and the privilege boundary

The setup is per-machine and requests admin (`nsi:46-48`); the app is installed under
`%ProgramFiles%` (`nsi:247-249`) but extracts and executes its kit under the user's
`%LOCALAPPDATA%` while elevated. That split is the main security and usability cost.

### B1 — Elevated execution from a user-writable folder (High)

Launch order: `main.rs:16-18` → `lib.rs:30-32` → `elevation.rs:33-67` re-launches the
same exe with `runas`, then the launcher unpacks the payload to
`%LOCALAPPDATA%\PrismShade\kit` (`payload.rs:146-149`, `184-215`) and spawns
`PrismShadeRuntime.exe` from there (`control.rs:13-38`, `depth.rs:122-153`). The reuse
check trusts a marker that hashes the payload, not the files on disk (`payload.rs:196-201`).

Any process running as the same user can write to that folder. It cannot replace the
first running copy (the image is locked), but it can replace DLLs/add-on files that are
loaded later in the session, and it can win the extraction-to-spawn window; the elevated
process then consumes attacker-controlled bytes. That is a standard-user-to-admin
boundary bypass on a machine where the user accepts the UAC prompt.

Fix, in preference order: hash and verify every extracted file against a signed manifest
before any use; or unpack to a machine folder with an admin-only ACL and keep only game
readable copies per-user; or stop elevating the whole launcher and elevate only the
operations that need it (the depth host / loader) behind a narrow, verified helper.

### B2 — Over-the-shoulder elevation writes the wrong profile (Med)

NSIS defaults to the current-user shell context. Under admin credentials entered for a
different account, `$LOCALAPPDATA`, `$DOCUMENTS`, `$SMPROGRAMS` and `$DESKTOP` resolve to
the administrator's profile (`nsi:140`, `193`, `261-263`, `278`). The shortcuts then land
on the admin's Start Menu and Desktop, the backup lands in the admin's Documents, and the
uninstaller's Keep/backup/delete decisions apply to the admin's `user-effects` while the
real user's folder is untouched. Same-account consent elevation is unaffected.

Fix: use `SetShellVarContext all` for shortcuts, and resolve per-user folders from the
interactive session token (`WTSQueryUserToken` + `SHGetKnownFolderPath`), or make the
install per-user and drop the admin requirement for the app itself.

### B3 — Every launch asks for UAC (Med)

`elevation.rs:33-67` runs on every start. A standard user without admin credentials
cannot get past it; declining leaves "everything that does not need a handle to another
process" working (`elevation.rs:29-32`), which is a degraded app with a kit that cannot
inject or read depth. The finish-page run is already elevated (`nsi:118-121`), so the
first launch hides the cost until the second.

Fix: split the privileged piece out; keep the window and kit extraction unelevated. If
that is not possible, state the admin requirement in the installer, not at each start.

### B4 — The admin-requesting artifact is optionally unsigned (Low)

`build-spoofed.ps1:36-38` makes signing optional and only fails when signing was
requested (`63-76`, `505-508`). The setup's manifest asks for admin (`nsi:48`), so an
unsigned release produces SmartScreen and "Unknown publisher" on exactly the file where
the user is being trained to click Yes.

Fix: refuse a release build of `PrismShade-Setup.exe` without a valid signature.

### B5 — The uninstaller inherits admin (Low)

The generated uninstaller keeps `RequestExecutionLevel admin`, so the same profile
assumption as B2 applies, and a UAC prompt appears for an operation that mostly touches
the current user's data. Acceptable if B2 is fixed; otherwise document it.

---

## 3. File locks and process shutdown

The setup's whole stale-kit fix rests on being able to delete `%LOCALAPPDATA%\PrismShade\kit`
before laying down the new build (`nsi:215-244`). The kill list does not match what the
merged build runs.

### C1 — The kill list and the shipped kit disagree (High)

The setup kills `PrismShade.exe`, `eurotrucks2.exe`, `injector.exe` and
`prismshade-injector.exe` (`nsi:224-233`). The spoofed kit staged by
`build-spoofed.ps1` contains none of the last three: its wanted list is
`213-230`, and the merged image is copied as `PrismShadeRuntime.exe` (`276`). The launcher
starts that image as the controller (`control.rs:14`), the overlay (`control.rs:46-52`,
`--overlay`) and the depth host (`depth.rs:11`, `123`, `161`). So the installer kills the
launcher and then deletes the kit **while every real process is still running from it**.

`RMDir /r` has no result check (`nsi:238`, `242`) and no retry. Whatever is locked
survives; the new launcher then calls `payload::kit`, which tries `remove_dir_all` and
`extract` into the same folder (`payload.rs:203-212`). `File::create` on a locked
`PrismShade.addon`, `PrismShadeRuntime.dll` or `dxgi.dll` fails (`payload.rs:435-449`),
`kit()` returns `None`, and the window falls back to the stored folder or the error
"Choose the kit folder first." (`lib.rs:60-69`). The setup reported success.

Fix: stop the session through the app's own route (the controller already has a
`--uninstall`/stop handshake, `MSWindowsController.cpp:1221-1226`), then kill any surviving
`PrismShadeRuntime.exe` and `overlay.exe` by full path under the kit, poll until the files
are unlocked, and only then delete. Verify the delete.

### C2 — `eurotrucks2.exe` is also a real game (High)

The kit's NVIDIA-named overlay uses that image name (`CMakeLists.txt:24`), so the setup
kills by image name (`nsi:228`) whenever a previous install exists. On a machine where
Euro Truck Simulator 2 is open, installing or upgrading PrismShade force-kills the game.
`injector.exe` is equally generic and can belong to unrelated software.

Fix: never kill by global image name. Resolve processes whose image path sits under the
known kit folder, or ask the running launcher/controller to stop its own children.

### C3 — The client is never stopped (High)

Roblox is not in the kill list. While a session is live, the client maps the kit's
`PrismShade.addon` and `PrismShadeRuntime.dll`; image files cannot be deleted or
overwritten while mapped. The setup deletes the kit regardless (`nsi:238`), then the next
start fails as in C1. The comment at `nsi:215-218` describes exactly this class of
failure but the implementation only handles the launcher.

Fix: detect the client (the launcher already knows the names,
`processes.rs:24-28`), ask the user to close it or offer to close it, then verify the kit
is removable before proceeding.

### C4 — Kill results are discarded and the wait is fixed (Med)

Every `taskkill` result is popped into `$1` and ignored (`nsi:224-233`); the only
synchronisation is `Sleep 700` (`nsi:234`). A process that takes longer, or refuses
because it is elevated differently, is not noticed. A silent install then proceeds to the
`File` write with the old image still mapped.

Fix: after each stop, loop (bounded, e.g. 10 × 300 ms) until the process is gone; treat
"still alive" as a failed install with a message and a non-zero exit code.

### C5 — The uninstaller kills nothing (High)

The uninstall section deletes `$INSTDIR\PrismShade.exe` first (`nsi:302`) and never stops
any process. If the launcher is open, `Delete` fails silently, `RMDir "$INSTDIR"` fails
(`nsi:304`), the kit delete fails if the runtime/game is live (`nsi:331`), and then both
registry keys are deleted anyway (`nsi:334-335`). Result: an orphan program folder and a
kit with no Add/Remove entry, so the user cannot retry the uninstall normally.

Fix: stop the session first (same as C1), verify the exe is deletable, and only then
delete the registry. If anything remains, keep the uninstall key and return a non-zero
exit code so the entry stays available.

### C6 — The old install is destroyed before the new one is proven (High)

`Before install` deletes both the old program folder and the kit (`nsi:238-239`) before
`File` writes the new exe (`nsi:249`). If that write fails (the exe re-spawned, AV lock,
disk full), the installer shows a message or sets exit code 3 and aborts (`nsi:250-258`).
At that point the old install is gone, no `Uninstall.exe` exists (it was in `$0`), and
HKLM still points at it from the previous run.

Fix: write `PrismShade.exe.new` first and replace only after it exists and its size/hash
is sane; delete the old tree after the new one is in place, or install into a versioned
folder and switch the shortcut. Do not delete the old uninstaller until the new one has
been written.

### C7 — The uninstaller ignores every deletion result (Med)

`Delete`, `RMDir` and `DeleteRegKey` in the uninstall section have no `ClearErrors` /
`${If} ${Errors}` and no `/REBOOTOK` (`nsi:301-336`). A locked file, a non-empty folder or
a permissions problem produces a silent partial uninstall and exit code 0.

Fix: check the paths that matter (`PrismShade.exe`, `$INSTDIR`, kit, registry) and set a
non-zero exit level when anything survives; use `/REBOOTOK` for files that can only go at
reboot.

---

## 4. Stale kit removal

Deleting the old kit on every install is the right intent. What is missing is proof that
it happened, and what happens when it did not.

### D1 — Kit removal is never verified (High)

Four sites delete the kit: `nsi:238`, `nsi:242`, `nsi:331`, and `payload.rs:155-164`.
None inspects the result. `payload::discard` explicitly documents the failure but returns
a bool nobody reads (`payload.rs:160-164`, `lib.rs:689`); NSIS `RMDir /r` has no check at
all.

Consequence: a locked or permission-denied kit survives an install, and the new build
either reuses nothing and fails to extract (C1), or runs beside stale files until the
next successful wipe. The "stale kit made a fresh install keep running a broken payload"
comment (`nsi:215-218`) describes the exact outcome that is still reachable.

Fix: after deletion, test for the folder; retry after a short wait; if it is still there,
rename it aside (`kit.old.<timestamp>`) and schedule removal, and fail the install with a
message rather than claim success.

### D2 — `$0` is deleted recursively without validation (Med)

`ReadRegStr $0 HKLM ... "InstallLocation"` (`nsi:226`) is passed straight to
`RMDir /r "$0"` (`nsi:239`). There is no check that `$0` contains `PrismShade.exe`,
`Uninstall.exe`, or even sits under Program Files. HKLM writes need admin, so this is not
an unprivileged attack, but a corrupt or hand-edited value (or a future bug writing a
parent path) turns an elevated installer into a recursive delete of an arbitrary
directory. `$0` is also never compared with `$INSTDIR`, so a wrong value deletes the wrong
tree while the intended one remains.

Fix: require an owned marker file in `$0` (`PrismShade.exe` plus a size/version check),
reject roots, system folders and paths that do not end in the expected folder name, and
fall back to "leave it and report" when the check fails.

### D3 — The fallback `Logs` folder survives upgrades (Med)

The controller writes under the kit when it can, and under
`%LOCALAPPDATA%\PrismShade\Logs` when it cannot (`MSWindowsController.cpp:1173`). The
uninstaller removes `Logs` (`nsi:332`); the installer does not. Old-build logs therefore
stay across every upgrade, which is both stale state and a privacy/cleanup issue when the
kit is being replaced precisely to remove old artifacts.

Fix: remove `Logs` in `Before install` as well, after the processes are stopped.

### D4 — The root folder and empty pending are left (Low)

`RMDir /r` removes the kit and Logs but never `%LOCALAPPDATA%\PrismShade` itself, and an
empty `pending-effects` can remain. Cosmetic, but it makes "is PrismShade installed?"
checks by folder unreliable.

### D5 — The payload marker never matches this kit (Low)

`payload.rs:197` requires `injector.exe` before trusting the marker; the merged kit does
not ship it (`build-spoofed.ps1:213-230`). The marker is therefore dead for the shipped
build — every start re-extracts. This is harmless for correctness only because the kit is
discarded at exit; it also makes every start pay the unpack cost and is part of A1.

---

## 5. Merged runtime and the files around it

The merged image is a deliberate packaging choice, but the installer and several launcher
paths still assume the older multi-exe kit.

### E1 — Helpers still expected, never staged (Med)

`offsets.rs:179` runs `kit\prismshade-injector.exe`; `captures.rs:169` runs
`kit\prismshade-render.exe`; the legacy controller path runs `kit\injector.exe`
(`MSWindowsController.cpp:440`); `set_kit_dir` and `kit::find_beside` require
`injector.exe` (`lib.rs:163`, `kit.rs:107-113`). The staging list
(`build-spoofed.ps1:213-230`) ships none of them — only `PrismShadeRuntime.exe` and the
DLLs. In an installed spoofed build, **Update offsets** and **Render take** therefore fail
with "not in the kit folder"; the legacy `run_entry` path is also unavailable.

Fix: either stage those executables or route both features through the merged runtime's
roles. If they are intentionally gone, remove the calls and their UI rather than shipping
buttons that always error.

### E2 — Process identity is still the old name (Med)

`processes.rs:115` and `148-172` treat `injector.exe` as the running controller. The
merged host is `PrismShadeRuntime.exe`, so `running.injector` is never true in this kit;
`start_session` therefore takes the "no controller" branch and spawns another watcher on
every Start (`lib.rs:256-265`), and `session_status` filters the reading out on the same
flag (`lib.rs:198`). The installer's kill list inherits the same stale assumption (C1).

Fix: one shared table of image names per build, or identify the controller by its window
class / control pipe rather than image name.

### E3 — One image, three roles (Low for install, important for stop)

Killing `PrismShadeRuntime.exe` by name would take the controller, overlay and depth host
at once, which is fine at uninstall but not during a session. The stop path must be
sequenced (`WM_CLOSE`/control pipe first, kill second), as `control::stop_session` already
does for its windows (`control.rs:70-101`). Reuse that rather than adding more taskkill
lines.

### E4 — Log viewer is not installed (Low)

`PrismShade-LogView.exe` is built and copied beside the setup
(`build-spoofed.ps1:413-420`) but the setup installs only `SOURCE_EXE` (`nsi:249`). The
controller seals logs with a per-build key (`MSWindowsController.cpp:1154-1159`), so the
installed app has logs no installed tool can read. Either install the viewer with the app
(or a Start Menu entry) or drop the "reader" claim from the distribution.

---

## 6. Uninstall completeness

The uninstall section removes the exe, `Uninstall.exe`, program folder (if empty),
shortcuts, desktop shortcut, pending-effects merge, optionally `user-effects`, the kit,
`Logs`, and both registry keys (`nsi:301-336`). What it does not remove is substantial.

### X1 — User data left behind, some of it large (Med)

- `%LOCALAPPDATA%\PrismShade\dlss5` — feeder, neural runtime, `files`, `backup`,
  `journal.json`; the download cap alone is 420 MB (`dlss5.rs:25-35`, `97-125`).
- `%LOCALAPPDATA%\PrismShade\cache\reshade` — compiled effect cache
  (`MSWindowsController.cpp:364-373`).
- `%LOCALAPPDATA%\PrismShade\offsets` — cached offset dumps (`offsets.rs:66-68`).
- `%APPDATA%\io.github.prism-shader.prismshade-windows\Settings.json`
  (`lib.rs:34-42`, identifier `tauri.conf.json:4`) and the WebView2 profile under the same
  identifier (**verify the exact folder on a live install**).
- An empty `%LOCALAPPDATA%\PrismShade` root.

The uninstaller's own copy (Documents) and captures are user content and should stay.
Ansel's 44 MB is deliberately permanent (`nsi:281-291`) but has no manifest, so it cannot
be removed later without guesswork.

Fix: extend the uninstaller's Keep decision to the per-user tool data (or add a second
page), delete `dlss5`, `cache`, `offsets` and the settings folder, then remove the root if
empty. Add an `EstimatedSize` value so Add/Remove reflects the real footprint.

### X2 — The registry is deleted after a failed file delete (Med)

`DeleteRegKey` runs unconditionally (`nsi:334-335`), so a failed exe/kit delete leaves
files but removes the only supported way to retry. This is the same event as C5; the
registry ordering is the specific fix: delete the keys only when the paths they describe
are gone, otherwise keep the entry and report the failure.

### X3 — Install/uninstall success is partly unchecked (Med)

The install checks only the main `File` write (`nsi:248-258`). `WriteUninstaller`
(`nsi:259`), `CreateDirectory`/`CreateShortCut` (`nsi:261-263`) and all registry writes
(`nsi:265-274`) are unchecked. A silent install can exit 0 with no uninstaller and no
Add/Remove entry. The uninstaller checks nothing at all (C7).

Fix: wrap each of those in `ClearErrors` / `${If} ${Errors}` and set a non-zero error
level with a rollback (or at least a clear failure) when the uninstaller or the ARP entry
did not land.

### X4 — Registry view is not pinned (Low)

A 32-bit NSIS installer without `SetRegView 64` writes
`HKLM\Software\WOW6432Node\...\Uninstall\PrismShade` and `WOW6432Node\Software\PrismShade`
(`nsi:265-274`, `334-335`). Apps & Features still lists it, but 64-bit registry tooling
and any other installer that writes the 64-bit view will not see the same entry/install
dir. Pin the view explicitly (and keep `InstallDirRegKey` in the same view).

### X5 — Small leftovers (Low)

Empty root folder (D4); `VERSION`/`VIProductVersion` hard-coded `0.1.0` while
`tauri.conf.json`/`Cargo.toml` can move independently (`nsi:32`, `52-55`), so
`DisplayVersion` can be wrong; desktop/Start Menu shortcuts of a *different* elevating
account are not cleaned (B2).

### X6 — Silent uninstall semantics (Low, document)

`/S` keeps `user-effects` and writes no backup (`nsi:127-136`, `322-328`). That is a
reasonable safe default, but managed deployment scripts should be told, because "silent
uninstall" usually means "remove everything".

---

## 7. What is right

- `user-effects` is outside the kit and outside every wipe; the design goal is correct
  even though the preset half is missing (A1).
- Adoption runs on the first start after an upgrade and handles both the fresh kit and
  the installer's staging folder (`payload.rs:276-307`).
- The rejection of the controller's own mirror is thoughtful; without it the library
  doubled on every upgrade (`payload.rs:309-360`, test `514-535`).
- The payload version/nonce/tag and the head/tail signature are sound enough for identity
  (`payload.rs:19-66`, `228-246`); the gap is verifying extracted files (B1), not the
  archive.
- The uninstaller's default is non-destructive: keep effects, backup before delete, and
  silent runs keep them too (`nsi:127-136`). The defects are in failure handling, not
  intent.
- Ansel is additive and never overwrites NVIDIA's files (`nsi:284-291`).

## 8. Fix order

1. Stop the real processes before touching the kit, by path, and verify the delete
   (C1–C3, D1). This is the upgrade break users will actually hit.
2. Check the backup and merge results before deleting anything (A2, A3). This is the
   data loss that cannot be undone.
3. Move presets and user `ReShade.ini` state out of the kit, and fix the reuse marker
   (A1, D5). This is the loss users hit every day without noticing the cause.
4. Make the uninstaller stop, verify and only then deregister (C5, X2, X3).
5. Verify extracted files or stop elevating the kit (B1), and split the privilege so
   launch does not prompt (B3).
6. Delete the per-user tool data on uninstall and add `EstimatedSize` (X1).
7. Stage by existence, not registry, and validate `$0` (A6, D2).

## 9. What was not checked

- No NSIS build, no install/upgrade/uninstall run, no VM snapshot, no clean-machine test.
- No inspection of the generated `Uninstall.exe` bytes or its UAC manifest; inheritance
  from `RequestExecutionLevel admin` is assumed from NSIS behaviour.
- The payload archive was not decrypted or listed; kit contents are taken from
  `build-spoofed.ps1`'s staging list.
- No live check of WebView2 profile location, Documents redirection (OneDrive), or
  over-the-shoulder elevation (B2 is code-derived).
- No AV/SmartScreen test, no signature verification, no multi-user test.
- The native controller's preset paths were read at `MSWindowsController.cpp:286-373`
  and `MSMenu.cpp:377-380`, `561-569`, `946-970`; the in-game menu was not exercised.
