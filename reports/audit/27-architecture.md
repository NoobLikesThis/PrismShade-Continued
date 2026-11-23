# 27 — Merged PrismShadeRuntime design review

Read-only review of `C:\Users\Kai\Windows-prism-shade`. No source was modified. One command was run
(`PrismShadeRuntime.exe` with the exact argument vector `depth.rs` builds — exit code only, no client
touched); everything else is a static read of the cited lines.

Scope: the role merge landed in `df35ae8` ("One image for every role"), its callers in
`launcher/src-tauri/src/`, the IPC between the roles, the identity checks those channels rely on,
and the kit definitions that decide what ships. Manual-map, stub and hook internals are covered by
audits 02 and 03 and are not repeated here.

Severity: **S1** the shipped path cannot work · **S2** works only under a narrow condition, or
silently selects the wrong object · **S3** latent, documentation or code-health.

---

## Verdict

The merge holds as a **source-level refactor** and does not hold as a **shipped system**.

- The role functions are cleanly separated and the single image builds: `out/windows-x64/artifacts/
  PrismShadeRuntime.exe` exists (624,640 bytes, 23 Nov 22:01), while `windows/build-msvc` was never
  re-configured for it (no `runtime.dir` in `CMakeFiles/TargetDirectories.txt`).
- Every consumer of the image — the launcher, the overlay's control channel, the packaging gates,
  the bootstrap and the docs — still speaks the six-binary language. In the kit that exists today
  (`out/launcher/target/release` has `injector.exe`, `eurotrucks2.exe`, no
  `PrismShadeRuntime.exe`), the merged design is not present at all.
- Where the launcher was updated, two role tokens are wrong and the depth supervisor cannot arm.
  Where the launcher was not updated, the control channel rejects the merged controller.

**Minimal coherent version:** one role-token table shared by C++ and Rust, one kit manifest read by
every gate, and one depth transport. Details under *Simplifications*.

---

## Summary

| # | Severity | Axis | Finding |
|---|---|---|---|
| 1 | S1 | roles | `depth.rs` runs `PrismShadeRuntime.exe host …`; the merged image only knows `--host`, so the controller takes the call and rejects the arguments (measured exit 2). |
| 2 | S1 | roles | Even with the token fixed, `mapdisguised`/`patchom` live in the **inject** role, not the host role; `--host` is the test fixture. Depth still would not arm. |
| 3 | S1 | identity / IPC | The overlay's control client accepts only a server whose image is `kit\injector.exe`. A merged controller is `PrismShadeRuntime.exe`, so the control session is refused. |
| 4 | S1 | kit | Five kit definitions (packager, verifier, bootstrap, msdev, staging) require the old six binaries and never copy the merged image. No gate can produce or accept a merged kit. |
| 5 | S1 | kit | `payload::kit()` uses `injector.exe` as its completeness marker, so a merged install deletes and re-extracts the whole kit on every launch. |
| 6 | S1 | roles | The merged image carries the controller/inject roles but is not in the `requireAdministrator` manifest list; elevation now depends on who started it. |
| 7 | S2 | identity | Every role is the same process name. Launcher state keyed on `injector.exe` never matches, and every same-named process counts as "the overlay". |
| 8 | S2 | kit | Kit completeness has no single authority: the stub is optional in the packager and absent from `kit::inspect`, but hard-required by the depth supervisor. |
| 9 | S2 | identity | `offsets.rs` still calls `prismshade-injector.exe dump`, keyed to the installed (not running) client, and reports a cached key it never read. |
| 10 | S2 | IPC | Depth has four transports and three discovery mechanisms; the declared contract (bridge page) is not the one the overlay reads first (pipe). |
| 11 | S2 | IPC | The bridge page is described by two headers; the static asserts cover one short range, so a new field is still a two-file edit. |
| 12 | S2 | identity | The control protocol has a version byte but no build identity; mixed kit versions pass the 72-byte schema. |
| 13 | S2 | build | Two targets output `PrismShadeRuntime` (`.exe` and `.dll`) into one artifacts directory; the linker PDB name collides in non-hardened builds. |
| 14 | S3 | roles | Seven executable targets still build around the one image; duplication has already drifted (`depth.rs` updated, `offsets.rs` not). |
| 15 | S3 | identity | The bridge discovery file is pid-keyed with no creation time; pid reuse can point the overlay at the wrong process. |
| 16 | S3 | kit | The merged image is in no signing list, and Smart App Control has refused unsigned images on this machine. |
| 17 | S3 | docs / tests | No ADR for the merge, the ADR index is stale, the kit test still asserts `injector.exe`, and user docs say `injector.exe`. |

---

## 1. S1 — the depth supervisor calls a role the image does not have

The merged image dispatches on the literal `--host` (`windows/runtime/MSRuntimeMain.cpp:19-29`).
The launcher passes the bare word:

```rust
// launcher/src-tauri/src/depth.rs:11
const HOST: &str = "PrismShadeRuntime.exe";
// :125
command.arg("host");
```

`MSRuntimeMain` sees `arguments[1] == L"host"`, falls through to
`prismshade_controller_main` (`:28`), and the controller's argument validator rejects
`host mapdisguised …` with `ERROR invalid launch arguments` (`windows/controller/
MSWindowsController.cpp:1228`).

Measured, not inferred: the built `out/windows-x64/artifacts/PrismShadeRuntime.exe` was started with
`host mapdisguised 1234 C:\kit\PrismShadeDepthStub.dll C:\Windows\System32\d3d9.dll` and exited
**2** with empty stdout/stderr. `supervise()` turns that into a recorded error and returns
(`depth.rs:108-112`), so the supervisor stops for that Start, and every later Start repeats it.

Fix direction: pass `--inject` (see finding 2) and keep the token in one place (see
*Simplifications*).

## 2. S1 — `--host` is the test fixture, not the depth route

The map/patch verbs are in the **inject** role:

- `patchom` / `restoreom` — `windows/loaders/MSWindowsInjector.cpp:825-842`
- `mapdisguised` — `:843-863`
- `mapsection` — `:864-884`
- fall-through to `runtime_command` — `:895`

`prismshade_host_main` contains only self-tests (`--self-test`, `--manual-self-test`, …) and writes
its fault log to a hard-coded `C:/Users/Public/ps_host_fault.log`
(`windows/tests/MSDepthHost.cpp:630-647`, `:619`). That translation unit is linked **into the
shipped merged image** (`windows/CMakeLists.txt:186`). So `--host` in production is a fixture
runner, and the route the launcher wants is `--inject mapdisguised/patchom`.

Fixing only the `--` prefix therefore still leaves depth dead. The role vocabulary, not just the
prefix, is split.

## 3. S1 — the control channel rejects a merged controller

The overlay's client side verifies the pipe server by image path:

```cpp
// windows/controller/MSControlPipe.cpp:107
!process_image_matches(server.get(), kit / L"injector.exe")
```

The controller's server side was updated to its own image
(`windows/controller/MSWindowsController.cpp:806`, `runtime_image()`), but the client side was not.
`std::filesystem::equivalent` requires the same file, so even a byte-identical copy named
`injector.exe` would not satisfy it unless it is the same file object.

The dependency is documented as a contract in the pre-merge record
(`docs/re/2026-11-20-mv-shared-depth.md:1043-1049`) and repeated in `tools/stage-test-kit.ps1:6-7`.
Consequence: the controller can identify the overlay, the overlay refuses the controller, and every
manual / attach / preview session fails at discovery. `control_request` and `control_exchange` are
now asymmetric.

Fix direction: verify a **kit identity**, not an image name — a build id exchanged in the control
packet, checked against the kit manifest. The pipe ACL (`D:P(A;;GA;;;<user SID>)`,
`MSControlPipe.cpp:79-86`) plus pid+creation already provides the security; the path check adds
"same kit", which a build id does better.

## 4. S1 — no gate produces or accepts a merged kit

The merged image is in **none** of the five kit definitions:

| Definition | What it demands | Merged exe |
|---|---|---|
| `tools/package_windows.py:32-34` | `injector.exe`, `overlay`, `PrismShadeRuntime.dll`, `prismshade-injector.exe`, `prismshade-depth.exe`, `prismshade-depth-host.exe`, … | absent |
| `tools/verify_distribution.py:12-20` | same list plus `PrismShade.exe`, loader DLLs | absent |
| `windows/bootstrap/PrismShadeBootstrap.cs:15-23` | same list | absent |
| `tools/msdev.ps1:52-60` | launcher-kit copy list | absent |
| `tools/stage-test-kit.ps1:55-67` | test kit copy list | absent |
| `tools/build-zip.sh:45-55` | `KIT_FILES` | absent |

The one image exists only as a CMake target and a build artifact. `out/launcher/target/release`
still holds the six old files (plus `eurotrucks2.exe`), so the launcher that is installed today
cannot start a merged kit and the merged kit cannot be packaged.

This is not only a copy-list problem: `windows/tests/test_windows_package.py:33-35` asserts the old
names, so the packaging test ratifies the pre-merge shape.

## 5. S1 — a merged install re-extracts the kit on every launch

`launcher/src-tauri/src/payload.rs:197-213` treats `injector.exe` as proof that the embedded payload
is already unpacked:

```rust
if folder.join("injector.exe").is_file()
   && fs::read_to_string(&stamp)…
{ return Some(folder); }
let _ = fs::remove_dir_all(&folder);
…
extract(&bytes, &folder)…
```

A merged kit has no `injector.exe`, so the fast path never matches: every launch deletes the kit
folder, re-extracts the payload, re-adopts user effects and reapplies DLSS. That is both a startup
cost and a window in which the kit is incomplete while another role may be reading it.

Fix direction: the payload marker must name the role image, or better, validate the manifest's
files rather than one sentinel.

## 6. S1 — the merged image lost the elevation guarantee

The three binaries that open a handle to the client carry
`/MANIFESTUAC:level='requireAdministrator'`:

```cmake
# windows/CMakeLists.txt:248-251
foreach(elevated_target prismshade-injector injector overlay)
   target_link_options(${elevated_target} PRIVATE "/MANIFESTUAC:level='requireAdministrator'")
endforeach()
```

`runtime` is not in that list (`:178-194`), yet it now contains the controller and inject roles that
call `OpenProcess` on a Hyperion-protected client and spawn `--inject` children. When started by the
elevated Tauri launcher the token is inherited and the gap is invisible; a double-click of
`PrismShadeRuntime.exe` produces a controller that cannot attach and a host that fails with
`ERROR_ACCESS_DENIED` several layers down. The comment above the `foreach` states the intent that is
now false for the only shipped image.

## 7. S2 — role identity is invisible to the OS

Every role is `PrismShadeRuntime.exe`, and the launcher still identifies roles by process name:

- `processes.rs:115` — `injector` is true only for `injector.exe`.
- `processes.rs:117-124` — any process named like the overlay counts as the overlay; with the merged
  name that includes the controller, `--host` fixture and `--inject` children.
- `lib.rs:197` — session reading is filtered by `running.injector`, so the UI never shows a stage.
- `lib.rs:256` — `running.injector` is false, so Start spawns a second controller each time.
- `lib.rs:273-316` — stale-overlay cleanup can `taskkill /F /T` the controller and its host children.
- `lib.rs:384` — the "is an overlay already running" guard is satisfied by any role, including an
  `--inject` child, so the launcher may skip opening the overlay.

A merged image needs a role marker the OS exposes: the command line (read it via WMI/NtQuery, not
just the image name), a window class, or a named object per role. Name equality is no longer an
identity.

## 8. S2 — there is no single kit manifest

The stub is the clearest case:

- `package_windows.py:39-41` copies `PrismShadeDepthStub.dll` only **if it exists**.
- `kit.rs:97-99` reports `injector`, `overlay`, `addon_file`, `reshade` — never the stub.
- `depth.rs:165-168` hard-fails at Start when the stub is missing.

So a kit can pass `inspect`, packaging and verification without the one file the depth route cannot
run without; the failure appears in the user's session instead of the build. `docs/open-issues.md`
already records the same class ("exactly how the depth stub went out with two exports missing") and
says `stage-test-kit.ps1` is run by hand.

One manifest — role image, stub, add-on, ReShade proxy, optional components, hashes — read by all
six gates, is the structural fix.

## 9. S2 — offsets identity is split from the merged image

`offsets.rs` still invokes the pre-merge binary and subcommand:

```rust
// :179
let host = kit_dir.join("prismshade-injector.exe");
// :111
command.arg("dump").arg(pid.to_string()).arg(entry);
```

The merged role is `--inject dump …` (`MSWindowsInjector.cpp:612`). A merged-only kit fails this
path exactly as it fails depth, with a different error message.

Two identity weaknesses are independent of the merge:

- The key is read from the **installed** client on disk (`offsets.rs:70-73`), not from the running
  process; a portable client (this repo's test clients live in `Downloads`) can be a different build
  from the installed one, and the dump is still filed under the installed key.
- `describe()` sets `cached` to the installed key whenever any route file exists
  (`offset.rs:92`), without reading the dump's own key. The UI can say "cached for this build" about a
  file written for another build. `outdated` is computed separately and correctly, so this is a
  reporting lie rather than a wrong binary, but it is the same identity surface.

The PE key itself (`TimeDateStamp-SizeOfImage`) is the right choice and matches the injector's
validation; keep it.

## 10. S2 — depth has four transports and three discovery paths

Carriers:

1. `\\.\pipe\PrismShadeDepth-<pid>` — `DepthHeader` + payload (`MSDepthPacket.h:20-40`,
   `MSOverlayFeed.cpp:75-121`).
2. Bridge page `BridgeFrame` / `BridgeSharedDepth` (`MSDepthPacket.h:45-117`), read via
   `%TEMP%\prismshade-bridge-<pid>.txt` (`MSOverlayFeed.cpp:286`).
3. Proxy named section `Local\PrismShadeProxyDepth-<pid>` (`windows/proxy/MSProxyDepth.cpp`).
4. Shared texture NT handle carried in the bridge record (GPU payload).

The build declares the bridge the only publisher — `PRISMSHADE_ALLOW_PIPE_PUBLISHER` defaults OFF
and `windows/CMakeLists.txt:384-387` says "the bridge page is the only publisher" — while the
overlay's primary read loop is the pipe, with the bridge as a stand-down-when-pipe-is-fresh fallback
(`MSOverlayFeed.cpp:270-275`). Both paths are live in the current shipped shape.

This is the largest structural weight in the subsystem: four readers, four failure modes, and the
repo's history shows each one being debugged separately (`docs/re/2026-11-20-mv-shared-depth.md
§12h.11`, `HANDOFF.md:1066-1087`).

## 11. S2 — the bridge page has two descriptions

`windows/bridge/MSBridgeLayout.h` exists because fields collided twice, and it says "every offset
lives here now" (`:1-8`). It does not: the older shared-depth/colour block is still in
`windows/transport/MSDepthPacket.h`:

- `BridgeSharedOffset = 0x380` (`MSDepthPacket.h:117`) vs `psbridge::kFaultRecord = 0x760`,
  `kSharedColorPage = 0x1DC0` (`MSBridgeLayout.h:14,97`).
- `BridgeSharedColorOffset = 0x1DC0` (`MSDepthPacket.h:118`) duplicates
  `psbridge::kSharedColorPage`.

The compile-time overlap checks only cover `0xB60..0xB88` (`MSBridgeLayout.h:48-57`). Every other
block is trusted by arithmetic. A new field still requires editing two headers, which is the
condition the header was written to end.

## 12. S2 — the control protocol has no build identity

The packet is 72 bytes with a magic and a version byte (`MSControlState.h:40-45`); decoding accepts
version 1 and validates flags/stage (`:58-79`). Nothing carries a kit build id, protocol revision
beyond that byte, or the sender's role. A launcher from one build and a kit from another will
handshake as long as the struct shape matches — and kit skew is exactly the failure the packaging
notes keep recording.

## 13. S2 — two targets, one output name

`windows/CMakeLists.txt` produces both:

- `PrismShadeRuntime.dll` — `add_library(PrismShadeRuntime SHARED …)`, `PREFIX ""` (`:388-396`).
- `PrismShadeRuntime.exe` — `add_executable(runtime WIN32 …)`, `OUTPUT_NAME "PrismShadeRuntime"`
  (`:178-187`).

Both land in `${CMAKE_BINARY_DIR}/artifacts` (`:531-538`). MSVC's linker writes
`$(OutDir)$(TargetName).pdb`, so the two Debug/Release builds contend for one `PrismShadeRuntime.pdb`;
whichever links last wins and a debugger attached to the other image loads the wrong symbols. The
hardened build suppresses PDBs (`prismshade_windows_harden`, `:117-131`), which hides it there.
Give the images distinct names; the merged image replacing the legacy runtime name is also a human
hazard (`kit.rs` looks for `PrismShadeRuntime.exe`, the controller requires
`PrismShadeRuntime.dll`).

## 14. S3 — the merge added a shape without retiring the old ones

Seven executable targets remain: `prismshade-injector`, `injector`, `prismshade-depth-host`,
`prismshade-depth`, `overlay`, `runtime`, `prismshade-render` (`CMakeLists.txt:150,196,214,226,233,
357,178`). They compile the same role mains three ways: `MSRoleEntry.cpp` (single role),
`MSRuntimeMain.cpp` (all roles), and test-only hosts. The merge was landed in the launcher and the
role dispatch but not in the build graph or the kit, and the two halves have already drifted:
`depth.rs` was changed, `offsets.rs` was not.

`runtime` also contains the fixture harness (`tests/MSDepthHost.cpp` at `:186`), which means the
shipped image carries self-test entry points and a write to `C:/Users/Public/ps_host_fault.log`
(finding 2). Role images should be built from role sources, not from the test tree.

## 15. S3 — bridge discovery has no process identity

The mapper writes `%TEMP%\prismshade-bridge-<pid>.txt` (`windows/loaders/MSManualMap.cpp:3355`,
`:6109`, `:6315`, `:6838`). The overlay reads it and opens `PROCESS_VM_READ` on that pid
(`MSOverlayFeed.cpp:286-313`). The file carries no creation time, and `bridge_is_live` in the
launcher compensates by comparing the file's mtime against the process start (`depth.rs:30-47`) —
a heuristic over two clocks. A recycled pid with a stale file points the overlay at a different
process; `ReadProcessMemory` then fails safely, but the route reports "no bridge" rather than "wrong
process". Put the target creation time in the file, as the control protocol already does.

## 16. S3 — signing identity does not include the new image

`sign-build.ps1:4-11` and `sign-fresh.ps1:14` sign `prismshade-injector.exe`, `overlay.exe`,
`PrismShadeProducer.dll` and the probe hosts. `PrismShadeRuntime.exe` is in neither list.
`HANDOFF.md:2718-2724` records Smart App Control refusing an unsigned host on this machine. If SAC
is strict, the merged image — the only entry point of the merged product — is the one file that is
not signed.

## 17. S3 — the decision and the docs were not updated

No ADR covers the role merge; the index in `docs/README.md` still stops at 0039/0049 and omits
0040-0048. `windows/TESTING.md` and `windows/README.md` instruct the user to run `injector.exe`
(`TESTING.md:7,88,212`; `README.md:46,55,85`). The Rust kit test still creates `injector.exe`
(`kit.rs:141`), so the test suite asserts the pre-merge contract. The rationale comment in
`MSRuntimeModes.h:5-14` — "that is what MV does and it is the only way to keep our own code out of a
folder" — is not supported: MV ships a separate external overlay and an in-client DLL, and the old
multi-binary kit also kept code out of the client folder. The real reason is fewer files, which is
fine; state that instead.

---

## What holds

These are worth keeping as-is; the merge did not damage them.

- **Role separation inside the image.** Each role owns its subsystem, role functions take no shared
  mutable state, and argv dispatch is the right shape for one image
  (`MSRuntimeModes.h`, `MSRuntimeMain.cpp`). Nothing in the merge mixes controller and overlay
  globals.
- **Process identity on the control channel.** pid + creation time + same account + same session,
  checked on both ends, with a user-scoped pipe ACL
  (`MSControlPipe.cpp:21-57,79-86`, `MSControlState.h:10-14`). This is stronger than the image-path
  check that sits beside it; the path check is the part that broke, not the identity model.
- **PE identity for offsets.** `TimeDateStamp-SizeOfImage` is stable across a rebuild of the client
  and matches the injector's own validation (`offsets.rs:37-64`, `:230-232`). Auto-harvest keyed to
  it is the right mechanism.
- **The bridge layout header and its compile-time asserts.** The idea is correct even though the
  coverage is incomplete (finding 11).
- **The kit boundary.** Nothing is written into the client folder; the stub is mapped from the kit;
  the ReShade proxy and add-on are loaded by name (`README.md`, `docs/re/2026-11-20-mv-shared-depth.md
  §12h.11`). This survived the merge and should not be reopened.
- **The merged image builds.** It exists in `out/windows-x64/artifacts` and links all role functions;
  the blocker is downstream of CMake.

---

## Simplifications, in dependency order

1. **One role-token table, two languages.** Define the tokens once (`controller`, `overlay`,
   `inject`, `view`; drop `host` from the image) in a small header and a generated Rust constant,
   and make every caller use it. Today `depth.rs` guesses `host`, `offsets.rs` calls a different
   binary, and `kit.rs` has a third name. This one change fixes findings 1, 2, 9 and most of 7.
2. **One kit manifest.** A `kit.json` naming the role image, stub, add-on, ReShade proxy, optional
   components and hashes; `kit.rs`, `package_windows.py`, `verify_distribution.py`, the bootstrap,
   `msdev.ps1`, `stage-test-kit.ps1`, `build-zip.sh` and `test_windows_package.py` all read it.
   Delete the five lists. This fixes 4, 5, 8, 16 (sign whatever the manifest names) and the
   "stale staging folder" class in `docs/open-issues.md`.
3. **Control identity by build id.** Put the manifest's build id in `ControlMessage` and check it
   with pid+creation; remove the `kit\injector.exe` path comparison. This fixes 3 and 12 and makes
   kit skew fail with a named error instead of "controller unavailable".
4. **One depth transport.** Keep the bridge page as the contract (the mapper owns it, the stub
   writes it, the overlay reads it), carry the shared handle inside the record, and retire the pipe
   publisher and the proxy-section fallback from the shipped read path — or make the pipe canonical
   and delete the bridge reader. Do not keep both live. This collapses 10 and reduces 11 to one
   header.
5. **One build target for every role.** Ship `PrismShadeRuntime.exe` plus `PrismShadeDepthStub.dll`,
   `PrismShade.addon`, `dxgi.dll` and ReShade's files. Build the legacy single-role targets and the
   fixture host only under `BUILD_TESTING`, and keep `MSDepthHost.cpp` out of the shipped image.
   This fixes 13, 14 and the shipped-fixture part of 2.
6. **A role marker the OS can see.** Until the launcher stops identifying roles by process name,
   give each role a window class or named object (`PrismShadeRole-controller-<pid>`), and match on
   the command line during enumeration. This fixes 7 and the `--host`-counts-as-overlay class in
   finding 15's neighbourhood.
7. **One page layout.** Move the remaining `BridgeSharedOffset`/`BridgeSharedColorOffset` constants
   into `MSBridgeLayout.h`, include it from `MSDepthPacket.h`, and add a static assert per block
   against its neighbour. This finishes 11.

---

## Not checked

- The merged image was not built here from source (`windows/build-msvc` predates it), not mapped
  into a client, and not exercised against ReShade. The only execution was the argument-vector check
  in finding 1.
- Manual-map, stub, hook and profile internals are outside this review; see
  `reports/audit/02-depth-stub.md`, `03-manual-map.md`, `23-threading.md`.
- The Tauri side was read for role and kit wiring only; the React window and installer pages were
  not reviewed.
