# Audit 07 — Launcher backend: payload, kit, depth, control, DLSS, shaders, settings

Read-only audit. No source file was edited. Nothing was built or run against a live
session. Every finding names the file and line it lives on.

Scope:

| Area | Files |
|---|---|
| payload extraction / discard | `launcher/src-tauri/src/payload.rs`, `launcher/src-tauri/src/bin/payload_crypt.rs` |
| kit detection | `launcher/src-tauri/src/kit.rs`, `launcher/src-tauri/src/processes.rs` |
| depth supervisor | `launcher/src-tauri/src/depth.rs` |
| control start / stop | `launcher/src-tauri/src/control.rs`, `launcher/src-tauri/src/lib.rs` |
| DLSS 5 install / journal | `launcher/src-tauri/src/dlss5.rs`, `launcher/src-tauri/src/lib.rs` |
| shaders and mirror | `launcher/src-tauri/src/shaders.rs`, `launcher/src-tauri/src/payload.rs`, `launcher/src/effects.ts` |
| settings | `launcher/src-tauri/src/settings.rs`, `launcher/src-tauri/src/lib.rs`, `launcher/src/api.ts`, `launcher/src/App.tsx` |
| supporting reads | `launcher/src-tauri/src/offsets.rs`, `launcher/src-tauri/src/elevation.rs`, `launcher/src-tauri/src/captures.rs` |

Method: full read of every Rust file under `launcher/src-tauri/src`, every page and
state file under `launcher/src`, and the `windows/` pieces each command drives. The
packaged `.pskit` payload in `out/spoofed/PrismShade.exe` was decrypted with the
build's own `out/payload.key` and listed, so the shipped kit contents below are not
an assumption. No `cargo test`, `npm test`, typecheck or live run was performed.
The existing UI and DLSS audits (`15-launcher-ui.md`, `16-dlss.md`) cover their
areas in more depth; this report records the backend-side facts and cross-references
them where a finding is shared.

---

## Ranked summary

| # | Sev | Area | Finding |
|---|---|---|---|
| L1 | **High** | depth | The supervisor passes `host` instead of `--inject`; the merged runtime reads that as “no role” and starts a **controller**, so no stub is ever mapped — and if one is already running it exits 0, which the supervisor reads as a successful map |
| L2 | **High** | kit | The shipped kit has no `injector.exe`, but the payload marker, `find_beside` and `set_kit_dir` all require one; a leftover kit is never accepted and a folder kit cannot be selected |
| L3 | **High** | kit / status | `session_status` ignores the embedded kit and looks only at stored settings; on a single-file build it watches the wrong process name and never sees a session |
| L4 | **High** | processes | `processes::snapshot` locks itself to the first overlay name it is given; callers pass different names, and `PrismShadeRuntime.exe` means controller, overlay and depth host all at once |
| L5 | **High** | control | `clear_stale_overlays` can close the controller, but `start_session` keeps the pre-cleanup snapshot and early-returns as if it were still running |
| L6 | **High** | payload / shutdown | Exit closes windows, then immediately deletes the kit without waiting; a held DLL makes `discard` fail silently, and a failed `kit()` is cached as “no kit” for the rest of the process |
| L7 | **Med-High** | payload | `discard` deletes `%LOCALAPPDATA%\PrismShade\kit` on every exit, including when that folder is the kit the person selected |
| L8 | **Med** | depth | Host commands have no timeout and `stop` cannot cancel a host that hangs; one stuck map freezes the supervisor permanently |
| L9 | **Med** | offsets | Update offsets requires `prismshade-injector.exe`, which the shipped payload does not contain; the button fails immediately |
| L10 | **Med** | kit | `reshade` is inferred from `dxgi.dll`, which in the shipped kit is the proxy, not ReShade; Start also checks only injector and overlay, not the runtime DLL, stub or addon |
| L11 | **Med** | DLSS journal | Backup failure is silent and the target is overwritten anyway; Remove ignores restore errors and then deletes the journal, state and all backups |
| L12 | **Med** | DLSS truth | The neural consumer is deliberately left inert, but the page and status call the result “DLSS 5 installed” |
| L13 | **Med** | DLSS startup | Every extraction calls `reapply_if_installed`; with the kit discarded on exit this copies the cached DLSS pieces into the kit again on every launch |
| L14 | **Med** | shaders | `shader_state` returns `Shaders/...` paths for the user root while the UI compares `Community/...` paths, so installed pills never match after a remount |
| L15 | **Med** | shaders / adoption | Adoption keys on file basenames only, ignores rename failures, then deletes the pending folder; mirror cleanup deletes same-named user edits by presence, not content |
| L16 | **Med** | settings | `setKitDir` writes the folder in Rust but not into the React settings object; the next settings save writes the old `kitDir` back and loses the choice |
| L17 | **Low** | captures | A take with a truncated depth payload is counted as one frame and reported complete |
| L18 | **Low** | depth | `logs/depth.txt` is written and cleared but nothing reads it; failures are invisible in Diagnostics |
| L19 | **Low** | payload | An unencrypted `.pskit` is trusted as a plain zip with no per-entry size cap or total cap |
| L20 | **Low** | elevation | ShellExecute quoting only handles spaces; empty or quoted arguments are lost or mangled |

---

## 1. Payload extraction and discard

### 1.1 The container and section reader are sound

`payload::payload_bytes` accepts a `.pskit` PE section first and a trailer second
(`payload.rs:74-82`). The section reader validates MZ, PE, the section table and the
raw range before copying (`payload.rs:86-119`). The container is AES-256-GCM with
the build version as AAD (`payload.rs:19-66`), and a blob that is not `PSA1` is
returned untouched (`payload.rs:45-48`), which is what the unencrypted build needs.
Entry names go through `ZipArchive::enclosed_name` and then `safe_relative`, which
rejects absolute, drive-relative and `..` components (`payload.rs:166-180`,
`:430-461`). This part holds.

### 1.2 High — the shipped kit has no `injector.exe`, so the marker never matches

The evidence is concrete. Decrypting the `.pskit` section of the current
`out/spoofed/PrismShade.exe` gives 64 entries, including:

```
PrismShadeRuntime.exe
PrismShadeRuntime.dll
PrismShadeDepthStub.dll
dxgi.dll
prismshade-reshade.dll
PrismShade.addon
PrismShadePreset.ini
reshade-shaders/Shaders/...
reshade-shaders/Textures/...
```

It does **not** contain `injector.exe`, `overlay.exe`, `prismshade-injector.exe`
or `eurotrucks2.exe`. The build script agrees: `tools/build-spoofed.ps1:212-229`
stages only those names, and `:271-276` says the merged image replaces every
executable of ours in the kit.

`payload::kit` accepts an existing extraction only when
`folder.join("injector.exe").is_file()` is true (`payload.rs:196-200`). That is
false for every shipped kit. The consequences:

* A leftover kit (failed discard, crash, killed launcher) is never accepted. The
  code removes the folder and unpacks again (`payload.rs:203-209`).
* `kit::find_beside` looks for `injector.exe` (`kit.rs:107-113`), and
  `set_kit_dir` refuses a folder without it (`lib.rs:161-165`). A merged kit
  extracted beside the launcher cannot be selected, and `app_info.kit_beside` is
  `null`.
* The kit tests all create `injector.exe` first (`kit.rs:138-150`), so the test
  suite confirms the old shape, not the shipped one.

The marker check itself is reasonable; the predicate is wrong. It should accept
`PrismShadeRuntime.exe` as the injector/marker evidence, or the marker should be
written/checked independently of the binary name.

### 1.3 High — a failed extraction is cached as “no kit” for the process lifetime

`kit()` stores its result in a `OnceLock` and uses `?` inside the initializer:

```rust
EXTRACTED.get_or_init(|| {
   let bytes = Wiped(payload_bytes()?);
   ...
   fs::create_dir_all(&folder).ok()?;
   extract(&bytes, &folder).ok()?;      // payload.rs:209
   ...
})
```

If `extract` fails once — a locked `PrismShadeRuntime.exe`, a full disk, an AV
quarantine — the `None` is cached. Every later `app_info`, `kit_status`,
`kit_dir`, `start_session` and `session_status` sees “no embedded kit” until the
launcher is restarted. The folder is left partially written because the earlier
`remove_dir_all` is ignored (`payload.rs:203`). The UI then offers “Choose kit
folder”, but `set_kit_dir` rejects the folder because `payload::kit()` is now
`None` while the folder has no `injector.exe` (`lib.rs:157-165`). That is a dead
end reachable from a single transient lock.

### 1.4 High — discard runs before the processes that hold the files have exited

The exit handler does:

```rust
depth::stop();
let _ = control::stop_session();
let _ = payload::discard();
```

(`lib.rs:681-690`). `control::stop_session` posts `WM_CLOSE` to the two window
classes and returns immediately (`control.rs:71-101`). It does not wait for the
controller or overlay to exit. `payload::discard` then calls `remove_dir_all` once
and reports by checking the folder (`payload.rs:155-164`). Windows keeps an `.exe`
or loaded DLL locked until the process exits, so this fails while the controller is
still shutting down; the return value is discarded. The next launch re-extracts
into a folder that may still be locked, which is exactly the failure in 1.3.

The comment on `discard` says it is “called on the way out, after the controller
and overlay have stopped” (`payload.rs:151-155`); the code does not enforce that
ordering.

### 1.5 Med-High — discard deletes a folder the person may have chosen

`payload::discard` always removes `payload::target_folder()`, i.e.
`%LOCALAPPDATA%\PrismShade\kit`, regardless of whether this build carries a payload
or the folder was selected through `set_kit_dir`. If a folder-install user points
the launcher at `%LOCALAPPDATA%\PrismShade\kit`, closing the launcher deletes their
kit. The same function is the only cleanup for a leftover packaged kit, so the fix
needs to distinguish “ours, extracted this session” from “a folder the person
chose”.

### 1.6 Low — the unencrypted path has no size ceiling

`open_container` returns a non-`PSA1` blob untouched (`payload.rs:45-48`), and
`extract` has no per-entry or total uncompressed limit (`payload.rs:430-461`). An
unencrypted build (`build-spoofed.ps1 -NoEncrypt`) trusts its own `.pskit`; a
tampered section could fill the profile with a zip bomb. The authenticated build is
protected by the tag; the plain build is not. A cap on entries and total expanded
bytes would close this.

### 1.7 Low — `adopt_pending` and `extract_to` do not use the wiping wrapper

`kit()` wraps the decrypted bytes in `Wiped` (`payload.rs:189`, `:248-266`), but
`adopt_pending` (`payload.rs:365-374`) and `extract_to` (`payload.rs:222-226`) hold
the plaintext in an ordinary `Vec`. These are not attacker-controlled paths, but the
“decrypted buffer is wiped” claim is only true for the main path.

---

## 2. Kit detection and the merged runtime

### 2.1 High — process identity still assumes `injector.exe`

`processes::snapshot_fresh` sets `Running.injector` only for a process named
`injector.exe` (`processes.rs:115-117`), and `watching()` does the same
(`processes.rs:167-169`). The shipped kit runs the controller as
`PrismShadeRuntime.exe` — `control::start_watcher` starts exactly that file
(`control.rs:13-38`), and the controller launches the overlay from the same image
(`windows/controller/MSWindowsController.cpp:640-700`). Therefore:

* `running.injector` is false while the controller is running.
* `session_status` filters the controller log through `running.injector`
  (`lib.rs:193-199`), so the reading is always `Idle`.
* `start_session` sees `running.injector == false` (`lib.rs:256-259`) and calls
  `start_watcher` again on every Start, spawning a controller process that the
  controller singleton immediately turns away (`MSWindowsController.cpp:1370-1382`).
* `open_overlay_soon`'s `seen_injector` stop check (`lib.rs:366-380`) never fires.

`Running.overlay` is equally coarse: it counts every process whose name equals the
selected overlay name (`processes.rs:117-124`). For the merged image that includes
the controller, the overlay, and a depth host invocation — three different roles
with one filename. `clear_stale_overlays` compares only the image path
(`lib.rs:277-283`), so it cannot tell them apart either.

The launcher needs a role signal that does not depend on the filename: command
line (`--overlay`), a named window, a pid file written by the controller, or a
distinct copy name for the overlay.

### 2.2 High — `session_status` never resolves the embedded kit

```rust
let dir = load_settings(&app)?.kit_dir.map(PathBuf::from);
```

(`lib.rs:188`). `start_session` uses `kit_dir(&app)`, which calls `payload::kit()`
(`lib.rs:60-69`), but `session_status` does not. On a single-file build the stored
settings have `kitDir = null`, so:

* `overlay` falls back to `"overlay.exe"` (`lib.rs:191`), not
  `PrismShadeRuntime.exe`;
* `logs` is `None`, so no `injector-*` log is read;
* the reading is `Idle`;
* the UI never shows the running state and Home keeps offering Start.

This is independent of 2.1 and makes the single-file build look dead even when the
controller and overlay are running. `session_status` should use the same
`kit_dir(&app)` resolution as `start_session`.

### 2.3 High — `processes::snapshot` locks onto the first overlay name forever

```rust
REFRESHER.get_or_init(|| {
   let name: &'static str = Box::leak(overlay_name.to_string().into_boxed_str());
   refresher(name);
});
```

(`processes.rs:50-56`). The background refresher keeps the name from the first
call. Callers disagree:

| Caller | Name |
|---|---|
| `session_status` | kit overlay name, or `"overlay.exe"` when settings are empty (`lib.rs:191`) |
| `start_session` | kit overlay name (`lib.rs:218-224`) |
| `offsets_status` | `"overlay.exe"` (`offsets.rs:104`) |
| `roblox_status` | `"overlay.exe"` (`lib.rs:180`) |
| `depth::supervise` | `"overlay.exe"` (`depth.rs:104`) |

On a single-file build, whichever poll wins the startup race fixes the name. If
`overlay.exe` wins, `PrismShadeRuntime.exe` is never seen as an overlay: `running.overlay`
is false, `clear_stale_overlays` skips cleanup, and `open_overlay_soon` thinks no
overlay is running and starts one — alongside the one the controller starts. If
the kit name wins, `offsets_status` and `roblox_status` still get the right Roblox
list (that part is name-independent), but the overlay decision is still based on a
single shared snapshot.

The cache also makes the answers up to 900 ms stale (`processes.rs:34`, `:58-65`),
which matters for the “start then immediately check” paths in `start_session` and
`clear_stale_overlays`.

### 2.4 High — clearing a stale overlay can leave the session with no controller

`start_session` takes one snapshot:

```rust
let running = spawn_blocking(... snapshot(&overlay_name)).await?;
clear_stale_overlays(&dir, &running);
...
if running.injector {
   open_overlay_soon(...);
   return Ok(());
}
```

(`lib.rs:220-259`). `clear_stale_overlays` calls `control::stop_session()`
(`lib.rs:302`), which posts `WM_CLOSE` to both `PrismShadeShaderOverlay` and
`PrismShadeController` (`control.rs:81-98`). It does not update `running`. If the
cleanup closed a controller, `running.injector` is still true, so the early return
opens an overlay without a controller. The UI then has a renderer process and no
watcher, which is the opposite of the intended repair.

The fix is to recompute both fields after cleanup (and before deciding whether the
watcher is already running), and to stop the two roles separately rather than
posting to both classes.

### 2.5 Med — `reshade` is detected from the proxy, not ReShade

`kit::inspect` sets `reshade = dxgi.dll || d3d11.dll` (`kit.rs:86`). In the shipped
kit `dxgi.dll` is the PrismShade proxy (`build-spoofed.ps1:239-247`), so the field
is true even if `prismshade-reshade.dll` is missing. `start_session` checks only
`status.injector && status.overlay` (`lib.rs:212-214`), so a kit missing the
explicit ReShade DLL, `PrismShadeRuntime.dll`, `PrismShade.addon` or the depth stub
still passes the gate and fails later inside the overlay/controller. The field
should reflect the explicit ReShade DLL (or be renamed), and Start should check the
depth stub and runtime DLL it is about to depend on.

### 2.6 Med — Update offsets asks for a file the shipped payload does not have

`offsets::update` requires `kit_dir/prismshade-injector.exe` (`offsets.rs:179-181`).
That file exists in the development kit (`out/launcher-kit/`) but not in the shipped
payload (section 1.2). Clicking “Update offsets” in the single-file build fails at
the first check with “prismshade-injector.exe is missing from the kit folder”. The
merged runtime already contains the same commands under `--inject`; the launcher
should use it when the standalone injector is absent.

---

## 3. Depth supervisor

### 3.1 High — the host is invoked with the wrong role

`run_host` builds:

```rust
let mut command = Command::new(&executable);
command.arg("host");
...
.args(arguments)
```

(`depth.rs:122-135`), so the child sees:

```
PrismShadeRuntime.exe host mapdisguised <pid> <stub> C:\Windows\System32\d3d9.dll
PrismShadeRuntime.exe host patchom <pid> <stub> 33
```

`windows/runtime/MSRuntimeMain.cpp:17-28` recognises exactly `--overlay`, `--host`,
`--inject` and `--view`. A bare `host` matches none of them and falls through to
`prismshade_controller_main`. The result is a controller process, not a mapper.
(The `--host` role is also wrong: it is the fixture self-test host, which rejects
`mapdisguised` and `patchom` as invalid arguments —
`windows/tests/MSDepthHost.cpp:327-338`, `:630`.)

The correct prefix for the injector commands is `--inject`; `patchom` and
`mapdisguised` are parsed there (`windows/loaders/MSWindowsInjector.cpp:600`,
`:825-862`). With the current call, no stub is mapped and no slot is written, and
the visible behaviour depends on whether a controller already exists:

* If one does — the normal Start case — the new child finds
  `Local\PrismShadeWindowsController` already held and exits **0** with
  “Controller already running” (`MSWindowsController.cpp:1370-1382`). `run_host`
  sees a successful status, so `spawn` treats `mapdisguised` as done, waits 2 s,
  runs `patchom`, gets another successful controller exit, and then sets
  `ARMED(Some(pid))` and deletes `logs/depth.txt` (`depth.rs:182-215`). The
  supervisor believes depth is armed; it never retries, and the session has no
  stub.
* If none exists, the child **is** the controller; `run_host` blocks in `.status()`
  until that controller is closed (`depth.rs:143-153`), and the supervisor thread
  is stuck with `ARMED` unset.

Either way depth is absent, and `offsets::collect` waits/fails
(`offsets.rs:130-146`). The false-success path is the worse of the two because it
also writes a clean state.

This is the single highest-impact launcher defect: the depth route is dead on the
shipped image, and the failure looks like “PrismShade started nothing” because the
spawned controller is the only visible result.

### 3.2 Med — no timeout, and Stop cannot cancel a hanging host

`run_host` uses `Command::status()` with no deadline. `depth::stop` only sets
`STOPPING` (`depth.rs:81-83`); it does not kill a child, and `SUPERVISOR` remains
true until the thread returns (`depth.rs:86-88`). A host that hangs in
`mapdisguised` (the mapper's table scan, a suspended client, a driver stall) leaves
the supervisor thread inside `.status()` forever. Stop does not free it, and a
subsequent Start sees `SUPERVISOR == true` and returns without starting a new one
(`depth.rs:69-71`). A timeout plus a kill on stop is needed; the host commands are
one-shot by design.

### 3.3 Low — the pid-only arm record

`ARMED` stores only a pid (`depth.rs:54`, `:90-96`). Windows can reuse a pid after
the old client exits. If the supervisor sees the same numeric pid for a new client,
`armed() == Some(pid)` skips the map (`depth.rs:107-112`), leaving the new client
without a stub. The bridge file's age check (`depth.rs:30-47`) protects the map
path but is not consulted when the arm record matches. Store the process creation
time with the pid.

### 3.4 Low — `logs/depth.txt` is write-only

`record` writes `logs/depth.txt` and a successful arm removes it
(`depth.rs:211-223`). No launcher code reads it; Diagnostics only reads
`injector-*` and `overlay-*` (`lib.rs:489-503`, `Diagnostics.tsx:240-263`). A depth
failure is therefore invisible in the UI, and the file's comment (“The UI reads
this file”) is stale.

### 3.5 Positive

The bridge age check (`depth.rs:30-47`), the map-once / patch-twice sequence
(`depth.rs:160-216`), the `PRISMSHADE_BRINGUP=1` setting (`depth.rs:129-132`), and
the 2 s/3 s settles all match the route documented in
`docs/re/2026-11-20-mv-shared-depth.md:1141-1215`. The only broken part is the
role/argument prefix.

---

## 4. Control start and stop

### 4.1 Start is structured correctly for the merged image

`control::start_watcher` starts `PrismShadeRuntime.exe` with `current_dir(kit_dir)`
and `PRISMSHADE_CLOSE_ROBLOX` (`control.rs:13-38`). With no role argument the
merged runtime defaults to the controller (`MSRuntimeMain.cpp:26-28`), which is the
intended behaviour. `open_overlay` adds `--overlay` only when the chosen name is
`PrismShadeRuntime.exe` (`control.rs:50-52`), and forwards `PRISMSHADE_OUTPUT`,
`PRISMSHADE_FRAMEGEN` and `PRISMSHADE_RECORD_FPS` (`control.rs:53-62`). The
controller reads those exact names and `Session.ini`
(`windows/controller/MSWindowsController.cpp:597-644`), so the two routes agree.

`stop_session` posts `WM_CLOSE` to `PrismShadeShaderOverlay` and
`PrismShadeController` (`control.rs:81-98`); both class names exist in
`windows/platform/MSWindowsHost.h.in:9-10`. It does not kill, which matches its
comment.

### 4.2 High — duplicate controller on every Start (compounded by 2.1)

Because `running.injector` is false for `PrismShadeRuntime.exe`, `start_session`
never takes the “already running” branch; it starts another controller process.
The controller's own `Local\PrismShadeWindowsController` mutex turns the second one
away with exit code 0 (`MSWindowsController.cpp:1370-1382`), so the launcher sees a
successful start and still reports Start as available. This is the user-visible
“Start does nothing / Start keeps spawning” failure.

### 4.3 Med — overlay-start race

`start_session` starts the controller, then `open_overlay_soon` sleeps 2.5 s and
checks `processes::snapshot(name).overlay` (`lib.rs:352-390`). The controller opens
its own overlay as part of bringing the session up
(`MSWindowsController.cpp:640-700`). With the shared-name problem (2.3), the
checker can see the controller as an overlay and skip, or see neither and start a
second renderer. The comment in `lib.rs:335-338` says the controller starts first;
the code does not enforce the order. A controller-owned “overlay ready” marker, or
a role check, would remove the race.

### 4.4 Med — `clear_stale_overlays` treats the controller as an overlay

`running.overlay_path` is the path of whichever process matched the overlay name
(`processes.rs:117-124`). For the merged image that is the controller path, which
equals the expected overlay path, so `foreign` is false. The “unhealthy” branch can
still close both windows (`lib.rs:285-302`), and the reset bug in 2.4 then leaves
no controller. Even without the reset bug, the cleanup is operating on two roles
with one identity.

---

## 5. DLSS 5 install and journal

The full DLSS audit is `16-dlss.md`; the launcher-side facts that matter to this
audit are below. The download pins for the feeder and both NVIDIA archives are
correct (`dlss5.rs:25-53`), and the feeder extraction is allow-listed by basename
(`:251-279`).

### 5.1 Med-High — the journal fails open

`Journal::remember` returns without adding an entry when the backup copy fails:

```rust
if fs::copy(target, &copy).is_err() {
   return;
}
...
self.entries.push(...)
```

(`dlss5.rs:456-471`). `copy_journaled` then copies over the target regardless
(`:482-483`). On Remove, a target with no journal entry is not restored and is
deleted by the caller (`:591-605`, `:685-695`). A full disk, a locked file or a
permission error during backup turns a reversible install into an unrecoverable
overwrite.

### 5.2 Med-High — Remove ignores restore errors and then destroys the backups

`remove` iterates the journal, ignores every `fs::copy`/`remove_file` result
(`dlss5.rs:685-695`), then removes `journal.json`, `state.json` and the whole
`backup` folder (`:697-699`). One locked target loses that file's original, and the
backup that could have repaired it is then deleted. Remove should abort (and keep
the journal) on the first failed restore.

### 5.3 Med — install can report success with pieces missing

`install` copies the feeder and optional neural/runtime files with
`copy_journaled`, which returns `Ok(())` when the source is absent
(`dlss5.rs:475-478`). It then writes state and returns `status`, whose `installed`
field checks only the addon and the effect (`:774-787`). Missing
`nvngx_dlss.dll`, `nvngx_dlssnr.dll` or `OptiScaler.dll` does not fail the install;
the page can show “Installed · DLSS 5” with the pipeline incomplete. The missing
list is computed (`:789-800`) but not enforced.

### 5.4 Med — the neural pass is inert by design, but the UI says otherwise

The mode 5 branch copies `OptiScaler.dll` beside the kit and writes
`OptiScaler.ini`, but explicitly does not load it: the comment at
`dlss5.rs:632-645` says it “ships beside the kit, inert, until a loader that works
is found.” The page still says “Installed · DLSS 5” and “Restart the overlay”
(`Dlss.tsx:92`, `:188-199`). This is a truthful-status problem as much as a
technical one; either wire a loader or label the state as feeder-only.

### 5.5 Med — reapply on every extraction copies the cached pieces back

`payload::kit` calls `dlss5::reapply_if_installed(&folder)` (`payload.rs:213`).
`reapply_if_installed` runs a full `install` when `state.json` exists and the kit
has `prismshade-reshade.dll` (`dlss5.rs:705-713`). Because the kit is deleted on
exit (section 1.4), every launch extracts the kit and then copies the cached DLSS
files back — potentially ~147 MB before the window is interactive
(`16-dlss.md` D15). It also rewrites `OptiScaler.ini` wholesale (`:642-645`,
`:653-657`), so any settings the feeder wrote are lost on the next extraction.

### 5.6 Low — neural download is an unpinned moving target

`fetch_neural` requests `releases/latest` (`dlss5.rs:296-306`), takes the first
`.zip` asset (`:308-312`), and verifies only if the API supplied a `digest`
(`:317-323`). If GitHub omits `digest`, the archive is written and unpacked
unverified. The page says “verified against the published digest”
(`Dlss.tsx:226-229`); that is not true for every asset. Pinning the tag and a local
SHA-256, as the feeder and runtimes do, would make the claim true.

### 5.7 Low — journal/backup naming and containment

Backup names are `{entries.len()}-{filename}` (`dlss5.rs:461`). Dropping an entry
via `drop_journaled` (`:591-605`) can make a later `remember` reuse an index and
overwrite an existing backup, so a later Remove can restore the wrong file. The
journal stores absolute target paths (`:451`) and Remove acts on them without a
containment check (`:686`); a hand-edited `journal.json` can direct a delete
outside the kit. This is local-user data, but the file is in a writable profile
folder and should still be treated as data, not permission.

---

## 6. Shaders and the mirror

### 6.1 The install root is consistent with the controller's mirror

The launcher writes installed effects under
`%LOCALAPPDATA%\PrismShade\user-effects\Shaders\Community\...`
(`shaders.rs:177-188`, `:354-368`). The controller mirrors the person's effects
into the kit at `reshade-shaders\Shaders\User` and textures at
`reshade-shaders\Textures\User`, and rewrites `ReShade.ini` to search only the
kit's library (`windows/controller/MSWindowsController.cpp:300-358`). The
launcher's adoption code deliberately excludes `shaders/user/`,
`shaders/imported/` and `textures/user/` when harvesting the kit
(`payload.rs:407-414`), which prevents the mirror from being adopted as the
person's own work. That is the right shape.

The path validation in `shaders::prepare_package` is also solid: symlinks are
rejected, every component is checked, archive/expanded/file caps are enforced, and
conflicting Windows paths are refused (`shaders.rs:313-352`). The archive fetch is
capped (`:304-311`), and the catalog allow-list is checked before any network call
(`:89-116`).

### 6.2 Med — `shader_state` and the UI speak different path dialects

`list_installed` walks both roots and returns paths relative to each root
(`shaders.rs:370-392`). For the user root that is
`Shaders/Community/<owner>/<repo>/<ref>/<file>`. The UI compares against
`effectPath(entry)` (`effects.ts:44-46`), which returns
`Community/<owner>/<repo>/<ref>/<file>` — no `Shaders/` prefix. After the page
remounts and reloads `shader_state`, no installed effect matches its pill. The
install result itself uses `Source::installed_path` (`shaders.rs:49-52`), which
also has no `Shaders/` prefix, so the pills only appear immediately after an
install and disappear on the next reload. This is the same finding as
`15-launcher-ui.md` 4.1, with the backend evidence here.

### 6.3 Med — adoption loses files in three ways

1. `shipped` is a set of **basenames** from the payload (`payload.rs:281-291`).
   `harvest` skips any file whose basename is shipped, regardless of its relative
   path (`:398-401`). A person's edited `PrismShadeColor.fx` or a same-named
   community effect is not adopted, and the old kit is then removed.
2. `fs::rename` failures are ignored (`:425`). The pending folder is removed
   unconditionally after the harvest (`:304`), so a file that could not be moved
   (cross-volume, locked, permission) is deleted with it.
3. `discard_mirror_copies` deletes a `Shaders/User` or `Textures/User` tree when
   every file under it exists beside it (`:313-358`). It checks presence, not
   content. A user's edited copy with the same relative name as the original is
   deleted as “a mirror”.

The mirror filter in `harvest` (`:407-414`) is a good guard, but the adoption
logic still needs a path-aware key and a failure-preserving move.

### 6.4 Low — basename dedupe hides 474 catalog entries

`install` drops a selected effect when a file with the same basename was already
seen (`shaders.rs:100-108`). The catalog has 2,049 entries; the UI reports
“selected” in entries and “installed” in resulting paths. `15-launcher-ui.md` 4.2
counts 474 dropped entries. Those effects stay selected because the result never
names them, so a retry has the same outcome. This is a UI/selection contract issue,
but the backend dedupe is where the drop happens.

### 6.5 Low — first technique only

`first_technique` (`shaders.rs:211-223`) enables only the first `technique` in a
downloaded `.fx`. Effects with multiple techniques are installed with one enabled;
the rest are visible in the ReShade UI but not in the preset. This may be
intentional, but it is not stated in the result or the page.

---

## 7. Settings

### 7.1 High — choosing a kit folder is lost on the next save

`set_kit_dir` writes the new folder to disk and returns only `KitStatus`
(`lib.rs:156-173`); it does not emit a settings-changed event or return the updated
`Settings`. `App` holds a whole `Settings` object and saves that object on every
change (`App.tsx:128-131`, `api.ts:124-130`). Onboarding and the Settings page call
`setKitDir` and leave the in-memory `settings.kitDir` at its old value
(`Onboarding.tsx:42-53`, `Settings.tsx:92-105`). The next toggle or accent change
writes the old `kitDir` back — `null` on a first run, which `Settings::sanitized`
turns into `None`, or a previously valid folder, which silently replaces the new
choice (`settings.rs:130-142`). The chosen kit is lost either way. This is
`15-launcher-ui.md` 1.1; the backend side is that `set_kit_dir` has no way to
return or publish the new object.

### 7.2 Med — a damaged settings file is silently replaced by defaults

`Settings::load` returns `Settings::default()` when JSON parsing fails
(`settings.rs:144-169`) and does not rename or preserve the damaged file. The next
save overwrites it. A truncation or a manual edit loses every setting with no
message. Keeping a `.bak` and surfacing a load error would be cheap.

### 7.3 Low — save ordering and revision echo

Every toggle triggers a whole-object save with no sequence guard
(`App.tsx:128-131`). Two rapid changes can resolve out of order and the later
response can overwrite the earlier UI state. `save_settings` returns `clean` before
`Settings::save` stamps the revision (`lib.rs:133-139`, `settings.rs:171-182`), so
the frontend can hold revision 0 while the file holds revision 2. Neither is
dangerous, but both make the displayed state disagree with the file.

### 7.4 Positive

`sanitized` drops relative or non-existent kit folders (`settings.rs:130-142`);
`save` writes a `.tmp` and renames (`:171-182`); the migration from revision 1
clears a stored watcher flag that was never a choice (`:74-77`, `:160-166`); and
the `PRISMSHADE_BUNDLED_KIT` branch checks four status flags before adopting the
folder (`lib.rs:44-55`; the `reshade` flag has the proxy caveat from 2.5). The output-scale/capture-fps mappings
(`settings.rs:53-72`) agree with the controller's `Session.ini`
(`MSWindowsController.cpp:597-644`).

---

## 8. Other findings

### 8.1 Low — a truncated depth payload is reported complete

`captures::depth_frames` reads the 16-byte fixed record, takes the payload size,
then `seek`s forward and increments `frames` (`captures.rs:64-75`). `Seek` past EOF
succeeds; the next `read_exact` then fails and returns `(frames, true)`. A take cut
in the middle of a frame's payload is therefore counted as a completed frame. The
test only cuts the fixed header (`captures.rs:269-285`), so it does not catch this.
Check the file length before seeking, or verify the position after the seek.

### 8.2 Low — elevation argument quoting is narrow

`quoted` adds quotes only when the argument contains a space and does not already
start with `"` (`elevation.rs:20-27`). An empty argument becomes nothing, and an
argument with an embedded quote is passed through unescaped. `--extract-kit` is
handled before elevation (`main.rs:4-14`), so the common path is fine; the generic
relaunch is still lossy for unusual arguments.

### 8.3 Low — `read_log` / `read_overlay_log` depend on the log existing

`read_log` returns “There is no injector log yet.” when no `injector-*` file is
present (`lib.rs:489-503`); Diagnostics treats the error as an empty list
(`Diagnostics.tsx:243-253`). That is acceptable, but for a single-file build the
logs are under the extracted kit and are deleted at exit, so Diagnostics shows
nothing after a restart even though the previous session failed. A copy of the
last session's logs into a persistent folder would make post-mortem diagnostics
possible.

---

## 9. Test coverage gaps that let these through

| Gap | Current test | What is missing |
|---|---|---|
| merged kit shape | `kit.rs` tests create `injector.exe` (`:138-150`, `:191-198`) | a kit with only `PrismShadeRuntime.exe`, and `find_beside`/`set_kit_dir` accepting it |
| payload marker | `payload.rs` tests only prove a test binary has no payload (`:537-541`) | a fixture `.pskit`/trailer, marker reuse, failed extraction retry |
| depth arguments | none | an assertion that the host is started with `--inject`, and a timeout/kill test |
| process identity | `processes.rs` tests only name predicates (`:207-228`) | controller run as `PrismShadeRuntime.exe`; overlay/controller distinction; sticky-name race |
| session status | none | a bundled kit with `settings.kitDir = null` still reports `PrismShadeRuntime.exe` and reads its logs |
| stale overlay reset | none | cleanup closes the controller; Start must restart it |
| DLSS journal | `edit_list_line` test (`dlss5.rs:863-874`); network round-trip ignored (`:880-923`) | backup failure, locked restore, non-atomic journal |
| shader state paths | `list_installed` is not tested across both roots | `Shaders/` prefix vs `effectPath` |
| settings round-trip | backend round-trip (`settings.rs:268-277`) | frontend `setKitDir` then a settings toggle |
| captures | header-only truncation (`captures.rs:269-285`) | payload truncation |

---

## 10. Smallest fixes, in order

1. **Depth argument**: change `depth.rs:125` from `.arg("host")` to
   `.arg("--inject")`. Add a `--self-test`-style assertion or a unit test on the
   constructed argv. This alone restores the documented depth route.
2. **Process identity**: resolve the controller name from the kit
   (`PrismShadeRuntime.exe` vs `injector.exe`), use it in `processes.rs` and
   `watching()`, and make `snapshot` accept a set of names or key its state by name.
   Stop treating “any process with the overlay name” as an overlay.
3. **Embedded kit in status**: make `session_status` use `kit_dir(&app)` and pass
   the resolved overlay name; this removes the wrong-name race and restores the
   bundled UI.
4. **Marker and folder checks**: accept `PrismShadeRuntime.exe` wherever
   `injector.exe` is currently required in `payload.rs:197`, `kit.rs:107-113` and
   `lib.rs:161-165`; or write a role-neutral marker file.
5. **Discard**: wait for the controller/overlay pids to exit (bounded), retry the
   remove, report failure, and never delete a folder that was selected through
   `set_kit_dir`.
6. **Stale cleanup**: recompute `Running` after `clear_stale_overlays`, and close
   the controller and overlay by pid/role rather than posting to both classes.
7. **Offsets**: use `PrismShadeRuntime.exe --inject dump ...` when
   `prismshade-injector.exe` is absent.
8. **DLSS**: make `remember` return a `Result` and fail the install on backup
   failure; make `remove` abort and keep the journal on a failed restore; pin the
   neural tag/digest; label the inert mode truthfully.
9. **Shaders**: return one path dialect from `list_installed` (or strip `Shaders/`
   in the UI); key adoption by relative path; do not delete a mirror directory
   based on presence alone; preserve a pending folder when a move fails.
10. **Settings**: have `set_kit_dir` return the updated `Settings` (or emit the
    saved object), and update the React state from it; keep a `.bak` on a damaged
    load.

---

## Appendix — call graph used

```
main
  extract_kit_argument  -> payload::extract_to / adopt_pending
  ensure_elevated       -> elevation::relaunch_elevated_if_needed
  start_guard (spoof)
  run
    app_info / kit_status / get_settings
      load_settings -> Settings::load
      payload::kit -> payload_bytes -> section/trailer -> open_container -> extract -> adopt_user_effects -> dlss5::reapply_if_installed
    start_session
      kit_dir -> payload::kit
      kit::inspect
      processes::snapshot(overlay_name)
      clear_stale_overlays -> control::stop_session
      write_session_file (Session.ini)
      roblox::launch (optional)
      depth::start -> supervisor -> run_host("host", ...)
      control::start_watcher -> PrismShadeRuntime.exe (controller)
      open_overlay_soon -> control::open_overlay -> PrismShadeRuntime.exe --overlay
    session_status
      load_settings (not kit_dir) -> processes::snapshot("overlay.exe") -> logs
    stop_session
      depth::stop; control::stop_session (WM_CLOSE)
    Exit
      depth::stop; control::stop_session; payload::discard
```

The two places the graph disagrees with the shipped image are the `host` argument
in `depth::start` and the `injector.exe`/stored-settings assumptions in the status
path.
